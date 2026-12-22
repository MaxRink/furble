// Host command suite for the developer USB console.
//
// CLAUDE.md names the console as the automation surface for this project, yet
// src/FurbleConsole.cpp was compiled by neither the host suite nor the
// simulator, so none of its 1851 lines were measured and nothing guarded the
// command table a host script depends on.
//
// This suite drives the real console the way a host script does: it calls the
// production Console::init(), which registers the production command table and
// starts the production console task, and then types lines at that task through
// the transport double. Every assertion is made on what the command printed and
// on what reached the boundary double, never on a reimplementation.
//
// What is real here: the command table and dispatcher, every command handler,
// the Control state machine and the Camera stack against MockNimBLE, Settings
// and Preferences against the in-memory NVS store, Power, and the provisioning
// decoder. What is doubled: the ESP-IDF console API, the console transport, and
// the hardware-bound subsystems (GPS receiver, BtDebug, IR, feedback, SD, the
// PMIC platform).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

// The log level API has to be reached before the mock BLE header pulls in its
// own esp_log.h, which shares the include guard and carries no level control.
#include "esp_log.h"

#include "Camera.h"
#include "Device.h"
#include "FujifilmBasic.h"
#include "FujifilmVirtualCamera.h"
#include "FurbleCrashRecord.h"
#include "FurbleTimezone.h"
#include "NimBLEDevice.h"

#include "FurbleCompanion.h"
#include "FurbleConsole.h"
#include "FurbleControl.h"
#include "FurbleOTAStatus.h"
#include "FurblePlatform.h"
#include "FurblePower.h"
#include "FurbleRequestState.h"
#include "FurbleSettings.h"
#if defined(FURBLE_MQTT) && FURBLE_MQTT
#include "FurbleMQTT.h"
#endif

#include "protocol/ProvisionTLV.h"

#include "M5Unified.h"
#include "Scan.h"
#include "console_doubles.h"
#include "esp_console.h"

// Installed by tests/host/console/crash_log_stub.cpp.
void consoleTestSetCrashRecord(const Furble::CrashRecord::record_t *record);

// The console and NVS shims define separate ESP error enums.
extern "C" void nvs_test_fail_set_on(size_t nth_future_call);
extern "C" void nvs_test_fail_commit_on(size_t nth_future_call);
extern "C" void furbleHostFailNextSemaphore(void);

const char *LOG_TAG = "furble-host-console";

namespace {

int g_Failures = 0;
int g_Checks = 0;

bool check(bool condition, const std::string &message) {
  g_Checks++;
  if (!condition) {
    std::cerr << "  FAIL: " << message << '\n';
    g_Failures++;
  }
  return condition;
}

void testWorkflowCompletionState(void) {
  Furble::RequestState *retained = nullptr;
  {
    Furble::RequestResult result;
    check(result.state != nullptr, "shared workflow state allocates");
    if (result.state == nullptr) {
      return;
    }
    check(xSemaphoreTake(result.state->done, pdMS_TO_TICKS(1)) == pdFALSE,
          "workflow timeout does not fabricate completion");
    retained = result.state;
    retained->retain();
  }
  retained->token = "ok";
  check(xSemaphoreGive(retained->done) == pdTRUE
            && xSemaphoreTake(retained->done, pdMS_TO_TICKS(20)) == pdTRUE,
        "late completion remains owned after caller releases its state");
  retained->release();

  furbleHostFailNextSemaphore();
  Furble::RequestResult unavailable;
  check(unavailable.state == nullptr, "semaphore allocation failure is rejected");
}

bool contains(const std::string &haystack, const std::string &needle) {
  return haystack.find(needle) != std::string::npos;
}

bool checkContains(const std::string &output, const std::string &needle, const std::string &what) {
  const bool found = contains(output, needle);
  if (!found) {
    std::cerr << "  (looking for \"" << needle << "\" in)\n" << output << '\n';
  }
  return check(found, what);
}

bool waitFor(const std::function<bool()> &predicate, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

// Every top-level command the production table registers, plus the built in
// help command. A new command or a dropped registration has to update this
// list, which is the point: the automation surface is a contract.
const std::vector<std::string> EXPECTED_COMMANDS = {
    "help",    "version", "boot",   "status", "crash",        "imu",        "motion",    "power",
    "perf",    "heap",    "gps",    "time",   "settings",     "companion",  "provision", "ui",
    "cameras", "connect", "pair",   "delete", "multiconnect", "disconnect", "shutter",   "interval",
    "bulb",    "display", "ir",     "focus",  "scan",         "bt",         "feedback",  "log",
    "debug",   "flash",   "reboot", "wifi",   "ntp",          "rail",
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    "mqtt",    "ota",
#endif
};

}  // namespace

namespace {}  // namespace

namespace {

/** One command's accepted subcommand set, and how an unknown one is rejected. */
struct SubcommandContract {
  const char *command;
  /** Text the handler prints when the subcommand is not recognised. */
  const char *rejection;
  /** Extra arguments so the parser reaches the subcommand decision. */
  const char *suffix;
  std::vector<std::string> subcommands;
};

const std::vector<SubcommandContract> SUBCOMMANDS = {
    {"boot",         "usage: boot timing",                                                       "",                     {"timing"}                            },
    {"power",        "expected stats, log or off",                                               "",                     {"stats", "log", "off"}               },
    {"perf",         "expected tasks, heap or lvgl",                                             "",                     {"tasks", "heap", "lvgl"}             },
    {"gps",
     "expected on, off, raw, send, binary, config, aid, sats, platform, monhw, ubx, text or "
     "power",                                                                                    "",
     {"on", "off", "raw", "send", "binary", "config", "aid", "sats", "platform", "monhw", "ubx",
      "power"}                                                                                                                                                 },
    {"time",         "usage: time status | flush",                                               "",                     {"status", "flush"}                   },
    {"crash",        "usage: crash [last]",                                                      "",                     {"last"}                              },
    {"settings",     "expected list, get or set",                                                " theme",               {"list", "get", "set"}                },
    {"companion",
     "usage: companion start | stop | status | reidentify | password set <pw> | clear | status", "",
     {"start", "stop", "status", "reidentify", "password"}                                                                                                     },
    {"ui",           "expected audit, page or back",                                             "",                     {"audit", "page", "back"}             },
    {"cameras",      "expected list or status",                                                  "",                     {"list", "status"}                    },
    {"multiconnect",
     "expected list, select, deselect or clear",                                                 " 0",
     {"list", "select", "deselect", "clear"}                                                                                                                   },
    {"interval",     "expected start, stop or status",                                           "",                     {"start", "stop", "status"}           },
    {"bulb",         "expected start, stop or status",                                           "",                     {"start", "stop", "status"}           },
    {"display",      "expected status, mode or brightness",                                      " gui",                 {"status", "mode", "brightness"}      },
    {"motion",       "usage: motion status | scale [0.25-4.0]",                                  "",                     {"status", "scale"}                   },
    {"imu",          "usage: imu status",                                                        "",                     {"status"}                            },
    {"shutter",      "expected press, release or hold",                                          "",                     {"press", "release", "hold"}          },
    {"ir",           "usage: ir fire [protocol]",                                                "",                     {"fire"}                              },
    {"rail",         "usage: rail status",                                                       "",                     {"status"}                            },
    {"focus",        "expected press or release",                                                "",                     {"press", "release"}                  },
    {"scan",         "expected start, stop or list",                                             "",                     {"start", "stop", "list"}             },
    {"bt",           "expected scan, explore, pair or journal",                                  "",                     {"scan", "explore", "pair", "journal"}},
    {"feedback",     "usage: feedback test",                                                     " shutter",             {"test"}                              },
    {"flash",        "usage: flash prepare | cancel",                                            "",                     {"prepare", "cancel"}                 },
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    {"ota",          "usage: ota status",                                                        "",                     {"status"}                            },
#endif
    {"wifi",
     "expected status, set, enable, disable, connect, disconnect or forget",                     " ssid test",
     {"status", "set", "enable", "disable", "connect", "disconnect", "forget"}                                                                                 },
    {"ntp",
     "expected status, set, enable, disable or sync",                                            " server pool.example",
     {"status", "set", "enable", "disable", "sync"}                                                                                                            },
    {"debug",
     "expected control, camera, ble, heap, tasks, power, gps, settings or all",                  "",
     {"control", "camera", "ble", "heap", "tasks", "power", "gps", "settings", "all"}                                                                          },
};

size_t expectedSubcommandCount(void) {
  size_t total = 0;
  for (const auto &entry : SUBCOMMANDS) {
    total += entry.subcommands.size();
  }
  return total;
}

/** A dispatched command: the console error, the handler return code, the output. */
struct Result {
  esp_err_t err;
  int rc;
  std::string out;
};

/**
 * Dispatch a line through the production esp_console_run() path.
 *
 * This is the same call the console task makes, so the tokenizer, the lookup
 * and the handler all run. It also hands back the handler return code, which
 * the task itself discards, so an error path can be checked for a non-zero rc
 * as well as its message.
 */
Result runDirect(const std::string &line) {
  const long start = ConsoleHost::captureOffset();
  int rc = -999;
  const esp_err_t err = esp_console_run(line.c_str(), &rc);
  return {err, rc, ConsoleHost::capturedSince(start)};
}

}  // namespace

namespace {

// Test 1. The registered command table is the automation contract, so it is
// asserted exactly: no missing command, no unexpected extra.
void testCommandTable(void) {
  std::cerr << "test: the registered command table matches the contract\n";

  const auto names = ConsoleHost::commandNames();
  const std::set<std::string> registered(names.begin(), names.end());
  const std::set<std::string> expected(EXPECTED_COMMANDS.begin(), EXPECTED_COMMANDS.end());

  check(names.size() == registered.size(), "no command is registered twice");
  check(registered.size() == expected.size(),
        "the table holds exactly " + std::to_string(expected.size()) + " commands, found "
            + std::to_string(registered.size()));

  for (const auto &name : expected) {
    check(registered.count(name) == 1, "command '" + name + "' is registered");
  }
  for (const auto &name : registered) {
    check(expected.count(name) == 1, "command '" + name + "' is expected");
  }

  // Every command carries help text, which is what 'help' prints.
  for (const auto &entry : ConsoleHost::commands()) {
    check(!entry.help.empty(), "command '" + entry.name + "' carries help text");
  }

  const Result help = runDirect("help");
  check(help.err == ESP_OK, "help dispatches");
  check(help.rc == 0, "help returns success");
  for (const auto &name : expected) {
    checkContains(help.out, name, "help lists '" + name + "'");
  }
}

// Test 2. Each command's documented subcommand set, asserted from three sides:
// an unknown subcommand is rejected, every documented one is not, and the usage
// text the command prints on rejection names every documented one.
//
// The handlers decide their subcommands with a chain of strcmp and expose no
// list, so this cannot detect a subcommand added to a handler and to its usage
// text but not to the table below. It does catch a removed or renamed
// subcommand, and it pins the usage text a host script reads to this table.
void testSubcommandSets(void) {
  std::cerr << "test: each command's documented subcommands are accepted and named ("
            << expectedSubcommandCount() << " total)\n";

  for (const auto &contract : SUBCOMMANDS) {
    const std::string command = contract.command;
    const std::string suffix = contract.suffix;

    const Result unknown = runDirect(command + " __nope__" + suffix);
    checkContains(unknown.out, contract.rejection, command + " rejects an unknown subcommand");
    check(unknown.rc != 0, command + " returns non-zero for an unknown subcommand");

    for (const auto &subcommand : contract.subcommands) {
      const Result accepted = runDirect(command + " " + subcommand + suffix);
      check(!contains(accepted.out, contract.rejection),
            command + " " + subcommand + " is an accepted subcommand");
      checkContains(unknown.out, subcommand,
                    command + " names '" + subcommand + "' in its usage text");
    }
  }
}

// Test 3. The state reporting commands, which are what a host script polls.
void testBootTiming(void) {
  std::cerr << "test: boot timing prints the retained timeline\n";

  const Result timing = runDirect("boot timing");
  check(timing.rc == 0, "boot timing returns success");
  checkContains(timing.out, "boot.origin: app_main", "boot timing names its origin");
  checkContains(timing.out, "boot.reset_to_app_ms: ", "boot timing reports the reset estimate");
  checkContains(timing.out, "boot.not_recorded:", "boot timing lists unset marks");
}

// `ota status` is built with the MQTT hub, because the handler produces the
// record and a console-only image has no transport that can start an update.
// `console_commands_mqtt_test` is the FURBLE_MQTT twin that runs this case; the
// plain binary has no such command.
#if defined(FURBLE_MQTT) && FURBLE_MQTT
void testOTAStatus(void) {
  std::cerr << "test: ota status reports the last update and the rollback state\n";
  ConsoleHost::resetDoubles();

  Furble::OTA::Status idle;
  Furble::OTA::StatusStore::getInstance().set(idle);
  const Result initial = runDirect("ota status");
  check(initial.rc == 0, "ota status returns success");
  checkContains(initial.out, "ota: idle", "ota status reports the idle state");
  checkContains(initial.out, "progress: 0 percent", "ota status reports progress");
  checkContains(initial.out, "result none", "ota status reports the command result");
  checkContains(initial.out, "slot: undefined", "ota status reports an unread slot");
  checkContains(initial.out, "available: unknown, update unchecked",
                "ota status reports an unchecked version");

  Furble::OTA::Status failed;
  failed.state = Furble::OTA::State::Error;
  failed.error = Furble::OTA::Error::VerificationFailed;
  failed.progress = 100;
  failed.bytesDownloaded = 1000;
  failed.totalBytes = 1000;
  failed.command = Furble::OTA::Action::Update;
  failed.outcome = Furble::OTA::Outcome::Accepted;
  std::snprintf(failed.installedVersion, sizeof(failed.installedVersion), "%s", "1.2.0");
  std::snprintf(failed.availableVersion, sizeof(failed.availableVersion), "%s", "1.3.0");
  std::snprintf(failed.detail, sizeof(failed.detail), "%s", "signature_invalid");
  failed.checked = true;
  failed.updateAvailable = true;
  failed.boot.slot = Furble::OTA::RollbackState::Aborted;
  failed.boot.action = Furble::OTA::BootAction::MarkInvalidRollbackAndReboot;
  failed.boot.failure = Furble::OTA::BootFailure::Control;
  Furble::OTA::StatusStore::getInstance().set(failed);

  const Result report = runDirect("ota status");
  check(report.rc == 0, "a failed ota status returns success");
  checkContains(report.out, "ota: error", "ota status reports the failed state");
  checkContains(report.out, "error verification_failed", "ota status reports the engine error");
  checkContains(report.out, "detail signature_invalid", "ota status reports the transport detail");
  checkContains(report.out, "installed: 1.2.0", "ota status reports the installed version");
  checkContains(report.out, "available: 1.3.0, update yes",
                "ota status reports the available version");
  checkContains(report.out, "slot: aborted", "ota status reports the rollback");
  checkContains(report.out, "boot mark_invalid_rollback_and_reboot",
                "ota status reports the rollback action");
  checkContains(report.out, "failure control", "ota status reports the failed gate");

  Furble::OTA::StatusStore::getInstance().set(idle);
}

// The `mqtt` command and the MQTT settings arms exist only in an MQTT image,
// so `console_commands_mqtt_test` is the one target that reaches them. The
// client double reports no broker and an unconfigured hub.
void testMQTTCommands(void) {
  std::cerr << "test: mqtt commands and settings\n";
  ConsoleHost::resetDoubles();

  check(runDirect("mqtt").rc != 0, "mqtt without a subcommand is refused");
  const Result status = runDirect("mqtt status");
  check(status.rc == 0, "mqtt status returns success");
  checkContains(status.out, "configured: false", "mqtt status reports the configuration");
  checkContains(status.out, "connected: false", "mqtt status reports the link");
  const Result connect = runDirect("mqtt connect");
  check(connect.rc != 0, "mqtt connect is refused while the hub is unconfigured");
  checkContains(connect.out, "set mqtt on first", "the refusal names the missing setting");
  checkContains(runDirect("mqtt disconnect").out, "queued: mqtt disconnect",
                "mqtt disconnect is queued");
  checkContains(runDirect("mqtt discovery clear").out, "queued: mqtt discovery clear",
                "mqtt discovery clear is queued");
  checkContains(runDirect("mqtt reboot").out,
                "expected status, connect, disconnect or discovery clear",
                "an unknown mqtt subcommand is refused");

  // Each MQTT settings arm: its type, a valid write, a refused one and the read.
  checkContains(runDirect("settings get mqtt_uri").out, "type: string", "mqtt_uri is a string");
  checkContains(runDirect("settings get mqtt").out, "type: bool", "mqtt is a bool");
  const Result uri = runDirect("settings set mqtt_uri mqtt://hub");
  check(uri.rc == 0, "a valid broker URI saves");
  checkContains(uri.out, "saved: mqtt_uri", "the broker URI save is confirmed");
  checkContains(runDirect("settings get mqtt_uri").out, "value: mqtt://hub",
                "the broker URI reads back");
  checkContains(runDirect("settings set mqtt_uri http://hub").out, "invalid MQTT value",
                "a non-MQTT scheme is refused");
  check(runDirect("settings set mqtt_user furble").rc == 0, "the user saves");
  checkContains(runDirect("settings get mqtt_user").out, "value: furble", "the user reads back");
  check(runDirect("settings set mqtt_base studio").rc == 0, "the base topic saves");
  checkContains(runDirect("settings get mqtt_pass").out, "value: unset",
                "an empty password reads as unset");
  check(runDirect("settings set mqtt_pass secret").rc == 0, "the password saves");
  const Result pass = runDirect("settings get mqtt_pass");
  checkContains(pass.out, "value: set", "a stored password reads as set");
  check(!contains(pass.out, "secret"), "the password is never printed");
  check(runDirect("settings set mqtt on").rc == 0, "the hub switch saves");
  checkContains(runDirect("settings get mqtt").out, "value: true", "the hub switch reads back");
  checkContains(runDirect("settings set mqtt maybe").out, "expected on or off",
                "a non-boolean hub switch is refused");
  check(runDirect("settings set mqtt_ha off").rc == 0, "the discovery switch saves");
  checkContains(runDirect("settings get mqtt_ha").out, "value: false",
                "the discovery switch reads back");
  check(runDirect("settings set mqtt off").rc == 0, "the hub switch returns to off");
}
#endif

void testStatusAndVersion(void) {
  std::cerr << "test: version and status report the device state\n";
  ConsoleHost::resetDoubles();

  const Result version = runDirect("version");
  check(version.rc == 0, "version returns success");
  checkContains(version.out, "version: host", "version reports the firmware version");
  checkContains(version.out, "idf: ", "version reports the IDF version");

  Furble::Platform::battery_caps_t caps = {true, true, true, false};
  Furble::Platform::battery_sample_t sample = {
      {55, 3812, -95, false},
      55.0f, 3812.0f, -95.0f, 55
  };
  Furble::Platform::getInstance().setBatteryCaps(caps);
  Furble::Platform::getInstance().setBatterySample(sample);

  const Result status = runDirect("status");
  check(status.rc == 0, "status returns success");
  checkContains(status.out, "state: idle", "status reports the control state");
  checkContains(status.out, "targets: 0", "status reports the target count");
  checkContains(status.out, "reset: poweron", "status reports the reset reason");
  checkContains(status.out, "uptime: ", "status reports the uptime");
  checkContains(status.out, "heap: ", "status reports the free heap");
  checkContains(status.out, "battery: 55", "status reports the battery level");
  checkContains(status.out, "voltage: 3812", "status reports the battery voltage");
  checkContains(status.out, "current: -95", "status reports the battery current");

  // Every reset cause has to come back as a name a host script can match on,
  // because a boot loop is diagnosed from this line alone.
  const std::vector<std::pair<int, std::string>> resets = {
      {0,  "unknown"  },
      {1,  "poweron"  },
      {2,  "external" },
      {3,  "software" },
      {4,  "panic"    },
      {5,  "int_wdt"  },
      {6,  "task_wdt" },
      {7,  "other_wdt"},
      {8,  "deepsleep"},
      {9,  "brownout" },
      {10, "sdio"     },
      {99, "other"    },
  };
  for (const auto &reset : resets) {
    ConsoleHost::misc().resetReason = reset.first;
    checkContains(runDirect("status").out, "reset: " + reset.second,
                  "reset cause " + std::to_string(reset.first) + " reports as " + reset.second);
  }
  ConsoleHost::misc().resetReason = 1;

  // A board without battery telemetry reports the sentinel instead of a value.
  Furble::Platform::getInstance().setBatteryCaps({false, false, false, false});
  const Result blind = runDirect("status");
  checkContains(blind.out, "battery: -1", "status reports -1 without a level gauge");
  checkContains(blind.out, "voltage: -1", "status reports -1 without a voltmeter");
  checkContains(blind.out, "current: 0", "status reports 0 without a current sensor");
  Furble::Platform::getInstance().setBatteryCaps(caps);

  const Result crash = runDirect("crash");
  check(crash.rc == 0, "crash without a retained record returns success");
  checkContains(crash.out, "crash.none: true", "crash without a record says so");
  const Result crashExtra = runDirect("crash last extra");
  check(crashExtra.rc != 0, "crash with an extra argument is rejected");
  checkContains(crashExtra.out, "usage: crash [last]", "crash names its accepted forms");

  // A retained panic record with a failed allocation prints every field the
  // allocation-failure callback stores (plan 314 PR 5).
  Furble::CrashRecord::record_t record = {};
  record.reset_reason = 4;
  record.uptime_s = 321;
  record.heap_free = 4096;
  record.heap_largest = 2048;
  std::snprintf(record.task, sizeof(record.task), "%s", "mqtt");
  std::snprintf(record.log[0], sizeof(record.log[0]), "%s", "E mqtt: owner start failed");
  Furble::CrashRecord::noteAllocFailure(record, 10240, 0x00000804U, "xTaskCreate", "mqtt");
  Furble::CrashRecord::finalize(record);
  consoleTestSetCrashRecord(&record);
  const Result retained = runDirect("crash last");
  consoleTestSetCrashRecord(nullptr);
  check(retained.rc == 0, "crash with a retained record returns success");
  checkContains(retained.out, "crash.reset: panic", "crash names the reset reason");
  checkContains(retained.out, "crash.task: mqtt", "crash names the crashing task");
  checkContains(retained.out, "crash.uptime: 321", "crash reports the uptime");
  checkContains(retained.out, "crash.heap_free: 4096", "crash reports free heap");
  checkContains(retained.out, "crash.heap_largest: 2048", "crash reports the largest block");
  checkContains(retained.out, "crash.alloc_size: 10240", "crash reports the failed size");
  checkContains(retained.out, "crash.alloc_caps: 0x00000804", "crash reports the failed caps");
  checkContains(retained.out, "crash.alloc_task: mqtt", "crash reports the allocating task");
  checkContains(retained.out, "crash.alloc_function: xTaskCreate",
                "crash reports the allocating function");
  check(retained.out.find("crash.none") == std::string::npos,
        "crash with a record does not claim none");

  // A record without a failed allocation omits the allocation fields.
  Furble::CrashRecord::record_t plain = record;
  plain.alloc_size = 0;
  Furble::CrashRecord::finalize(plain);
  consoleTestSetCrashRecord(&plain);
  const Result plainOut = runDirect("crash");
  consoleTestSetCrashRecord(nullptr);
  check(plainOut.out.find("crash.alloc_size") == std::string::npos,
        "crash omits allocation fields when none failed");
}

// Test 4. The settings commands roundtrip a real value through the production
// Settings table and the in-memory NVS store.
void testSettings(void) {
  std::cerr << "test: settings list, get and set roundtrip through real Settings\n";
  ConsoleHost::resetDoubles();

  const Result list = runDirect("settings list");
  check(list.rc == 0, "settings list returns success");
  checkContains(list.out, "brightness: ", "settings list prints brightness");
  checkContains(list.out, "theme: ", "settings list prints the theme string");
  checkContains(list.out, "gpx_period: ", "settings list prints the GPX period");
  checkContains(list.out, "display_mode: ", "settings list prints the display mode");
  check(!contains(list.out, "companion_pw"), "settings list hides the companion password setting");

  const Result get = runDirect("settings get brightness");
  check(get.rc == 0, "settings get returns success");
  checkContains(get.out, "key: brightness", "settings get names the key");
  checkContains(get.out, "name: Brightness", "settings get names the setting");
  checkContains(get.out, "type: uint8", "settings get reports the storage type");
  checkContains(get.out, "applies: on reboot", "settings get reports when it applies");
  checkContains(get.out, "value: ", "settings get prints the value");

  const Result secretGet = runDirect("settings get companion_pw");
  check(secretGet.rc != 0, "generic settings get refuses the companion password");
  checkContains(secretGet.out, "use companion password set, clear or status",
                "generic settings get points to the safe password commands");
  checkContains(runDirect("companion password status").out, "companion.password: unset",
                "password status reports unset without revealing a value");
  // companion start/stop persist the setting and drive the live transport with
  // the matching pairing-window mode. The stateful double reads the real NVS
  // store, so a lost write or a wrong reload mode fails here.
  check(!Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "companion starts disabled in the test store");
  const size_t pairingReloadsBefore = ConsoleHost::misc().companionPairingWindowReloads;
  ConsoleHost::misc().companionBond = true;  // model a previously saved bond
  check(runDirect("companion start").rc == 0, "companion start returns success");
  check(Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "companion start persists the enabled setting");
  check(ConsoleHost::misc().companionPairingWindowReloads == pairingReloadsBefore + 1,
        "companion start reloads the live gate with the pairing window");
  const Result startedStatus = runDirect("companion status");
  checkContains(startedStatus.out, "companion.setting: true",
                "companion status reports the persisted enabled setting");
  checkContains(startedStatus.out, "companion.enabled: true",
                "companion status reports the live enabled service");
  checkContains(startedStatus.out, "companion.bond: true",
                "companion status reports the saved bond");
  checkContains(startedStatus.out, "companion.window: true",
                "companion status reports the open pairing window");
  checkContains(startedStatus.out, "companion.advertising: true",
                "companion status reports advertising");
  check(contains(runDirect("help").out, "companion start | stop | status"),
        "help advertises the companion pairing commands");

  const size_t disableNowBefore = ConsoleHost::misc().companionDisableNowCalls;
  check(runDirect("companion stop").rc == 0, "companion stop returns success");
  check(!Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "companion stop persists the disabled setting");
  check(ConsoleHost::misc().companionDisableNowCalls == disableNowBefore + 1,
        "companion stop disables the live service synchronously");
  const Result stoppedStatus = runDirect("companion status");
  checkContains(stoppedStatus.out, "companion.setting: false",
                "companion status reports the persisted disabled setting");
  checkContains(stoppedStatus.out, "companion.enabled: false",
                "companion status reports the live disabled service");
  checkContains(stoppedStatus.out, "companion.bond: true",
                "a stopped companion preserves the saved bond");
  checkContains(stoppedStatus.out, "companion.window: false",
                "a stopped companion reports no pairing window");
  checkContains(stoppedStatus.out, "companion.advertising: false",
                "a stopped companion reports no advertising");

  // The settings/companion-write path keeps the live service up for one
  // second. The double must model that grace separately from disableNow().
  check(runDirect("companion start").rc == 0, "companion restarts for the grace check");
  Furble::Settings::save<bool>(Furble::Settings::COMPANION, false);
  Furble::CompanionGatt::getInstance().reloadSetting(false);
  check(ConsoleHost::misc().companionEnabled,
        "the delayed settings disable keeps the live service up");
  check(ConsoleHost::misc().companionPendingDisable,
        "the delayed settings disable records the pending stop");
  Furble::CompanionGatt::getInstance().completeDelayedDisable();
  check(!ConsoleHost::misc().companionEnabled,
        "the delayed settings disable stops the service after the grace");
  check(!ConsoleHost::misc().companionPendingDisable,
        "the completed grace clears the pending stop");
  check(!ConsoleHost::misc().companionWindow, "the completed grace clears the pairing window");
  check(!ConsoleHost::misc().companionAdvertising, "the completed grace clears advertising");

  ConsoleHost::misc().companionEnableSucceeds = false;
  const Result failedLiveStart = runDirect("companion start");
  check(failedLiveStart.rc != 0 && !contains(failedLiveStart.out, "pairing window open"),
        "a live start failure reports failure instead of a window");
  check(!Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "a live start failure rolls the persisted setting back to disabled");
  checkContains(runDirect("companion status").out, "companion.enabled: false",
                "a live start failure leaves the service disabled");
  ConsoleHost::misc().companionEnableSucceeds = true;

  const size_t pairingReloadsBeforeFailedWrite = ConsoleHost::misc().companionPairingWindowReloads;
  nvs_test_fail_set_on(1);
  const Result failedStart = runDirect("companion start");
  check(failedStart.rc != 0 && !contains(failedStart.out, "pairing window open"),
        "failed companion enable reports failure instead of a window");
  check(!Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "failed companion enable leaves the setting disabled");
  check(ConsoleHost::misc().companionPairingWindowReloads == pairingReloadsBeforeFailedWrite,
        "failed companion enable does not reload the live gate");

  check(runDirect("companion start").rc == 0, "companion start recovers after a failed write");
  nvs_test_fail_commit_on(1);
  const Result failedStop = runDirect("companion stop");
  check(failedStop.rc != 0 && !contains(failedStop.out, "companion: disabled"),
        "failed companion disable reports failure");
  check(Furble::Settings::load<bool>(Furble::Settings::COMPANION),
        "failed companion disable preserves the enabled setting");
  check(ConsoleHost::misc().companionDisableNowCalls == disableNowBefore + 1,
        "failed companion disable does not stop the live gate");
  check(runDirect("companion stop").rc == 0, "companion stop recovers after a failed commit");

  const size_t reloadsBeforePassword = ConsoleHost::misc().companionPasswordReloads;
  check(runDirect("companion password set test-secret").rc == 0, "password set returns success");
  check(Furble::Settings::load<std::string>(Furble::Settings::COMPANION_PASSWORD) == "test-secret",
        "password set persists the secret");
  check(ConsoleHost::misc().companionPasswordReloads == reloadsBeforePassword + 1,
        "password set reloads the live companion gate");
  checkContains(runDirect("companion password status").out, "companion.password: set",
                "password status reports set without revealing a value");
  check(runDirect("companion password clear").rc == 0, "password clear returns success");
  check(ConsoleHost::misc().companionPasswordReloads == reloadsBeforePassword + 2,
        "password clear reloads the live companion gate");
  checkContains(runDirect("companion password status").out, "companion.password: unset",
                "password clear reports unset");

  nvs_test_fail_set_on(1);
  const Result failedSet = runDirect("companion password set rejected-secret");
  check(failedSet.rc != 0 && !contains(failedSet.out, "rejected-secret"),
        "failed password write reports failure without leaking the secret");
  check(Furble::Settings::load<std::string>(Furble::Settings::COMPANION_PASSWORD).empty(),
        "failed password write preserves the previous value");
  check(runDirect("companion password set retained-secret").rc == 0,
        "password storage recovers after a failed write");
  nvs_test_fail_commit_on(1);
  check(runDirect("companion password clear").rc != 0,
        "failed password clear commit reports failure");
  check(Furble::Settings::load<std::string>(Furble::Settings::COMPANION_PASSWORD)
            == "retained-secret",
        "failed clear preserves the saved password");
  check(runDirect("companion password clear").rc == 0,
        "password clear recovers after a failed commit");

  // The settings the console cannot render are still described, and say so
  // instead of printing something misleading.
  for (const char *key : {"interval", "bulb", "multiselect", "t_calib"}) {
    const Result structured = runDirect(std::string("settings get ") + key);
    check(structured.rc == 0, std::string("settings get ") + key + " returns success");
    checkContains(structured.out, "type: struct", std::string(key) + " reports a struct type");
    checkContains(structured.out, "value: <unsupported type>",
                  std::string(key) + " declines to render its value");
  }

  // Roundtrip a numeric setting through the real save and load path.
  const Result set = runDirect("settings set brightness 77");
  check(set.rc == 0, "settings set returns success");
  checkContains(set.out, "saved: brightness", "settings set confirms the save");
  checkContains(runDirect("settings get brightness").out, "value: 77",
                "the saved brightness reads back");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::BRIGHTNESS) == 77,
        "the value reached the real Settings store");

  checkContains(list.out, "timezone: ", "settings list prints the time zone");
  const Result tzGet = runDirect("settings get timezone");
  check(tzGet.rc == 0, "settings get timezone returns success");
  checkContains(tzGet.out, "type: uint8", "timezone reports uint8");
  checkContains(tzGet.out, "applies: immediately", "timezone applies immediately");
  checkContains(tzGet.out, "value: UTC", "timezone defaults to UTC");
  const Result tzSet = runDirect("settings set timezone Europe/Berlin");
  check(tzSet.rc == 0, "settings set timezone returns success");
  checkContains(tzSet.out, "timezone: Europe/Berlin", "timezone set confirms the zone");
  checkContains(runDirect("settings get timezone").out, "value: Europe/Berlin (1)",
                "the timezone reads back by name");
  check(Furble::Timezone::current() == Furble::Timezone::Id::EUROPE_BERLIN,
        "the time zone reached the C library");
  check(runDirect("settings set timezone 99").rc != 0, "an out-of-range timezone is refused");
  checkContains(runDirect("settings set timezone America/New_York").out,
                "timezone: America/New_York", "an IANA zone name selects its zone");
  check(runDirect("settings set timezone UTC").rc == 0, "timezone returns to UTC");
  checkContains(runDirect("settings set timezone auto").out, "timezone: Auto (GPS)",
                "the auto selector is accepted");
  checkContains(runDirect("settings get timezone").out, "value: Auto (GPS) -> UTC (utc)",
                "auto without a fix reports its UTC fallback");
  checkContains(runDirect("settings get timezone").out, "applies: immediately",
                "auto applies immediately");
  check(runDirect("settings set timezone UTC").rc == 0, "auto returns to manual UTC");

  // A boolean, a string, a uint16 and a uint32, each with its own parser.
  checkContains(runDirect("settings set gps on").out, "saved: gps", "a boolean setting saves");
  checkContains(runDirect("settings get gps").out, "value: true", "the boolean reads back true");
  check(ConsoleHost::ui().requests.size() >= 1, "saving gps queues a UI reload");
  checkContains(runDirect("settings set gps off").out, "applies: immediately",
                "an immediate setting says so");

  // The motion adaptive switch is a boolean that applies immediately and must
  // refresh the detector without restarting the GPS receiver.
  const size_t beforeRequests = ConsoleHost::ui().requests.size();
  const size_t beforeReload = ConsoleHost::gps().reloadSettingCalls;
  const size_t beforeMotionReload = ConsoleHost::gps().reloadMotionSettingCalls;
  checkContains(runDirect("settings set gps_motion on").out, "saved: gps_motion",
                "the motion adaptive setting saves");
  checkContains(runDirect("settings get gps_motion").out, "value: true",
                "the motion adaptive setting reads back true");
  check(Furble::Settings::load<bool>(Furble::Settings::GPS_MOTION),
        "the motion adaptive value reached the real Settings store");
  check(ConsoleHost::gps().reloadMotionSettingCalls > beforeMotionReload,
        "saving gps_motion refreshes the detector gate");
  check(ConsoleHost::gps().reloadSettingCalls == beforeReload,
        "saving gps_motion does not restart the GPS receiver");
  check(ConsoleHost::ui().requests.size() == beforeRequests,
        "saving gps_motion does not queue the GPS_RELOAD UI request");
  checkContains(runDirect("settings set gps_motion off").out, "applies: immediately",
                "the motion adaptive setting applies immediately");
  checkContains(runDirect("settings get gps_motion").out, "value: false",
                "the motion adaptive setting reads back false");
  const Result badMotion = runDirect("settings set gps_motion sometimes");
  check(badMotion.rc != 0, "a non boolean motion adaptive value fails");

  const size_t beforeBaud = ConsoleHost::ui().requests.size();
  runDirect("settings set gps_baud 9600");
  check(ConsoleHost::ui().requests.size() > beforeBaud,
        "a real receiver setting still queues the GPS reload");

  checkContains(runDirect("settings set theme Dark").out, "saved: theme", "a string setting saves");
  const Result badTheme = runDirect("settings set theme dark");
  check(badTheme.rc != 0, "a theme outside the closed set is refused");
  checkContains(badTheme.out, "theme must be Dark, Default or Mono Furble",
                "the refused theme names the accepted set");
  check(Furble::Settings::load<std::string>(Furble::Settings::THEME) == "Dark",
        "a refused theme leaves the stored one alone");
  checkContains(runDirect("settings get theme").out, "value: Dark", "the string reads back");

  checkContains(runDirect("settings set gpx_period 30").out, "saved: gpx_period",
                "a uint16 setting saves");
  checkContains(runDirect("settings get gpx_period").out, "value: 30", "the uint16 reads back");

  // The two gesture settings. Both apply immediately and both must notify the
  // UI task, which owns the 50 Hz poll timer, without touching LVGL from here.
  {
    const unsigned before = ConsoleHost::ui().gestureNotifications;
    const Result wake = runDirect("settings get imu_wake");
    check(wake.rc == 0, "settings get imu_wake returns success");
    checkContains(wake.out, "name: Wake Gesture", "imu_wake names the setting");
    checkContains(wake.out, "type: uint8", "imu_wake reports uint8");
    checkContains(wake.out, "applies: immediately", "imu_wake applies immediately");
    checkContains(runDirect("settings set imu_wake 3").out, "saved: imu_wake",
                  "imu_wake saves in range");
    checkContains(runDirect("settings get imu_wake").out, "value: 3", "imu_wake reads back");
    check(Furble::Settings::load<uint8_t>(Furble::Settings::IMU_WAKE) == 3,
          "imu_wake reached the real Settings store");

    const Result bad = runDirect("settings set imu_wake 4");
    check(bad.rc != 0, "imu_wake rejects an out-of-range mode");
    checkContains(bad.out, "expected 0-3", "imu_wake names its range");
    check(Furble::Settings::load<uint8_t>(Furble::Settings::IMU_WAKE) == 3,
          "a rejected imu_wake leaves the stored value alone");

    const Result trig = runDirect("settings get imu_trigger");
    checkContains(trig.out, "name: Double-Tap Shutter", "imu_trigger names the setting");
    checkContains(trig.out, "type: bool", "imu_trigger reports bool");
    checkContains(trig.out, "applies: immediately", "imu_trigger applies immediately");
    checkContains(runDirect("settings set imu_trigger on").out, "saved: imu_trigger",
                  "imu_trigger saves");
    checkContains(runDirect("settings get imu_trigger").out, "value: true",
                  "imu_trigger reads back true");
    check(ConsoleHost::ui().gestureNotifications > before,
          "a gesture setting write notifies the UI task");
  }

  // The gesture amplitude calibration knob. Runtime only, clamped at both ends.
  {
    checkContains(runDirect("imu scale").out, "scale: 1.00", "imu scale defaults to 1.0");
    checkContains(runDirect("imu scale 2.5").out, "scale: 2.50", "imu scale accepts a value");
    checkContains(runDirect("imu scale").out, "scale: 2.50", "imu scale reads back");
    const Result low = runDirect("imu scale 0.1");
    check(low.rc != 0, "imu scale rejects a value below the range");
    checkContains(low.out, "expected 0.25-4.0", "imu scale names its range");
    check(runDirect("imu scale 9").rc != 0, "imu scale rejects a value above the range");
    check(runDirect("imu scale nope").rc != 0, "imu scale rejects a non-number");
    checkContains(runDirect("imu scale").out, "scale: 2.50",
                  "a rejected imu scale leaves the live value alone");
    runDirect("imu scale 1.0");
  }

  checkContains(runDirect("settings set scan_timeout 45").out, "saved: scan_timeout",
                "a uint32 setting saves");
  checkContains(runDirect("settings get scan_timeout").out, "value: 45", "the uint32 reads back");

  checkContains(runDirect("settings set ivl_sleep_thr 60").out, "saved: ivl_sleep_thr",
                "the sleep threshold saves");
  checkContains(runDirect("settings get ivl_sleep_thr").out, "value: 60",
                "the sleep threshold reads back");
  const Result badThreshold = runDirect("settings set ivl_sleep_thr 60junk");
  check(badThreshold.rc != 0, "the sleep threshold rejects trailing junk");
  checkContains(badThreshold.out, "expected 0-999 seconds", "the range is named");
  check(runDirect("settings set ivl_sleep_thr 1000").rc != 0,
        "the sleep threshold rejects values above 999");
  check(runDirect("settings set ivl_sleep_thr -1").rc != 0,
        "the sleep threshold rejects negative values");
  checkContains(runDirect("settings get ivl_sleep_thr").out, "value: 60",
                "a rejected sleep threshold leaves the stored value alone");

  // Fix hold and extrapolation. The hold is the only uint8 with its own range
  // parser, and both of them have to reach the GPS reload, because a hold the
  // user set from the console that only took effect after a reboot would look
  // like the feature simply not working.
  checkContains(runDirect("settings get gps_hold").out, "type: uint8",
                "the fix hold setting is a uint8");
  checkContains(runDirect("settings get gps_hold").out, "applies: immediately",
                "the fix hold setting applies at once");
  // It renders its number rather than declining to. printValue is a separate
  // switch from settingType, so a setting can be typed and still unprintable.
  checkContains(runDirect("settings get gps_hold").out, "value: 0",
                "fix hold defaults to off and prints it");
  checkContains(runDirect("settings set gps_hold 4").out, "saved: gps_hold",
                "the fix hold setting saves");
  checkContains(runDirect("settings get gps_hold").out, "value: 4",
                "the saved fix hold reads back");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_HOLD) == 4,
        "the fix hold value reached the real Settings store");

  const Result badHold = runDirect("settings set gps_hold 5");
  check(badHold.rc != 0, "a fix hold value past the last option fails");
  checkContains(badHold.out, "expected 0-4", "the fix hold range error names the range");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_HOLD) == 4,
        "a rejected fix hold value does not overwrite the saved one");

  checkContains(runDirect("settings get gps_extrap").out, "type: bool",
                "the extrapolate setting is a bool");
  checkContains(runDirect("settings get gps_extrap").out, "applies: immediately",
                "the extrapolate setting applies at once");
  checkContains(runDirect("settings get gps_extrap").out, "value: false",
                "extrapolation defaults to off");
  checkContains(runDirect("settings set gps_extrap on").out, "saved: gps_extrap",
                "the extrapolate setting saves");
  checkContains(runDirect("settings get gps_extrap").out, "value: true",
                "the saved extrapolate setting reads back");

  // The u-blox settings. Both enums keep their own range, and all three reach
  // the GPS reload.
  checkContains(runDirect("settings get gps_gnss").out, "type: uint8",
                "the u-blox signal set is a uint8");
  checkContains(runDirect("settings get gps_gnss").out, "applies: immediately",
                "the u-blox signal set applies at once");
  checkContains(runDirect("settings set gps_gnss 63").out, "saved: gps_gnss",
                "the full u-blox signal mask saves");
  const Result badGnss = runDirect("settings set gps_gnss 64");
  check(badGnss.rc != 0, "a u-blox signal mask past the last bit fails");
  checkContains(badGnss.out, "expected 0 (follow constellation) or a mask",
                "the signal mask error names the mask");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_GNSS) == 63,
        "a rejected signal mask does not overwrite the saved one");
  checkContains(runDirect("settings get gps_psm").out, "type: uint8",
                "the u-blox power save is a uint8");
  checkContains(runDirect("settings set gps_psm 2").out, "saved: gps_psm",
                "the on/off power save saves");
  const Result badPsm = runDirect("settings set gps_psm 3");
  check(badPsm.rc != 0, "a power save value past on/off fails");
  checkContains(badPsm.out, "expected 0 (off), 1 cyclic tracking or 2 on/off",
                "the power save error names the modes");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_PSM) == 2,
        "a rejected power save does not overwrite the saved one");
  checkContains(runDirect("settings get gps_ana").out, "type: bool",
                "AssistNow Autonomous is a bool");
  checkContains(runDirect("settings get gps_ana").out, "applies: immediately",
                "AssistNow Autonomous applies at once");
  checkContains(runDirect("settings set gps_ana on").out, "saved: gps_ana",
                "AssistNow Autonomous saves");
  checkContains(runDirect("settings get gps_ana").out, "value: true",
                "the saved AssistNow Autonomous setting reads back");
  const size_t beforeUbxReload = ConsoleHost::ui().requests.size();
  runDirect("settings set gps_gnss 0");
  runDirect("settings set gps_psm 0");
  runDirect("settings set gps_ana off");
  check(ConsoleHost::ui().requests.size() >= beforeUbxReload + 3,
        "every u-blox setting queues a GPS reload");

  const size_t beforeHoldReload = ConsoleHost::ui().requests.size();
  runDirect("settings set gps_hold 1");
  runDirect("settings set gps_extrap off");
  check(ConsoleHost::ui().requests.size() >= beforeHoldReload + 2,
        "both fix hold settings queue a GPS reload");

  checkContains(runDirect("settings set button_mode one-button").out, "saved: button_mode",
                "the button mode saves");
  checkContains(runDirect("settings set display_mode console").out, "saved: display_mode",
                "the display mode saves");
  checkContains(runDirect("settings get display_mode").out, "value: console",
                "the display mode reads back by name");
  checkContains(runDirect("settings set display_mode gui").out, "saved: display_mode",
                "the display mode returns to gui");

  // Error paths.
  const Result noArgs = runDirect("settings");
  check(noArgs.rc != 0, "settings with no subcommand fails");
  checkContains(noArgs.out, "usage: settings list | get <name> | set <name> <value>",
                "settings prints its usage");

  const Result noName = runDirect("settings get");
  check(noName.rc != 0, "settings get with no name fails");
  checkContains(noName.out, "missing setting name", "settings get names the missing argument");

  const Result unknown = runDirect("settings get __nope__");
  check(unknown.rc != 0, "an unknown setting fails");
  checkContains(unknown.out, "no such setting", "an unknown setting is named as such");

  const Result noValue = runDirect("settings set brightness");
  check(noValue.rc != 0, "settings set with no value fails");
  checkContains(noValue.out, "missing value", "settings set names the missing value");

  // The motion engine is an enum with three values, so both ends of the range
  // matter: the console must take 0 through 2 and refuse anything above.
  checkContains(list.out, "hw_motion: ", "settings list prints hw_motion");
  const Result motionGet = runDirect("settings get hw_motion");
  check(motionGet.rc == 0, "settings get hw_motion returns success");
  checkContains(motionGet.out, "key: hw_motion", "settings get names the motion engine key");
  checkContains(motionGet.out, "name: Motion Engine", "settings get names the motion engine");
  checkContains(motionGet.out, "type: uint8", "settings get reports the motion engine type");
  checkContains(motionGet.out, "applies: on reboot",
                "the motion engine is chosen when the source arms, so it needs a restart");
  checkContains(motionGet.out, "value: 1",
                "the motion engine ships as Software, so the unproven hardware path is "
                "never what a user gets by default");

  const Result motionSet = runDirect("settings set hw_motion 2");
  check(motionSet.rc == 0, "settings set hw_motion returns success");
  checkContains(motionSet.out, "saved: hw_motion", "settings set confirms the motion engine save");
  checkContains(runDirect("settings get hw_motion").out, "value: 2",
                "the saved motion engine reads back");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::HW_MOTION) == 2,
        "the motion engine value reached the real Settings store");

  const Result motionBad = runDirect("settings set hw_motion 3");
  check(motionBad.rc != 0, "settings set rejects a motion engine value above Hardware");
  checkContains(motionBad.out, "expected 0-2", "the motion engine error names the range");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::HW_MOTION) == 2,
        "a rejected motion engine write leaves the stored value alone");

  // LEGEND is a uint8 enum with three valid placements. Exercise the console
  // type/print path, every valid value, and the guarded invalid branch so a
  // future enum extension cannot silently lose its validation coverage.
  const Result legendGet = runDirect("settings get legend");
  check(legendGet.rc == 0, "settings get legend returns success");
  checkContains(legendGet.out, "type: uint8", "legend reports its storage type");
  checkContains(legendGet.out, "value: ", "legend prints its current value");
  for (const char *value : {"0", "1", "2"}) {
    const Result legendSet = runDirect(std::string("settings set legend ") + value);
    check(legendSet.rc == 0, std::string("legend accepts value ") + value);
    checkContains(legendSet.out, "saved: legend", std::string("legend saves value ") + value);
    check(Furble::Settings::load<uint8_t>(Furble::Settings::LEGEND)
              == static_cast<uint8_t>(strtoul(value, nullptr, 10)),
          std::string("legend stores value ") + value);
  }
  const Result legendBad = runDirect("settings set legend 3");
  check(legendBad.rc != 0, "legend rejects a value above Off");
  checkContains(legendBad.out, "expected 0 (buttons), 1 (bottom) or 2 (off)",
                "legend error names all valid values");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::LEGEND) == 2,
        "a rejected legend write leaves the stored value alone");

  // The motion source: the hardware gate's readout, and the calibration knob
  // for a board whose accelerometer noise floor disagrees with the shipped
  // threshold. PR65's motion-adaptive GPS consumes the same source, so the
  // knob has to be stable and clamped.
  const Result motionStatus = runDirect("motion status");
  check(motionStatus.rc == 0, "motion status returns success");
  checkContains(motionStatus.out, "backend: none", "an unarmed source reports no backend");
  checkContains(motionStatus.out, "armed: no", "an unarmed source says so");
  checkContains(motionStatus.out, "state: inactive", "an unarmed source has no motion state");
  checkContains(motionStatus.out, "wake: polling", "an unarmed source claims no wake source");
  // The hardware gate reads all of this over USB. Steps 1, 2 and 6 have no
  // other observable: a one-second poll cannot count edges, and the retry was
  // previously only visible through an ESP_LOGD that release builds compile out.
  checkContains(motionStatus.out, "pin: ", "motion status reports the interrupt line");
  checkContains(motionStatus.out, "edges: ", "motion status reports the wake edge count");
  checkContains(motionStatus.out, "bus_retries: ", "motion status reports IMU bus retries");
  checkContains(motionStatus.out, "pmic_retries: ", "motion status reports PMIC retries");
  checkContains(motionStatus.out, "scale: 1.00", "the scale defaults to one");
  checkContains(motionStatus.out, "threshold: 0.200", "the shipped threshold is 0.20 g");

  const Result scaleSet = runDirect("motion scale 2.0");
  check(scaleSet.rc == 0, "motion scale accepts a value in range");
  checkContains(scaleSet.out, "scale: 2.00", "the new scale reads back");
  checkContains(runDirect("motion status").out, "threshold: 0.400",
                "the scale multiplies the software threshold");

  for (const char *bad : {"motion scale 0", "motion scale 5", "motion scale -1", "motion scale abc",
                          "motion scale 1.0.0"}) {
    const Result rejected = runDirect(bad);
    check(rejected.rc != 0, std::string("motion scale rejects: ") + bad);
  }
  checkContains(runDirect("motion status").out, "scale: 2.00",
                "a rejected scale leaves the previous value alone");

  check(runDirect("motion bogus").rc != 0, "motion rejects an unknown subcommand");
  checkContains(runDirect("motion bogus").out, "usage: motion status | scale",
                "the motion error names the usage");

  // Leave the calibration where the rest of the suite expects it.
  runDirect("motion scale 1.0");

  const Result badRange = runDirect("settings set brightness 999");
  check(badRange.rc != 0, "an out of range value fails");
  checkContains(badRange.out, "expected 0-255", "the range error names the range");

  const Result badBool = runDirect("settings set gps maybe");
  check(badBool.rc != 0, "a bad boolean fails");
  checkContains(badBool.out, "expected on or off", "the boolean error names the values");

  // The GPS baud parser takes the two fixed rates and both spellings of the
  // autobaud ladder. Each save is proved by seeding a different value first.
  const struct {
    const char *text;
    uint32_t stored;
  } BAUDS[] = {
      {"auto",   0     },
      {"AUTO",   0     },
      {"0",      0     },
      {"9600",   9600  },
      {"115200", 115200},
  };
  for (const auto &entry : BAUDS) {
    const std::string what = std::string("settings set gps_baud ") + entry.text;
    runDirect(entry.stored == 9600 ? "settings set gps_baud 115200" : "settings set gps_baud 9600");
    const Result baud = runDirect(what);
    check(baud.rc == 0, what + " returns success");
    checkContains(baud.out, "saved: gps_baud", what + " confirms the save");
    check(Furble::Settings::load<uint32_t>(Furble::Settings::GPS_BAUD) == entry.stored,
          what + " stored " + std::to_string(entry.stored));
  }

  // Everything else is refused, and the refused write leaves the store alone.
  for (const char *bad : {"4800", "abc", ""}) {
    const std::string what = std::string("settings set gps_baud ") + bad;
    runDirect("settings set gps_baud 9600");
    const Result baud = runDirect(what);
    check(baud.rc != 0, what + " fails");
    check(Furble::Settings::load<uint32_t>(Furble::Settings::GPS_BAUD) == 9600,
          what + " left the stored baud alone");
  }
  checkContains(runDirect("settings set gps_baud 4800").out, "expected auto, 0, 9600 or 115200",
                "the baud error names the values");
  checkContains(runDirect("settings set gps_baud").out, "missing value",
                "an empty baud names the missing value");

  // The dynamic platform model, saved from settings as well as from gps.
  checkContains(runDirect("settings set gps_plat 3").out, "saved: gps_plat",
                "the platform model saves");
  checkContains(runDirect("settings get gps_plat").out, "value: 3",
                "the platform model reads back");
  const Result badPlatform = runDirect("settings set gps_plat 5");
  check(badPlatform.rc != 0, "a platform model above 4 fails");
  checkContains(badPlatform.out, "expected 0 (off), 1 portable, 2 stationary, 3 pedestrian",
                "the platform error names the models");
  checkContains(runDirect("settings get gps_plat").out, "value: 3",
                "a refused platform model leaves the store alone");

  const Result badTextSize = runDirect("settings set text_size 3");
  check(badTextSize.rc != 0, "an out of range text size fails");
  checkContains(badTextSize.out, "expected 0 (small), 1 (normal) or 2 (large)",
                "the text size error names the modes");
  const Result badAssist = runDirect("settings set gps_assist 3");
  check(badAssist.rc != 0, "an out of range assistance mode fails");
  checkContains(badAssist.out, "expected 0, 1 or 2", "the assistance error names the modes");
  checkContains(runDirect("settings set fb_output 4").out, "saved: fb_output",
                "the feedback output setting saves its maximum value");
  checkContains(runDirect("settings get fb_output").out, "value: 4",
                "the feedback output value reads back");
  checkContains(runDirect("settings set gps_duty 15").out, "saved: gps_duty",
                "a supported GPS duty interval saves");

  const Result badDuty = runDirect("settings set gps_duty 7");
  check(badDuty.rc != 0, "an unsupported duty interval fails");
  checkContains(badDuty.out, "expected 0, 5, 10 or 15", "the duty error names the values");

  const Result badPeriod = runDirect("settings set gpx_period 0");
  check(badPeriod.rc != 0, "a zero GPX period fails");
  checkContains(badPeriod.out, "expected 1-60 seconds", "the period error names the range");

  const Result badMode = runDirect("settings set display_mode neither");
  check(badMode.rc != 0, "an unknown display mode fails");
  checkContains(badMode.out, "expected gui or console", "the display mode error names the values");

  const Result badButton = runDirect("settings set button_mode three-button");
  check(badButton.rc != 0, "an unknown button mode fails");
  checkContains(badButton.out, "expected two-button or one-button", "the button error is named");

  const Result unsupported = runDirect("settings set interval 5");
  check(unsupported.rc != 0, "a struct setting cannot be set from the console");
  checkContains(unsupported.out, "unsupported type", "the struct setting says so");

  // The SD card gate: no slot means the GPX logging toggle is refused.
  ConsoleHost::misc().sdSupported = false;
  const Result noSD = runDirect("settings set sd_gpx on");
  check(noSD.rc != 0, "sd_gpx is refused without a card slot");
  checkContains(noSD.out, "no SD card slot on this board", "the SD gate explains itself");
  ConsoleHost::misc().sdSupported = true;
  checkContains(runDirect("settings set sd_gpx on").out, "saved: sd_gpx",
                "sd_gpx saves with a card slot");
  checkContains(runDirect("settings set sd_gpx off").out, "saved: sd_gpx", "sd_gpx toggles back");

  // The reload fan out: each family tells its own subsystem.
  ConsoleHost::resetDoubles();
  runDirect("settings set ir on");
  runDirect("settings set fb_events 3");
  runDirect("settings set auto_off 5");
  bool sawIR = false;
  bool sawFeedback = false;
  bool sawPower = false;
  for (const auto &request : ConsoleHost::ui().requests) {
    sawIR = sawIR || (request.request == Furble::UI::Request::IR_RELOAD);
    sawFeedback = sawFeedback || (request.request == Furble::UI::Request::FEEDBACK_RELOAD);
    sawPower = sawPower || (request.request == Furble::UI::Request::POWER_RELOAD);
  }
  check(sawIR, "an ir write asks the UI to reload the menu");
  check(sawFeedback, "a feedback write asks the UI to reload the cache");
  check(sawPower, "a power policy write asks the UI to reload");
  runDirect("settings set ir off");
}

}  // namespace

namespace {

// Test 5. The GPS command tree. The receiver is doubled at its boundary, so
// every branch of the parsing, the checksum the console computes and the
// frames it hands the receiver are all asserted.
// The rail command is the console's view of the EXT_5V accounting: holders,
// last interlock verdict and both refusal counters. The values are the double's
// settable state, so the print path is what is under test.
void testRailStatus(void) {
  std::cerr << "test: rail status reports the EXT_5V accounting\n";

  auto &platform = Furble::Platform::getInstance();
  // GPS (bit 0) and GROVE (bit 2).
  platform.setRailHolders(0x05);
  platform.setRailCounters(3, 2);
  platform.setRailVerdict(Furble::PlatformPolicy::RailEnableVerdict::REFUSE_EXTERNAL_SOURCE);

  const Result result = runDirect("rail status");
  check(result.err == ESP_OK, "rail status dispatches");
  check(result.rc == 0, "rail status returns success");
  checkContains(result.out, "holders: 0x05", "rail status prints the holder mask");
  checkContains(result.out, "holder: gps", "rail status names the GPS hold");
  checkContains(result.out, "holder: grove", "rail status names the Grove hold");
  check(!contains(result.out, "holder: ir"), "rail status omits a holder that is not set");
  checkContains(result.out, "last_verdict: refuse-external-source",
                "rail status prints the interlock verdict");
  checkContains(result.out, "cuts_refused: 3", "rail status prints the refused cuts");
  checkContains(result.out, "enables_refused: 2", "rail status prints the refused enables");

  platform.setRailHolders(0);
  platform.setRailCounters(0, 0);
  platform.setRailVerdict(Furble::PlatformPolicy::RailEnableVerdict::ALLOW);
  const Result idle = runDirect("rail status");
  checkContains(idle.out, "holders: 0x00", "an idle rail prints an empty mask");
  checkContains(idle.out, "last_verdict: allow", "an idle rail keeps the allow verdict");
}

void testGPS(void) {
  std::cerr << "test: the gps command tree parses, formats and dispatches\n";
  ConsoleHost::resetDoubles();

  auto &gps = ConsoleHost::gps();
  gps.status = {true, 9, 51.5074, -0.1278, 35.5, 250, 2026, 9, 2, 13, 45, 7, 4096, 128};
  gps.cycle = {true, 3};
  // Receiver state, the half of the picture the fix snapshot does not carry.
  // The degraded flag and retry count live here too, in one snapshot, so the
  // console cannot report a fresh cycle state beside a stale retry count.
  gps.source = Furble::GPS::SOURCE_UART;
  gps.fix = Furble::GPS::Fix::LIVE;
  gps.receiver = {"degraded", Furble::GPS::POWER_STANDBY, 10, 1000, 42000, true, 1, true, true, 3};

  const Result status = runDirect("gps");
  check(status.rc == 0, "bare gps prints the status");
  checkContains(status.out, "enabled: true", "gps status reports the setting");
  checkContains(status.out, "fix: true", "gps status reports the fix");
  checkContains(status.out, "satellites: 9", "gps status reports the satellite count");
  checkContains(status.out, "lat: 51.50740", "gps status reports the latitude");
  checkContains(status.out, "lon: -0.12780", "gps status reports the longitude");
  checkContains(status.out, "date: 2026-09-02", "gps status reports the date");
  checkContains(status.out, "time: 13:45:07", "gps status reports the time");
  checkContains(status.out, "degraded: true", "gps status reports the power cycle health");
  checkContains(status.out, "retries: 3", "gps status reports the retry count");
  checkContains(status.out, "source: uart", "gps status reports the fix source");
  checkContains(status.out, "cycle: degraded", "gps status reports the power cycle state");
  checkContains(status.out, "policy: standby", "gps status reports the receiver power policy");
  checkContains(status.out, "duty: 10", "gps status reports the standby interval");
  checkContains(status.out, "rate: 1000", "gps status reports the configured fix interval");
  checkContains(status.out, "sentence_age: 42000", "gps status reports the sentence age");
  checkContains(status.out, "assist: 1", "gps status reports the assisted start mode");
  checkContains(status.out, "assist_cache: true", "gps status reports the assist cache state");
  checkContains(status.out, "raw: false", "gps status reports the NMEA mirror");
  // The fix hold state. "fix: true" above is the receiver's own fix flag, which
  // says nothing about whether the position being sent to the camera is live or
  // held, and the GPS Data page is not reachable from a bench script.
  checkContains(status.out, "fix_state: live", "gps status reports a live fix");
  checkContains(status.out, "hold: 0", "gps status reports the fix hold bound");
  checkContains(status.out, "hold_remaining: 0", "gps status reports no held time");

  gps.fix = Furble::GPS::Fix::HELD;
  gps.holdLimitMs = 30000;
  gps.holdRemainingMs = 12000;
  const Result held = runDirect("gps");
  checkContains(held.out, "fix_state: held", "gps status reports a held fix");
  checkContains(held.out, "hold: 30000", "gps status reports the configured bound");
  checkContains(held.out, "hold_remaining: 12000", "gps status reports the time left");

  gps.fix = Furble::GPS::Fix::NONE;
  gps.holdRemainingMs = 0;
  checkContains(runDirect("gps").out, "fix_state: none",
                "gps status reports a lost fix once the hold expires");
  gps.holdLimitMs = 0;

  // A receiver that has said nothing has no age, and "none" must not read as a
  // zero second age.
  gps.receiver.have_sentence = false;
  gps.source = Furble::GPS::SOURCE_NONE;
  const Result quiet = runDirect("gps");
  check(quiet.rc == 0, "gps status runs with a silent receiver");
  checkContains(quiet.out, "sentence_age: none", "a silent receiver reports no sentence age");
  checkContains(quiet.out, "source: none", "a silent receiver reports no fix source");
  gps.receiver.have_sentence = true;
  gps.source = Furble::GPS::SOURCE_UART;

  // The raw mirror, and the Console::gpsRaw() entry point the receiver calls.
  checkContains(runDirect("gps raw on").out, "raw: true", "gps raw on reports its state");
  const long rawStart = ConsoleHost::captureOffset();
  Furble::Console::gpsRaw("$GNRMC,ignored\r\n", 16);
  checkContains(ConsoleHost::capturedSince(rawStart), "nmea: $GNRMC,ignored",
                "the raw mirror prints a complete sentence");
  checkContains(runDirect("gps raw off").out, "raw: false", "gps raw off reports its state");
  const long offStart = ConsoleHost::captureOffset();
  Furble::Console::gpsRaw("$GNRMC,ignored\r\n", 16);
  check(!contains(ConsoleHost::capturedSince(offStart), "nmea:"),
        "the raw mirror is silent when off");

  checkContains(runDirect("gps raw hex on").out, "raw_hex: true",
                "gps raw hex on reports its state");
  const long hexStart = ConsoleHost::captureOffset();
  const uint8_t rawFrame[] = {0xBA, 0xCE, 0x38, 0x00};
  Furble::Console::gpsHex(rawFrame, sizeof(rawFrame));
  checkContains(ConsoleHost::capturedSince(hexStart), "rx: BA CE 38 00",
                "raw hex mode mirrors binary UART bytes");
  checkContains(runDirect("gps raw hex off").out, "raw_hex: false",
                "gps raw hex off reports its state");

  const Result rawSend = runDirect("gps raw send 24 50 43 41 53");
  check(rawSend.rc == 0, "gps raw send returns success");
  checkContains(rawSend.out, "sent: raw 5 bytes", "gps raw send reports the byte count");
  check(ConsoleHost::gps().rawBytes == std::vector<uint8_t>({0x24, 0x50, 0x43, 0x41, 0x53}),
        "gps raw send writes the exact bytes without framing");
  checkContains(runDirect("gps raw send zz").out, "raw payload must contain hex bytes",
                "gps raw send rejects a non-hex byte");
  checkContains(runDirect("gps raw send").out, "usage: gps raw send", "gps raw send needs bytes");

  // Console::gpsBinary() prints a verified frame as hex.
  const long binaryStart = ConsoleHost::captureOffset();
  const uint8_t frame[] = {0xBA, 0xCE, 0x01};
  Furble::Console::gpsBinary(frame, sizeof(frame));
  checkContains(ConsoleHost::capturedSince(binaryStart), "binary: BA CE 01",
                "a verified binary frame prints as hex");

  // The transmit path computes its own NMEA checksum.
  const Result send = runDirect("gps send PCAS12,10");
  check(send.rc == 0, "gps send returns success");
  checkContains(send.out, "sent: $PCAS12,10*", "gps send echoes the sentence it built");
  check(ConsoleHost::uart().writes.size() == 1, "gps send reached the UART once");
  if (!ConsoleHost::uart().writes.empty()) {
    const std::string written = ConsoleHost::uart().writes.front();
    checkContains(written, "$PCAS12,10*", "the UART carries the sentence");
    checkContains(written, "\r\n", "the sentence is line terminated");
  }

  ConsoleHost::uart().shortWrite = true;
  const Result shortWrite = runDirect("gps send PCAS12,10");
  check(shortWrite.rc != 0, "a short UART write fails");
  checkContains(shortWrite.out, "uart write failed", "a short UART write is reported");
  ConsoleHost::uart().shortWrite = false;

  // The binary frame path parses hex bytes and enforces the payload length.
  const Result binary = runDirect("gps binary 06 01 01 02 03 04");
  check(binary.rc == 0, "gps binary returns success");
  checkContains(binary.out, "sent: binary 06 01, payload 4", "gps binary reports the frame");
  check(ConsoleHost::gps().binaryFrames.size() == 1, "the frame reached the receiver");

  checkContains(runDirect("gps binary zz 01").out, "class and id must be hex bytes",
                "a bad class byte is rejected");
  checkContains(runDirect("gps binary 06 01 zz 02 03 04").out, "payload must contain hex bytes",
                "a bad payload byte is rejected");
  checkContains(runDirect("gps binary 06 01 01 02").out,
                "payload length must be a multiple of four", "an odd payload length is rejected");
  checkContains(runDirect("gps binary 06").out, "usage: gps binary", "a short frame prints usage");

  std::string longFrame = "gps binary 0B 01";
  for (size_t i = 0; i < 56; i++) {
    longFrame += " 00";
  }
  const Result longBinary = runDirect(longFrame);
  check(longBinary.rc == 0, "gps binary accepts a 56-byte payload");
  checkContains(longBinary.out, "sent: binary 0B 01, payload 56",
                "a 56-byte binary frame reaches the UART path");

  ConsoleHost::gps().binaryResult = false;
  checkContains(runDirect("gps binary 06 01").out, "binary uart write failed",
                "a failed binary write is reported");
  ConsoleHost::gps().binaryResult = true;

  // Assistance injection.
  checkContains(runDirect("gps aid").out, "sent: AID-INI", "gps aid reports the injection");
  check(ConsoleHost::gps().aidCalls == 1, "gps aid reached the receiver");
  ConsoleHost::gps().aidResult = false;
  checkContains(runDirect("gps aid").out, "no valid cached fix or assistance is off",
                "a refused assistance injection is reported");
  ConsoleHost::gps().aidResult = true;

  // The binary configuration status table.
  checkContains(runDirect("gps config").out, "config: empty", "an empty config table says so");
  ConsoleHost::gps().config = {
      {0x06, 0x01, Furble::GPS::CONFIG_ACKED,   1},
      {0x06, 0x07, Furble::GPS::CONFIG_TIMEOUT, 3},
  };
  const Result config = runDirect("gps config");
  checkContains(config.out, "class=06 id=01 state=acked attempts=1",
                "the config table prints an acked entry");
  checkContains(config.out, "class=06 id=07 state=timeout attempts=3",
                "the config table prints a timed out entry");

  // The receiver rail toggle is a UI task request.
  ConsoleHost::ui().requests.clear();
  checkContains(runDirect("gps power on").out, "queued: gps power on",
                "gps power on queues a UI request");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::GPS_POWER
            && ConsoleHost::ui().requests.back().arg == 1,
        "gps power on reached the UI queue with the right argument");
  checkContains(runDirect("gps power maybe").out, "usage: gps power on | off",
                "a bad rail argument prints usage");

  // A full UI queue is reported rather than silently dropped.
  ConsoleHost::ui().queueAvailable = false;
  const Result full = runDirect("gps power on");
  check(full.rc != 0, "an unavailable UI queue fails the command");
  checkContains(full.out, "ui request queue unavailable", "an unavailable UI queue is reported");
  ConsoleHost::ui().queueAvailable = true;

  checkContains(runDirect("gps raw").out, "raw: false", "gps raw reports its state");
  checkContains(runDirect("gps send").out, "usage: gps send", "gps send needs a body");

  const Result bogus = runDirect("gps bogus");
  check(bogus.rc != 0, "an unknown gps subcommand fails");
  checkContains(
      bogus.out,
      "expected on, off, raw, send, binary, config, aid, sats, platform, monhw, ubx, text or "
      "power",
      "an unknown gps subcommand lists the accepted ones");
}

// Test 5b. Receiver detection, satellite detail, the platform model and the
// MON-HW poll. These four surfaces are what a bench script reads when a
// receiver stays silent, so each is asserted from the printed line outward.
void testGPSDiagnostics(void) {
  std::cerr << "test: the gps receiver, satellite, platform and monhw diagnostics\n";
  ConsoleHost::resetDoubles();

  auto &gps = ConsoleHost::gps();

  // Detection state. A host script has to tell a receiver that answered from
  // one that was never probed, so every state prints its own name.
  const struct {
    Furble::GPS::receiver_state_t state;
    const char *name;
  } RECEIVER_STATES[] = {
      {Furble::GPS::receiver_state_t::UNKNOWN,   "unknown"  },
      {Furble::GPS::receiver_state_t::DETECTING, "detecting"},
      {Furble::GPS::receiver_state_t::PRESENT,   "present"  },
      {Furble::GPS::receiver_state_t::ABSENT,    "absent"   },
  };
  for (const auto &entry : RECEIVER_STATES) {
    gps.receiverState = entry.state;
    const Result status = runDirect("gps");
    check(status.rc == 0, std::string("gps status runs in the ") + entry.name + " state");
    checkContains(status.out, std::string("receiver: ") + entry.name,
                  std::string("gps status reports the ") + entry.name + " receiver state");
  }

  // The detected baud is zero until the ladder locks one, and zero must not
  // read as a configured rate.
  gps.detectedBaud = 0;
  checkContains(runDirect("gps").out, "detected_baud: 0", "an unlocked baud reports as zero");
  gps.detectedBaud = 115200;
  checkContains(runDirect("gps").out, "detected_baud: 115200", "a locked baud reports itself");

  // Satellite capture is off by default, and the empty report names the
  // command that starts it instead of printing an empty table.
  const Result empty = runDirect("gps sats");
  check(empty.rc == 0, "gps sats returns success with an empty report");
  checkContains(empty.out, "sats in view: 0", "an empty report prints a zero in view count");
  checkContains(empty.out, "sats used: 0", "an empty report prints a zero used count");
  checkContains(empty.out, "sats: none (enable with 'gps sats on')",
                "an empty report names the command that starts capture");

  const Result satsOn = runDirect("gps sats on");
  check(satsOn.rc == 0, "gps sats on returns success");
  checkContains(satsOn.out, "sats capture: true", "gps sats on reports the new capture state");
  check(gps.satCapture, "gps sats on reached the receiver");

  const Result satsOff = runDirect("gps sats off");
  check(satsOff.rc == 0, "gps sats off returns success");
  checkContains(satsOff.out, "sats capture: false", "gps sats off reports the new capture state");
  check(!gps.satCapture, "gps sats off reached the receiver");

  const Result satsBad = runDirect("gps sats garbage");
  check(satsBad.rc != 0, "a bad capture argument fails");
  checkContains(satsBad.out, "usage: gps sats [on | off]",
                "a bad capture argument prints the usage");

  // A populated report prints the counts, the DOP line and one line per
  // satellite, tracked or not.
  gps.satellites.in_view = 2;
  gps.satellites.used = 1;
  gps.satellites.dop = {2.5f, 1.2f, 2.0f, 3, true};
  gps.satellites.satellites = {
      {5,  Furble::Casic::CONSTELLATION_GPS,    45, 120, 38, true,  true },
      {12, Furble::Casic::CONSTELLATION_BEIDOU, 10, 300, 0,  false, false},
  };
  const Result report = runDirect("gps sats");
  check(report.rc == 0, "gps sats returns success with a populated report");
  checkContains(report.out, "sats in view: 2", "the report prints the in view count");
  checkContains(report.out, "sats used: 1", "the report prints the used count");
  checkContains(report.out, "fix type: 3", "the report prints the fix type");
  checkContains(report.out, "dop: pdop 2.5 hdop 1.2 vdop 2.0", "the report prints the DOP line");
  checkContains(report.out, "sat: sys=1 prn=5 elev=45 az=120 cn0=38 used=true",
                "the report prints a tracked satellite");
  checkContains(report.out, "sat: sys=4 prn=12 elev=10 az=300 cn0=0 used=false",
                "the report prints an untracked satellite");
  check(!contains(report.out, "sats: none"),
        "a populated report drops the hint that starts capture");

  // The dynamic platform model. Every accepted value saves, and everything
  // else is refused without touching the store.
  const Result noModel = runDirect("gps platform");
  check(noModel.rc != 0, "gps platform with no argument fails");
  checkContains(noModel.out, "usage: gps platform 0..4", "gps platform prints its usage");

  for (unsigned model = 0; model <= 4; model++) {
    const std::string what = "gps platform " + std::to_string(model);
    const Result platform = runDirect(what);
    check(platform.rc == 0, what + " returns success");
    checkContains(platform.out, "saved: gps_plat " + std::to_string(model),
                  what + " confirms the save");
    check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_PLATFORM) == model,
          what + " reached the real Settings store");
  }

  for (const char *bad : {"5", "-1", "abc", "2x"}) {
    const std::string what = std::string("gps platform ") + bad;
    const Result platform = runDirect(what);
    check(platform.rc != 0, what + " fails");
    checkContains(platform.out, "usage: gps platform 0 (off), 1 portable",
                  what + " prints the accepted models");
    check(Furble::Settings::load<uint8_t>(Furble::Settings::GPS_PLATFORM) == 4,
          what + " left the saved model alone");
  }

  // MON-HW. The poll is asynchronous, so the first call has nothing to print
  // and says so instead of printing a zeroed snapshot.
  const Result pending = runDirect("gps monhw");
  check(pending.rc == 0, "gps monhw returns success before a response");
  checkContains(pending.out, "monhw: polled, no response within 1.5 s",
                "an unanswered poll says so");
  check(gps.monHwPolls == 1, "gps monhw queued a poll");

  gps.monhw.have = true;
  gps.monhw.hw = {1234, 56, 2, 7, true};
  gps.monhw.raw = {};
  gps.monhw.raw[0] = 0xBA;
  gps.monhw.raw[1] = 0xCE;
  gps.monhw.raw[2] = 0x0A;
  gps.monhw.raw_length = 3;
  const Result monhw = runDirect("gps monhw");
  check(monhw.rc == 0, "gps monhw returns success with a response");
  checkContains(monhw.out, "monhw: noise=1234 agc=56 antenna=2 jam=7",
                "a decoded snapshot prints its fields");
  // The reply arrives after the immediate read; the wait loop must pick it up.
  gps.monhwDelayPolls = 2;
  const Result delayed = runDirect("gps monhw");
  check(delayed.rc == 0, "gps monhw returns success for a delayed response");
  checkContains(delayed.out, "monhw: noise=1234 agc=56 antenna=2 jam=7",
                "a reply that lands after the first read is printed");
  gps.monhw.have = true;
  gps.monhw.hw = {0, 0, 0, 0, false};
  gps.monhw.raw_length = 3;
  const Result shortMonhw = runDirect("gps monhw");
  check(shortMonhw.rc == 0, "gps monhw returns success for a short response");
  checkContains(shortMonhw.out, "monhw: response shorter than 56 bytes",
                "a short MON-HW response is not printed as zeroed fields");
  checkContains(shortMonhw.out, "monhw raw: BA CE 0A",
                "a short MON-HW response still prints its raw bytes");
  check(gps.monHwPolls == 4, "a short response still queues the next poll");

  // gps ubx. Without a u-blox receiver it names the backend and stops before
  // polling NAV-SAT.
  gps.backend = Furble::GPS::backend_t::NMEA;
  const Result noUbx = runDirect("gps ubx");
  check(noUbx.rc == 0, "gps ubx returns success on an NMEA receiver");
  checkContains(noUbx.out, "backend: nmea", "gps ubx names the backend");
  checkContains(noUbx.out, "ubx: no u-blox receiver identified",
                "gps ubx says when no u-blox receiver was identified");
  check(gps.ubxSatPolls == 0, "gps ubx does not poll NAV-SAT without a u-blox receiver");

  // gps text. The vendor text twin: identity, plan and command outcome, and a
  // backend it can name without a receiver.
  gps.backend = Furble::GPS::backend_t::QUECTEL;
  gps.text = {};
  const Result noText = runDirect("gps text");
  check(noText.rc == 0, "gps text returns success without an answer");
  checkContains(noText.out, "backend: quectel", "gps text names the detected backend");
  checkContains(noText.out, "dialect: quectel", "gps text names the dialect");
  checkContains(noText.out, "model: unknown", "an unreported model prints unknown");
  checkContains(noText.out, "configured: no", "an unconfigured receiver says so");
  checkContains(noText.out, "save: not tried", "an unsaved receiver says so");
  checkContains(noText.out, "last: unknown none", "no command has finished yet");

  // A configured receiver whose platform and standby settings asked for
  // nothing says so rather than claiming a command was sent.
  gps.text = {};
  gps.text.configured = true;
  const Result nothing = runDirect("gps text");
  checkContains(nothing.out, "platform: not requested",
                "a platform setting that sent nothing is not reported as sent");
  checkContains(nothing.out, "standby: not requested",
                "a standby that was never asked for is not reported as sent");
  gps.text = {};

  // A configured Quectel receiver reports what the plan sent and how the last
  // command ended, including a refusal the driver reported rather than hid.
  gps.text.have_version = true;
  gps.text.model = "LC29HAANR01A04S";
  gps.text.firmware = "2022/11/04 16:39:48";
  gps.text.configured = true;
  gps.text.rate_ms = 200;
  gps.text.gnss = 0x09;
  gps.text.sbas = true;
  gps.text.sentences = 0;
  gps.text.sentences_set = true;
  gps.text.psm_refused = true;
  gps.text.platform = 1;
  gps.text.acks = 7;
  gps.text.naks = 1;
  gps.text.save = 1;
  gps.text.last_op = static_cast<uint8_t>(Furble::GpsText::Op::SENTENCES);
  gps.text.last_verdict = static_cast<uint8_t>(Furble::GpsText::Verdict::ACKED);
  const Result configured = runDirect("gps text");
  checkContains(configured.out, "model: LC29HAANR01A04S", "the version string is reported");
  checkContains(configured.out, "firmware: 2022/11/04 16:39:48", "the build stamp is reported");
  checkContains(configured.out, "rate_ms: 200", "the rate the plan sent is reported");
  checkContains(configured.out, "platform: sent", "a platform command that went out is reported");
  checkContains(configured.out, "standby: refused", "a refused standby is reported");
  checkContains(configured.out, "save: saved", "a finished save is reported");
  checkContains(configured.out, "readback: on", "a trusted read-back reports on");
  checkContains(configured.out, "flash: allowed", "saves are allowed until bounded");
  checkContains(configured.out, "acks: 7", "the acknowledgement count is reported");
  checkContains(configured.out, "last: sentences acked", "the last command and verdict print");
  // The session bounds on the read-back report themselves (plan 388).
  gps.text.readback_off = true;
  gps.text.flash_off = true;
  const Result bounded = runDirect("gps text");
  checkContains(bounded.out, "readback: off", "a distrusted read-back reports off");
  checkContains(bounded.out, "flash: stopped", "stopped saves are reported");
  gps.backend = Furble::GPS::backend_t::UNICORE;
  gps.text = {};
  const Result unicore = runDirect("gps text");
  checkContains(unicore.out, "backend: unicore", "the Unicore backend has its own name");
  checkContains(unicore.out, "dialect: unicore", "the Unicore dialect has its own name");
  gps.text = {};
  gps.backend = Furble::GPS::backend_t::NMEA;

  // gps status reports the backend the detection found, on the command every
  // backend shares.
  const Result status = runDirect("gps");
  checkContains(status.out, "backend: nmea", "the gps summary reports the detected backend");

  // A u-blox receiver that has not answered yet: no fix, nothing configured,
  // and the NAV-SAT wait gives up after its 1.5 s budget.
  gps.backend = Furble::GPS::backend_t::UBX;
  gps.ubx = {};
  // The firmware starts at CAPS_UNKNOWN: L1 signals, power save and GLONASS
  // still allowed, because those are the keys it has always written.
  gps.ubx.bands = 1;
  gps.ubx.psm_supported = true;
  gps.ubx.software = "ROM SPG 5.10 (7b202e)";
  gps.ubx.hardware = "000A0000";
  const Result bare = runDirect("gps ubx");
  check(bare.rc == 0, "gps ubx returns success before any answer");
  check(gps.ubxSatPolls == 1, "gps ubx polls NAV-SAT once");
  checkContains(bare.out, "module: unknown", "an unreported module prints unknown");
  checkContains(bare.out, "firmware: ROM SPG 5.10 (7b202e)",
                "without FWVER the software version stands in for the firmware");
  checkContains(bare.out, "protocol: unknown", "an unreported protocol prints unknown");
  checkContains(bare.out, "pvt_fix: none", "no NAV-PVT prints no fix");
  checkContains(bare.out, "config_verified: pending", "an unread configuration is pending");
  // The band capability is reported before the configuration, whichever way it
  // is known, and a receiver that has not been asked says so.
  checkContains(bare.out, "family: unidentified", "an unnamed firmware prints unidentified");
  checkContains(bare.out, "bands: L1 (MON-VER only, no L5 key written)",
                "a band no receiver confirmed is reported as a hint");
  checkContains(bare.out, "power_save_supported: true",
                "the pre-probe capability still allows power save");
  check(!contains(bare.out, "rate_ms:"), "an unconfigured receiver prints no plan");
  checkContains(bare.out, "sos_restore: unknown", "the restore state starts unknown");
  checkContains(bare.out, "sos_backup: not tried", "no backup was tried");
  checkContains(bare.out, "sats: no NAV-SAT answer within 1.5 s",
                "an unanswered NAV-SAT poll says so");

  // A configured receiver with a fix, a refused plan and a NAV-SAT answer.
  gps.ubx.module = "MAX-M10S";
  gps.ubx.firmware = "SPG 5.10";
  gps.ubx.protocol = "34.10";
  gps.ubx.have_pvt = true;
  gps.ubx.pvt_age_ms = 250;
  gps.ubx.pvt.fixType = 3;
  gps.ubx.pvt.numSV = 14;
  gps.ubx.pvt.hAcc = 1500;
  gps.ubx.pvt.vAcc = 2250;
  gps.ubx.pvt.tAcc = 30;
  gps.ubx.pvt.flags = 0x01 | (2 << 2);
  gps.ubx.config_verified = 2;
  gps.ubx.naks = 3;
  gps.ubx.configured = true;
  gps.ubx.gnss = 0x0b;
  gps.ubx.gnss_refused = true;
  gps.ubx.rate_ms = 1000;
  gps.ubx.bands = 3;
  gps.ubx.bands_probed = true;
  gps.ubx.family = 2;
  gps.ubx.psm_supported = false;
  gps.ubx.l5_written = true;
  gps.ubx.rate_clamped = true;
  gps.ubx.psm = Furble::Ubx::PSM_CYCLIC;
  gps.ubx.psm_refused = true;
  gps.ubx.ana = true;
  gps.ubx.backup_supply = true;
  gps.ubx.sos_restore = Furble::Ubx::SOS_RESTORE_OK;
  gps.ubx.sos_backup = 1;
  gps.ubx.have_sat = true;
  gps.ubx.sat_view = {6, 0, 4, 0, 0, 0, 0};
  gps.ubx.sat_used = {5, 0, 3, 0, 0, 0, 0};
  const Result full = runDirect("gps ubx");
  check(full.rc == 0, "gps ubx returns success with a full answer");
  checkContains(full.out, "backend: ubx", "a u-blox receiver reports its backend");
  checkContains(full.out, "module: MAX-M10S", "the module prints");
  checkContains(full.out, "firmware: SPG 5.10", "FWVER prints as the firmware");
  checkContains(full.out, "protocol: 34.10", "the protocol version prints");
  checkContains(full.out, "hardware: 000A0000", "the hardware version prints");
  checkContains(full.out, "pvt_fix: 3", "the NAV-PVT fix type prints");
  checkContains(full.out, "pvt_sats: 14", "the NAV-PVT satellite count prints");
  checkContains(full.out, "pvt_age: 250", "the NAV-PVT age prints");
  checkContains(full.out, "hacc_m: 1.50", "the horizontal accuracy prints in metres");
  checkContains(full.out, "vacc_m: 2.25", "the vertical accuracy prints in metres");
  checkContains(full.out, "tacc_ns: 30", "the time accuracy prints");
  checkContains(full.out, "psm_state: 2", "the power save state prints");
  checkContains(full.out, "config_verified: no", "a mismatched read back prints no");
  checkContains(full.out, "naks: 3", "the NAK count prints");
  checkContains(full.out, "gnss: 0x0b (refused, receiver default)",
                "a refused constellation set says so");
  checkContains(full.out, "rate_ms: 1000 (clamped to the receiver limit)",
                "a clamped rate says so");
  checkContains(full.out, "power_save: cyclic (refused with BeiDou B1C)",
                "a refused power save says so");
  checkContains(full.out, "assistnow_autonomous: true", "AssistNow Autonomous prints");
  checkContains(full.out, "family: F10 (SPG 6.00, L1 and L5)", "the firmware family prints");
  checkContains(full.out, "bands: L1 and L5 (asked the receiver)",
                "a confirmed band names its source");
  checkContains(full.out, "l5_signals: written", "a written L5 batch says so");
  checkContains(full.out, "backup_supply: true", "the backup supply prints");
  checkContains(full.out, "sos_restore: restored", "a restored backup prints");
  checkContains(full.out, "sos_backup: saved", "a saved backup prints");
  checkContains(full.out, "sats.gps: 5 used of 6", "the GPS constellation line prints");
  checkContains(full.out, "sats.galileo: 3 used of 4", "the Galileo constellation line prints");
  check(!contains(full.out, "sats.sbas"), "a constellation with nothing in view is skipped");

  // The remaining enum names.
  gps.ubx.config_verified = 1;
  gps.ubx.gnss_refused = false;
  gps.ubx.rate_clamped = false;
  gps.ubx.psm = Furble::Ubx::PSM_ON_OFF;
  gps.ubx.psm_refused = false;
  gps.ubx.sos_restore = Furble::Ubx::SOS_RESTORE_FAILED;
  gps.ubx.sos_backup = 2;
  const Result names = runDirect("gps ubx");
  checkContains(names.out, "config_verified: yes", "a matching read back prints yes");
  checkContains(names.out, "gnss: 0x0b\n", "an accepted constellation set has no note");
  checkContains(names.out, "power_save: on/off\n", "on/off power save prints");
  checkContains(names.out, "sos_restore: failed", "a failed restore prints");
  checkContains(names.out, "sos_backup: refused", "a refused backup prints");
  gps.ubx.psm = 0;
  gps.ubx.sos_restore = Furble::Ubx::SOS_RESTORE_NONE;
  checkContains(runDirect("gps ubx").out, "power_save: off", "no power save prints off");
  checkContains(runDirect("gps ubx").out, "sos_restore: none", "no saved backup prints none");
  gps.ubx.sos_restore = 9;
  checkContains(runDirect("gps ubx").out, "sos_restore: not reported",
                "an unknown restore code prints not reported");
  gps.backend = Furble::GPS::backend_t::UNKNOWN;
  gps.ubx = {};
}

// Test 6. Time, power and performance reporting.
void testTimePowerPerf(void) {
  std::cerr << "test: time, power and perf report their counters\n";
  ConsoleHost::resetDoubles();

  ConsoleHost::time().status = {
      true, true, false, 1788400000000000ULL, 250, Furble::TimeSource::GPS, 4};
  const Result time = runDirect("time status");
  check(time.rc == 0, "time status returns success");
  checkContains(time.out, "valid: true", "time status reports validity");
  checkContains(time.out, "epoch_us: 1788400000000000", "time status reports the epoch");
  checkContains(time.out, "uncertainty_ms: 250", "time status reports the uncertainty");
  checkContains(time.out, "source: gps", "time status names the source");
  checkContains(time.out, "rtc: true", "time status reports the RTC presence");
  checkContains(time.out, "rtc_battery_backed: false", "time status reports the RTC backing");
  checkContains(time.out, "nvs_writes: 4", "time status reports the NVS write count");
  checkContains(time.out, "timezone: UTC", "time status names the applied zone");
  checkContains(time.out, "timezone_source: manual", "time status names the manual source");
  checkContains(time.out, "utc: ", "time status reports plain UTC");
  checkContains(time.out, "local: ", "time status reports local civil time");
  checkContains(time.out, "tz_offset_minutes: 0", "time status reports the local offset");

  runDirect("settings set timezone auto");
  const Result autoTime = runDirect("time status");
  checkContains(autoTime.out, "timezone_selection: Auto (GPS)", "time status reports auto mode");
  checkContains(autoTime.out, "timezone_source: utc", "auto without a fix reports UTC");
  checkContains(autoTime.out, "timezone_derived: UTC", "no derived zone exists without a fix");
  runDirect("settings set timezone UTC");

  // Every clock source has to come back as a name.
  const std::vector<std::pair<Furble::TimeSource, std::string>> sources = {
      {Furble::TimeSource::NONE,      "none"     },
      {Furble::TimeSource::NVS,       "nvs"      },
      {Furble::TimeSource::RTC,       "rtc"      },
      {Furble::TimeSource::COMPANION, "companion"},
      {Furble::TimeSource::GPS,       "gps"      },
      {Furble::TimeSource::NTP,       "ntp"      },
  };
  for (const auto &source : sources) {
    ConsoleHost::time().status.source = source.first;
    checkContains(runDirect("time status").out, "source: " + source.second,
                  "time source reports as " + source.second);
  }
  ConsoleHost::time().status.source = Furble::TimeSource::GPS;

  checkContains(runDirect("time flush").out, "time: flushed", "time flush confirms the write");
  check(ConsoleHost::time().flushes == 1, "time flush reached the keeper");
  const Result badFlush = runDirect("time flush now");
  check(badFlush.rc != 0, "time flush rejects extra arguments");

  // Bare 'time' defaults to the status report.
  checkContains(runDirect("time").out, "valid: true", "bare time prints the status");

  const Result power = runDirect("power stats");
  check(power.rc == 0, "power stats returns success");
  checkContains(power.out, "lock.no_light_sleep.held:", "power stats reports the sleep lock");
  checkContains(power.out, "lock.cpu_freq_max.held:", "power stats reports the CPU lock");
  checkContains(power.out, "lock.apb_freq_max.held:", "power stats reports the APB lock");
  checkContains(power.out, "pm.locks: host double", "power stats dumps the platform locks");
  check(Furble::Platform::getInstance().dumpPMLocksCount() >= 1,
        "power stats reached the platform lock dump");

  // A real acquire shows up in the counters, so the report is not a constant.
  Furble::Power::getInstance().acquire(Furble::Power::LockType::CPU_FREQ_MAX, "console-test");
  const Result held = runDirect("power stats");
  checkContains(held.out, "lock.cpu_freq_max.held: 1", "an acquired lock is reported as held");
  checkContains(held.out, "lock.cpu_freq_max.owner.console-test: 1", "the lock owner is named");
  Furble::Power::getInstance().release(Furble::Power::LockType::CPU_FREQ_MAX, "console-test");

  // The battery drain logger. With a current sensor it reports milliamps.
  Furble::Platform::getInstance().setBatteryCaps({true, true, true, false});
  const Result log = runDirect("power log 1");
  check(log.rc == 0, "power log returns success");
  checkContains(log.out, "powerlog: timestamp_s,voltage_mv,level_pct,current_ma",
                "the power log prints its header");
  checkContains(log.out, "drain_ma", "the current sensor header names milliamps");
  checkContains(log.out, "powerlog: interval_s: 1", "the power log reports its interval");

  // The console task ticks the logger, so a line lands without further input.
  const long tickStart = ConsoleHost::captureOffset();
  const bool logged = waitFor(
      [tickStart] { return contains(ConsoleHost::capturedSince(tickStart), "powerlog: "); }, 4000);
  check(logged, "the console task emits a power log line on its own");
  checkContains(runDirect("power log off").out, "powerlog: off", "power log off stops the logger");

  // Without a current sensor the header switches to a percent per hour drain,
  // and the runtime estimate comes from the level slope instead.
  Furble::Platform::getInstance().setBatteryCaps({true, true, false, false});
  checkContains(runDirect("power log 1").out, "drain_pct_per_h",
                "a board without a current sensor logs percent per hour");
  Furble::Platform::getInstance().setBatterySample({
      {40, 3700, 0, false},
      40.0f, 3700.0f, 0.0f, 40
  });
  const long slopeStart = ConsoleHost::captureOffset();
  const bool slopeLogged = waitFor(
      [slopeStart] { return contains(ConsoleHost::capturedSince(slopeStart), "powerlog: "); },
      4000);
  check(slopeLogged, "the level slope logger emits a line without a current sensor");
  runDirect("power log off");
  Furble::Platform::getInstance().setBatteryCaps({true, true, true, true});
  Furble::Platform::getInstance().setBatterySample({
      {72, 3900, -110, false},
      72.0f, 3900.0f, -110.0f, 72
  });

  checkContains(runDirect("power log 0").out, "expected an interval from 1 to 86400 seconds or off",
                "a zero interval is rejected");
  checkContains(runDirect("power log later").out, "expected an interval from 1 to 86400",
                "a non-numeric interval is rejected");
  checkContains(runDirect("power log").out, "usage: power log <seconds> | off",
                "power log needs an argument");
  checkContains(runDirect("power stats extra").out, "usage: power stats",
                "power stats rejects extra arguments");

  const Result heap = runDirect("perf heap");
  check(heap.rc == 0, "perf heap returns success");
  checkContains(heap.out, "heap.internal.free:", "perf heap reports the internal heap");
  checkContains(heap.out, "heap.dma.largest_block:", "perf heap reports the DMA heap");
  checkContains(heap.out, "heap.spiram.minimum_free:", "perf heap reports PSRAM");

  // 'heap trace' runs against the esp_heap_trace double. The host largest
  // internal block is 50,009 bytes and a host record is 56, so 1,000 records
  // fail the twice-the-buffer admission and 100 pass it.
  ConsoleHost::HeapTraceState &trace = ConsoleHost::heapTrace();
  checkContains(runDirect("heap trace").out, "usage: heap trace", "heap trace needs a verb");
  for (const char *bad : {"heap trace start 0", "heap trace start 1001", "heap trace start x"}) {
    checkContains(runDirect(bad).out, "records must be 1 to 1000", bad);
  }
  checkContains(runDirect("heap trace dump").out, "no heap trace recorded",
                "dump before any trace reports none");
  checkContains(runDirect("heap trace stop").out, "heap trace is not running",
                "stop before start is rejected");
  const Result tooBig = runDirect("heap trace start 1000");
  check(tooBig.rc != 0, "a buffer over half the largest block is refused");
  checkContains(tooBig.out, "largest internal block is", "the refusal names the block");
  check(trace.initRecords == 0, "a refused buffer never reaches the tracer");

  trace.initResult = ESP_ERR_INVALID_STATE;
  checkContains(runDirect("heap trace start").out, "heap trace start failed",
                "an init failure is reported");
  trace.initResult = ESP_OK;
  checkContains(runDirect("heap trace dump").out, "no heap trace recorded",
                "a failed init leaves no buffer to dump");
  trace.startResult = ESP_FAIL;
  checkContains(runDirect("heap trace start").out, "heap trace start failed",
                "a start failure is reported");
  trace.startResult = ESP_OK;
  checkContains(runDirect("heap trace dump").out, "no heap trace recorded",
                "a failed start leaves no buffer to dump");

  checkContains(runDirect("heap trace start 50").out, "heap_trace: started, 50 records",
                "heap trace start reports the record count");
  check((trace.initRecords == 50) && trace.running, "the tracer was initialized and started");
  checkContains(runDirect("heap trace start").out, "already running", "a second start is rejected");
  checkContains(runDirect("heap trace stop").out, "heap_trace: stopped, 3 records held",
                "stop reports the held records");
  check(!trace.running, "the tracer stopped");
  const Result dump = runDirect("heap trace dump");
  check((dump.rc == 0) && (trace.dumps == 1), "dump reaches the tracer once");

  const Result tasks = runDirect("perf tasks");
  check(tasks.rc == 0, "perf tasks returns success");
  checkContains(tasks.out, "perf.tasks.window_ms: 1000", "perf tasks reports its window");
  checkContains(tasks.out, "perf.tasks.count:", "perf tasks reports the task count");
  checkContains(tasks.out, "task.console.priority:", "perf tasks reports the console task");
  checkContains(tasks.out, "task.console.cpu_pct:", "perf tasks reports per task CPU");
  checkContains(tasks.out,
                "task.console.stack_high_watermark:", "perf tasks reports the stack headroom");

  // More tasks than the snapshot holds must be reported, not silently counted
  // as zero. This is the guard on the fixed overflow.
  ConsoleHost::misc().syntheticTasks = 40;
  const Result overflow = runDirect("perf tasks");
  check(overflow.rc != 0, "an overflowing task snapshot fails");
  checkContains(overflow.out, "more than 24 tasks", "the snapshot overflow is reported");
  ConsoleHost::misc().syntheticTasks = 0;

  checkContains(runDirect("perf heap extra").out, "usage: perf heap",
                "perf heap rejects extra arguments");
  checkContains(runDirect("perf tasks extra").out, "usage: perf tasks",
                "perf tasks rejects extra arguments");

  // The LVGL statistics and overlay are queued for the UI task.
  ConsoleHost::ui().requests.clear();
  runDirect("perf lvgl");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::PERF
            && ConsoleHost::ui().requests.back().arg == -1,
        "perf lvgl asks the UI task to print its statistics");
  checkContains(runDirect("perf lvgl overlay on").out, "queued: perf lvgl overlay on",
                "perf lvgl overlay on is queued");
  check(ConsoleHost::ui().requests.back().arg == 1, "the overlay request carries the on argument");
  checkContains(runDirect("perf lvgl overlay maybe").out, "usage: perf lvgl overlay on | off",
                "a bad overlay argument prints usage");
  checkContains(runDirect("perf lvgl nonsense arg").out, "usage: perf lvgl",
                "an unknown lvgl argument prints usage");
}

// Test 7. The bluetooth debug tree, asserted at the boundary double.
void testBt(void) {
  std::cerr << "test: the bt command tree parses and reaches the debug backend\n";
  ConsoleHost::resetDoubles();
  auto &bt = ConsoleHost::btDebug();

  runDirect("bt scan");
  check(bt.startScanCalls == 1 && bt.lastScanSeconds == 10 && !bt.lastScanDuplicates,
        "bare bt scan runs a ten second de-duplicated scan");
  runDirect("bt scan 30");
  check(bt.lastScanSeconds == 30, "bt scan takes a duration");
  runDirect("bt scan all 5");
  check(bt.lastScanSeconds == 5 && bt.lastScanDuplicates,
        "bt scan all keeps duplicate advertisements");
  runDirect("bt scan stop");
  check(bt.stopScanCalls == 1, "bt scan stop reaches the backend");
  checkContains(runDirect("bt scan 99999").out, "expected 1-3600 seconds",
                "an out of range scan duration is rejected");
  bt.scanResult = false;
  checkContains(runDirect("bt scan").out, "bt scan unavailable", "a refused scan is reported");
  bt.scanResult = true;
  bt.stopScanResult = false;
  checkContains(runDirect("bt scan stop").out, "no bt scan active",
                "stopping an idle scan is reported");
  bt.stopScanResult = true;

  runDirect("bt explore aa:bb:cc:dd:ee:ff");
  check(bt.startExploreCalls == 1 && bt.lastExploreAddress == "aa:bb:cc:dd:ee:ff"
            && bt.lastPairMode == Furble::BtDebug::PairMode::NONE && !bt.lastExploreKeep,
        "bt explore passes the address through with no pairing");
  runDirect("bt explore aa:bb:cc:dd:ee:ff pair just-works keep");
  check(bt.lastPairMode == Furble::BtDebug::PairMode::JUST_WORKS && bt.lastExploreKeep,
        "bt explore parses the pair mode and the keep flag");
  runDirect("bt explore aa:bb:cc:dd:ee:ff numeric-display");
  check(bt.lastPairMode == Furble::BtDebug::PairMode::NUMERIC_DISPLAY,
        "a bare pair mode is accepted");
  checkContains(runDirect("bt explore not-an-address").out, "usage: bt explore",
                "a malformed address prints usage");
  checkContains(runDirect("bt explore aa:bb:cc:dd:ee:ff keep keep").out, "duplicate keep",
                "a duplicated keep flag is rejected");
  checkContains(runDirect("bt explore aa:bb:cc:dd:ee:ff pair nonsense").out, "expected pair none",
                "an unknown pair mode is rejected");
  runDirect("bt explore read");
  check(bt.readExploreCalls == 1, "bt explore read reaches the backend");
  runDirect("bt explore stop keep");
  check(bt.stopExploreCalls == 1 && bt.lastStopExploreKeep,
        "bt explore stop keep preserves the bond");
  checkContains(runDirect("bt explore stop nonsense").out, "usage: bt explore stop [keep]",
                "an unknown stop argument prints usage");

  runDirect("bt pair yes");
  check(bt.pairConfirmCalls == 1 && bt.lastPairAccept, "bt pair yes confirms");
  runDirect("bt pair no");
  check(bt.pairConfirmCalls == 2 && !bt.lastPairAccept, "bt pair no rejects");
  runDirect("bt pair key 123456");
  check(bt.pairKeyCalls == 1 && bt.lastPairKey == 123456, "bt pair key passes the passkey");
  checkContains(runDirect("bt pair key 12345").out, "usage: bt pair key <6 digits>",
                "a short passkey is rejected");
  checkContains(runDirect("bt pair key abcdef").out, "usage: bt pair key <6 digits>",
                "a non-numeric passkey is rejected");
  bt.pairResult = false;
  checkContains(runDirect("bt pair yes").out, "no pairing confirmation pending",
                "confirming with nothing pending is reported");
  bt.pairResult = true;

  // The GATT journal is real: it is the shared BtDebugJournal the firmware uses.
  checkContains(runDirect("bt journal on").out, "journal: on", "the journal turns on");
  checkContains(runDirect("bt journal dump").out, "", "the journal dumps");
  const Result dumpN = runDirect("bt journal dump 5");
  check(dumpN.rc == 0, "a bounded journal dump returns success");
  checkContains(runDirect("bt journal dump x").out, "usage: bt journal dump [n]",
                "a non-numeric dump count is rejected");
  checkContains(runDirect("bt journal clear").out, "journal: clear", "the journal clears");
  checkContains(runDirect("bt journal off").out, "journal: off", "the journal turns off");
  checkContains(runDirect("bt journal nonsense").out, "usage: bt journal on|off|dump [n]|clear",
                "an unknown journal subcommand prints usage");
}

// Test 8. The command boundaries that reach a subsystem: infrared, feedback,
// the saved camera list, scanning, connect and the restart.
void testBoundaryCommands(void) {
  std::cerr << "test: the hardware-bound commands reach their boundary\n";
  ConsoleHost::resetDoubles();

  // Infrared is gated twice: on the board having an emitter, and on the
  // setting. Both refusals must be distinguishable by a host script.
  ConsoleHost::ir().supported = false;
  const Result noEmitter = runDirect("ir fire");
  check(noEmitter.rc != 0, "ir fire fails without an emitter");
  checkContains(noEmitter.out, "no ir emitter on this board", "the missing emitter is named");
  ConsoleHost::ir().supported = true;

  runDirect("settings set ir off");
  const Result disabled = runDirect("ir fire");
  check(disabled.rc != 0, "ir fire fails while infrared is disabled");
  checkContains(disabled.out, "ir is disabled", "the disabled setting is named");

  runDirect("settings set ir on");
  checkContains(runDirect("ir fire").out, "queued: ir fire", "ir fire reports the queued pulse");
  check(ConsoleHost::ir().fires == 1 && !ConsoleHost::ir().lastHadProtocol,
        "ir fire with no protocol uses the configured one");
  runDirect("ir fire 2");
  check(ConsoleHost::ir().lastHadProtocol
            && ConsoleHost::ir().lastProtocol == Furble::IR::protocol_t::CANON,
        "ir fire takes an explicit protocol");
  checkContains(runDirect("ir fire 9").out, "expected a protocol from 0-3",
                "an out of range protocol is rejected");
  runDirect("settings set ir off");

  // Feedback patterns are queued for the UI task, one request per event name.
  ConsoleHost::ui().requests.clear();
  const char *events[] = {"shutter", "countdown", "connect", "disconnect", "battery"};
  for (const char *event : events) {
    const Result feedback = runDirect(std::string("feedback test ") + event);
    check(feedback.rc == 0, std::string("feedback test ") + event + " returns success");
  }
  check(ConsoleHost::ui().requests.size() == 5, "every feedback event queued a UI request");
  for (const auto &request : ConsoleHost::ui().requests) {
    check(request.request == Furble::UI::Request::FEEDBACK_TEST,
          "the feedback request is the test request");
  }
  checkContains(runDirect("feedback test nonsense").out, "expected shutter, countdown",
                "an unknown feedback event is rejected");

  // The saved camera list, the scan and the connect requests all belong to the
  // UI task, so the console queues them.
  ConsoleHost::ui().requests.clear();
  runDirect("cameras list");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::CAMERAS
            && ConsoleHost::ui().requests.back().arg == 1,
        "cameras list asks the UI task to reload and print the saved list");

  Furble::Scan::getInstance().setActive(true);
  const Result scanList = runDirect("scan list");
  checkContains(scanList.out, "active: true", "scan list reports a running scan");
  Furble::Scan::getInstance().setActive(false);
  checkContains(runDirect("scan list").out, "active: false", "scan list reports an idle scan");

  ConsoleHost::ui().requests.clear();
  checkContains(runDirect("scan start").out, "queued: scan start", "scan start is queued");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::SCAN
            && ConsoleHost::ui().requests.back().arg == 1,
        "scan start carries the start argument");
  checkContains(runDirect("scan stop").out, "queued: scan stop", "scan stop is queued");
  check(ConsoleHost::ui().requests.back().arg == 0, "scan stop carries the stop argument");

  ConsoleHost::ui().requests.clear();
  checkContains(runDirect("connect").out, "queued: connect",
                "a bare connect uses the multi-connect selection");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::CONNECT
            && ConsoleHost::ui().requests.back().arg == -1,
        "a bare connect queues the negative index");
  runDirect("connect 2");
  check(ConsoleHost::ui().requests.back().arg == 2, "connect takes a saved camera index");
  checkContains(runDirect("connect -1").out, "expected a camera index",
                "a negative index is rejected");
  checkContains(runDirect("connect abc").out, "expected a camera index",
                "a non-numeric index is rejected");

  checkContains(runDirect("disconnect").out, "queued: disconnect", "disconnect is queued");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::DISCONNECT,
        "disconnect queues the disconnect request");

  // The audit runs on the UI task, which owns the widget tree.
  ConsoleHost::ui().requests.clear();
  check(runDirect("ui audit").rc == 0, "ui audit returns success");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::AUDIT,
        "ui audit is queued for the UI task");

  // The inertial sensor probe.
  M5.Imu.setEnabled(false);
  M5.Imu.setType(m5::imu_none);
  const Result imuOff = runDirect("imu status");
  check(imuOff.rc == 0, "imu status returns success with no sensor");
  checkContains(imuOff.out, "type: none", "imu status names a missing sensor");
  checkContains(imuOff.out, "enabled: false", "imu status reports the sensor as off");
  checkContains(imuOff.out, "accel: false", "imu status skips the sample when off");

  // Every sensor part number has to come back as a name.
  M5.Imu.setEnabled(true);
  const std::vector<std::pair<m5::imu_t, std::string>> imus = {
      {m5::imu_none,    "none"   },
      {m5::imu_unknown, "unknown"},
      {m5::imu_sh200q,  "sh200q" },
      {m5::imu_mpu6050, "mpu6050"},
      {m5::imu_mpu6886, "mpu6886"},
      {m5::imu_mpu9250, "mpu9250"},
      {m5::imu_bmi270,  "bmi270" },
  };
  for (const auto &imu : imus) {
    M5.Imu.setType(imu.first);
    checkContains(runDirect("imu status").out, "type: " + imu.second,
                  "the inertial sensor reports as " + imu.second);
  }

  M5.Imu.setType(m5::imu_bmi270);
  M5.Imu.setAccel(0.1f, 0.2f, 0.9f);
  M5.Imu.setGyro(1.5f, -2.5f, 0.0f);
  const Result imuOn = runDirect("imu status");
  checkContains(imuOn.out, "type: bmi270", "imu status names the sensor");
  checkContains(imuOn.out, "accel: true 0.100 0.200 0.900", "imu status reports the accelerometer");
  checkContains(imuOn.out, "gyro: true 1.500 -2.500 0.000", "imu status reports the gyroscope");
  M5.Imu.setType(m5::imu_mpu6886);

  // The restart is a real code path, the platform double just counts it.
  const uint32_t restarts = Furble::Platform::getInstance().restartCount();
  checkContains(runDirect("reboot").out, "reboot: now", "reboot announces itself");
  check(Furble::Platform::getInstance().restartCount() == restarts + 1,
        "reboot reached the platform restart");
}

// Test 9. The flash preparation state machine, which disarms the external PMIC
// watchdog so a serial upload cannot be interrupted.
void testFlashStateMachine(void) {
  std::cerr << "test: flash prepare and cancel drive the PMIC watchdog\n";
  ConsoleHost::resetDoubles();
  auto &platform = Furble::Platform::getInstance();

  platform.setFlashPrepareShouldFail(false);
  platform.setFlashCancelShouldFail(false);
  runDirect("flash cancel");

  const Result prepare = runDirect("flash prepare");
  check(prepare.rc == 0, "flash prepare returns success");
  checkContains(prepare.out, "flash.ready: true", "flash prepare reports readiness");
  checkContains(prepare.out, "flash.watchdog: disabled", "flash prepare disarms the watchdog");
  checkContains(prepare.out, "flash.download_recovery: unlocked", "the download lock is released");
  check(platform.isFlashReady(), "the PMIC is left disarmed");

  const Result cancel = runDirect("flash cancel");
  check(cancel.rc == 0, "flash cancel returns success");
  checkContains(cancel.out, "flash.ready: false", "flash cancel reports the state change");
  checkContains(cancel.out, "flash.watchdog: armed", "flash cancel re-arms the watchdog");
  check(!platform.isFlashReady(), "the PMIC is left armed");

  // A PMIC that refuses must be reported, never silently treated as prepared.
  platform.setFlashPrepareShouldFail(true);
  const Result refused = runDirect("flash prepare");
  check(refused.rc != 0, "a refused preparation fails");
  checkContains(refused.out, "PMIC flash preparation failed",
                "a refused preparation names the physical recovery path");
  check(!platform.isFlashReady(), "a refused preparation leaves the watchdog armed");
  platform.setFlashPrepareShouldFail(false);

  runDirect("flash prepare");
  platform.setFlashCancelShouldFail(true);
  const Result refusedCancel = runDirect("flash cancel");
  check(refusedCancel.rc != 0, "a refused restore fails");
  checkContains(refusedCancel.out, "PMIC watchdog restore failed",
                "a refused restore warns to keep the device powered");
  platform.setFlashCancelShouldFail(false);
  runDirect("flash cancel");
}

// Test 10. Log level control, the one command that reconfigures the firmware's
// own diagnostics.
void testLogLevels(void) {
  std::cerr << "test: log sets the level for a tag\n";
  ConsoleHost::resetDoubles();

  const Result set = runDirect("log furble verbose");
  check(set.rc == 0, "log returns success");
  checkContains(set.out, "log: furble verbose", "log echoes the tag and level");
  check(ConsoleHost::misc().lastLogTag == "furble", "the tag reached the log subsystem");
  check(ConsoleHost::misc().lastLogLevel == ESP_LOG_VERBOSE, "the level reached the log subsystem");

  // A prefix is enough, so 'v' means verbose and 'w' means warn.
  runDirect("log * w");
  check(ConsoleHost::misc().lastLogTag == "*" && ConsoleHost::misc().lastLogLevel == ESP_LOG_WARN,
        "a level prefix and the wildcard tag both work");
  runDirect("log furble none");
  check(ConsoleHost::misc().lastLogLevel == ESP_LOG_NONE, "none silences a tag");

  const Result unknown = runDirect("log furble shouty");
  check(unknown.rc != 0, "an unknown level fails");
  checkContains(unknown.out, "expected none, error, warn, info, debug or verbose",
                "the level error names the levels");
  const Result missing = runDirect("log furble");
  check(missing.rc != 0, "log without a level fails");
  checkContains(missing.out, "usage: log <tag>", "log prints its usage");
}

// Test 11. Provisioning: a real TLV blob decoded and applied through the
// production decoder and the real Settings store.
void testProvision(void) {
  std::cerr << "test: provision decodes and applies a real TLV blob\n";
  ConsoleHost::resetDoubles();

  // brightness is wire id 1, a u8. WiFi and companion credentials are optional
  // fields the provisioning backend applies; MQTT applies only in an MQTT image.
  Furble::ProvisionTLV::ProvisionBundle bundle;
  Furble::ProvisionTLV::SettingValue brightness;
  brightness.wireId = 1;
  brightness.type = Furble::ProvisionTLV::ValueType::U8;
  brightness.value = {99};
  bundle.settings.push_back(brightness);
  const Furble::ProvisionTLV::ByteString text {'f', 'u', 'r', 'b', 'l', 'e'};
  // The passphrase is the one field with a minimum length: WPA2-PSK and
  // WPA3-SAE both need at least 8 characters.
  const Furble::ProvisionTLV::ByteString passphrase {'f', 'u', 'r', 'b', 'l', 'e', 'p', 's', 'k'};
  bundle.wifiSsid = text;
  bundle.wifiPsk = passphrase;
  bundle.companionPassword = text;
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  // An MQTT image validates the URI before it stores it.
  bundle.mqttUri =
      Furble::ProvisionTLV::ByteString {'m', 'q', 't', 't', ':', '/', '/', 'h', 'u', 'b'};
#else
  bundle.mqttUri = text;
#endif
  bundle.mqttUsername = text;
  bundle.mqttPassword = text;
  bundle.mqttBaseTopic = text;

  std::vector<uint8_t> encoded;
  if (!check(Furble::ProvisionTLV::encode(bundle, encoded), "the test blob encodes")) {
    return;
  }

  static const char *HEX = "0123456789abcdef";
  std::string hex;
  for (const uint8_t byte : encoded) {
    hex.push_back(HEX[byte >> 4]);
    hex.push_back(HEX[byte & 0x0f]);
  }

#if defined(FURBLE_MQTT) && FURBLE_MQTT
  const size_t mqttReloadsBefore = Furble::MQTT::reloadSettingCalls;
#endif
  const Result applied = runDirect("provision " + hex);
  check(applied.rc == 0, "a valid blob returns success");
  // The MQTT fields are settings 57 to 60, so the provisioning path owes the
  // live client the same reload `settings set` gives them. Without the MQTT
  // cases in reloadProvisionSetting() a running client keeps the old URI and
  // credentials cached.
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  check(Furble::MQTT::reloadSettingCalls > mqttReloadsBefore,
        "provisioned MQTT fields reload the live MQTT settings cache");
#endif
  checkContains(applied.out,
                "provision: decoded " + std::to_string(encoded.size()) + " bytes as hex",
                "the blob is reported as hex with its length");
  // WiFi and companion credentials apply locally. MQTT fields apply as
  // settings 57 to 60 in an MQTT image and are deferred in any other, and the
  // line each one prints has to say which, because the installer reads it.
  for (const char *field : {"mqtt_uri", "mqtt_username", "mqtt_password", "mqtt_base_topic"}) {
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    checkContains(applied.out, std::string("provision: ") + field + " applied\n",
                  std::string(field) + " is named as applied");
    check(!contains(applied.out, std::string("provision: ") + field + " parsed (not applied"),
          std::string(field) + " is not named as deferred in an MQTT image");
#else
    checkContains(applied.out, std::string("provision: ") + field + " parsed (not applied",
                  std::string(field) + " is named as deferred");
#endif
  }
  checkContains(applied.out, "provision: wifi_ssid applied", "the WiFi SSID field is applied");
  checkContains(applied.out, "provision: wifi_psk applied", "the WiFi PSK field is applied");
  // A deferred field carries a secret, so its value must never be printed.
  check(!contains(applied.out, "furble\n"), "no deferred field value is printed");
  checkContains(applied.out, "provision: setting 1 (brightness) applied",
                "an applied setting names its key");
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  checkContains(applied.out, "8 field(s) applied, 0 field(s) deferred",
                "the summary counts the MQTT fields as applied");
  check(Furble::Settings::load<std::string>(Furble::Settings::MQTT_URI) == "mqtt://hub",
        "the provisioned broker reached the real Settings store");
  check(Furble::Settings::load<std::string>(Furble::Settings::MQTT_BASE) == "furble",
        "the provisioned base topic reached the real Settings store");
#else
  checkContains(applied.out, "4 field(s) applied, 4 field(s) deferred",
                "the summary counts applied and deferred fields");
#endif
  check(!contains(applied.out, "companion_password parsed (not applied"),
        "the companion password is no longer deferred");
  check(Furble::Settings::load<uint8_t>(Furble::Settings::BRIGHTNESS) == 99,
        "the provisioned value reached the real Settings store");
  check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "furble",
        "the provisioned SSID reached the real Settings store");
  check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_PSK) == "furblepsk",
        "the provisioned PSK reached the real Settings store");

  // The gesture settings apply immediately, so a provision write must start the
  // 50 Hz timer rather than waiting for the next boot. reloadProvisionSetting()
  // is the only writer that reaches the UI here: deleting its IMU cases makes
  // this fail.
  {
    Furble::ProvisionTLV::ProvisionBundle gestures;
    Furble::ProvisionTLV::SettingValue wake;
    wake.wireId = 72;
    wake.type = Furble::ProvisionTLV::ValueType::U8;
    wake.value = {3};
    gestures.settings.push_back(wake);
    Furble::ProvisionTLV::SettingValue trigger;
    trigger.wireId = 73;
    trigger.type = Furble::ProvisionTLV::ValueType::BOOL;
    trigger.value = {1};
    gestures.settings.push_back(trigger);

    std::vector<uint8_t> gestureBytes;
    if (check(Furble::ProvisionTLV::encode(gestures, gestureBytes), "the gesture blob encodes")) {
      std::string gestureHex;
      for (const uint8_t byte : gestureBytes) {
        gestureHex.push_back(HEX[byte >> 4]);
        gestureHex.push_back(HEX[byte & 0x0f]);
      }
      const unsigned before = ConsoleHost::ui().gestureNotifications;
      const Result gestureRun = runDirect("provision " + gestureHex);
      check(gestureRun.rc == 0, "the gesture blob applies");
      check(Furble::Settings::load<uint8_t>(Furble::Settings::IMU_WAKE) == 3,
            "a provisioned imu_wake reaches the real Settings store");
      check(Furble::Settings::load<bool>(Furble::Settings::IMU_TRIG),
            "a provisioned imu_trigger reaches the real Settings store");
      check(ConsoleHost::ui().gestureNotifications >= before + 2,
            "a provisioned gesture setting notifies the UI task");
    }
  }

  // An empty bundle is valid and reports that it carried nothing.
  Furble::ProvisionTLV::ProvisionBundle empty;
  std::vector<uint8_t> emptyBytes;
  if (Furble::ProvisionTLV::encode(empty, emptyBytes)) {
    std::string emptyHex;
    for (const uint8_t byte : emptyBytes) {
      emptyHex.push_back(HEX[byte >> 4]);
      emptyHex.push_back(HEX[byte & 0x0f]);
    }
    if (!emptyHex.empty()) {
      checkContains(runDirect("provision " + emptyHex).out, "provision: no fields",
                    "an empty bundle reports no fields");
    }
  }

  const Result badText = runDirect("provision nothex!!");
  check(badText.rc != 0, "an undecodable blob fails");
  checkContains(badText.out, "error: provision:", "the text decode error is reported");

  const Result truncated = runDirect("provision " + hex.substr(0, hex.size() - 6));
  check(truncated.rc != 0, "a truncated blob fails");
  checkContains(truncated.out, "error: provision:", "the byte decode error is reported");

  const Result noArg = runDirect("provision");
  check(noArg.rc != 0, "provision without a blob fails");
  checkContains(noArg.out, "usage: provision <hex|base64 TLV blob>", "provision prints its usage");

  // Restore a sane brightness for any later assertion.
  runDirect("settings set brightness 128");
}

std::string toHex(const std::vector<uint8_t> &bytes) {
  static const char *HEX = "0123456789abcdef";
  std::string out;
  for (const uint8_t byte : bytes) {
    out.push_back(HEX[byte >> 4]);
    out.push_back(HEX[byte & 0x0f]);
  }
  return out;
}

std::string toBase64(const std::vector<uint8_t> &bytes) {
  static const char *ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t index = 0;
  for (; index + 2 < bytes.size(); index += 3) {
    const uint32_t chunk = (static_cast<uint32_t>(bytes[index]) << 16)
                           | (static_cast<uint32_t>(bytes[index + 1]) << 8)
                           | static_cast<uint32_t>(bytes[index + 2]);
    out.push_back(ALPHABET[(chunk >> 18) & 0x3f]);
    out.push_back(ALPHABET[(chunk >> 12) & 0x3f]);
    out.push_back(ALPHABET[(chunk >> 6) & 0x3f]);
    out.push_back(ALPHABET[chunk & 0x3f]);
  }
  if ((bytes.size() - index) == 1) {
    const uint32_t chunk = static_cast<uint32_t>(bytes[index]) << 16;
    out.push_back(ALPHABET[(chunk >> 18) & 0x3f]);
    out.push_back(ALPHABET[(chunk >> 12) & 0x3f]);
    out.append("==");
  } else if ((bytes.size() - index) == 2) {
    const uint32_t chunk = (static_cast<uint32_t>(bytes[index]) << 16)
                           | (static_cast<uint32_t>(bytes[index + 1]) << 8);
    out.push_back(ALPHABET[(chunk >> 18) & 0x3f]);
    out.push_back(ALPHABET[(chunk >> 12) & 0x3f]);
    out.push_back(ALPHABET[(chunk >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

std::vector<uint8_t> provisionRecord(uint8_t rawTag,
                                     Furble::ProvisionTLV::ValueType type,
                                     const std::vector<uint8_t> &value) {
  std::vector<uint8_t> bytes = {rawTag, static_cast<uint8_t>(type),
                                static_cast<uint8_t>(value.size())};
  bytes.insert(bytes.end(), value.begin(), value.end());
  return bytes;
}

void appendBytes(std::vector<uint8_t> &target, const std::vector<uint8_t> &source) {
  target.insert(target.end(), source.begin(), source.end());
}

// Test 11b. The same provisioning command typed at the serial transport, which
// is exactly what the web installer's config step does. The line editor, the
// echo, esp_console_run() and the command handler all run, so the browser half
// is tested against the real receive path rather than a direct dispatch.
void testProvisionReceivePath(void) {
  std::cerr << "test: provision receive path applies one line and rejects bad frames\n";
  ConsoleHost::resetDoubles();

  const auto textBytes = [](const char *value) {
    return std::vector<uint8_t>(value, value + std::strlen(value));
  };
  const uint8_t SSID_TAG = static_cast<uint8_t>(Furble::ProvisionTLV::FieldTag::WIFI_SSID)
                           | Furble::ProvisionTLV::REQUIRED_TAG_BIT;
  const uint8_t PSK_TAG = static_cast<uint8_t>(Furble::ProvisionTLV::FieldTag::WIFI_PSK)
                          | Furble::ProvisionTLV::REQUIRED_TAG_BIT;
  const uint8_t SETTING_TAG = static_cast<uint8_t>(Furble::ProvisionTLV::FieldTag::SETTING)
                              | Furble::ProvisionTLV::REQUIRED_TAG_BIT;

  Furble::Settings::save<std::string>(Furble::Settings::WIFI_SSID, "seed-network");
  Furble::Settings::save<std::string>(Furble::Settings::WIFI_PSK, "seed-passphrase");
  Furble::Settings::save<uint8_t>(Furble::Settings::BRIGHTNESS, 111);

  // A complete bundle typed at the port. base64 is the encoding the browser
  // uses, so this covers the decoder branch the flasher depends on.
  {
    Furble::ProvisionTLV::ProvisionBundle bundle;
    bundle.wifiSsid = textBytes("typed-net");
    bundle.wifiPsk = textBytes("typed-secret");
    Furble::ProvisionTLV::SettingValue brightness;
    brightness.wireId = 1;
    brightness.type = Furble::ProvisionTLV::ValueType::U8;
    brightness.value = {42};
    bundle.settings.push_back(brightness);
    std::vector<uint8_t> encoded;
    if (check(Furble::ProvisionTLV::encode(bundle, encoded), "the typed bundle encodes")) {
      const std::string base64 = toBase64(encoded);
      const std::string output = ConsoleHost::runLine("provision base64:" + base64);
      checkContains(output,
                    "provision: decoded " + std::to_string(encoded.size()) + " bytes as base64",
                    "the transport line reaches the decoder");
      checkContains(output, "provision: wifi_ssid applied", "the SSID is applied");
      checkContains(output, "provision: wifi_psk applied", "the PSK is applied");
      checkContains(output, "provision: setting 1 (brightness) applied", "the setting is applied");
      checkContains(output, "provision: 3 field(s) applied, 0 field(s) deferred",
                    "the summary counts every applied field");
      check(!contains(output, base64), "the echoed command does not reach the result");
      check(Furble::Settings::load<uint8_t>(Furble::Settings::BRIGHTNESS) == 42,
            "the typed line wrote the real settings store");
      check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "typed-net",
            "the typed line wrote the SSID");
    }
  }

  Furble::Settings::save<std::string>(Furble::Settings::WIFI_SSID, "seed-network");
  Furble::Settings::save<std::string>(Furble::Settings::WIFI_PSK, "seed-passphrase");
  Furble::Settings::save<uint8_t>(Furble::Settings::BRIGHTNESS, 111);

  // An oversized line. The console must refuse it rather than clip it, because
  // a clipped base64 blob can still decode into a shorter valid bundle.
  {
    Furble::ProvisionTLV::ProvisionBundle bundle;
    bundle.wifiSsid = textBytes("seed-network");
    bundle.wifiPsk = std::vector<uint8_t>(63, 'p');
    bundle.companionPassword = std::vector<uint8_t>(63, 'c');
    bundle.mqttUri = std::vector<uint8_t>(60, 'm');
    bundle.mqttBaseTopic = textBytes("furble");
    Furble::ProvisionTLV::SettingValue theme;
    theme.wireId = 3;
    theme.type = Furble::ProvisionTLV::ValueType::STRING;
    theme.value = textBytes("Dark");
    bundle.settings.push_back(theme);
    Furble::ProvisionTLV::SettingValue brightness;
    brightness.wireId = 1;
    brightness.type = Furble::ProvisionTLV::ValueType::U8;
    brightness.value = {200};
    bundle.settings.push_back(brightness);
    std::vector<uint8_t> encoded;
    if (check(Furble::ProvisionTLV::encode(bundle, encoded), "the oversized bundle encodes")) {
      const std::string line = "provision base64:" + toBase64(encoded);
      check(line.size() > 255, "the test line really is over the console limit");
      const std::string output = ConsoleHost::runLine(line);
      checkContains(output, "error: line longer than 255 bytes, command not run",
                    "the console refuses the whole line");
      check(!contains(output, "provision: decoded"),
            "a refused line is never handed to the command");
      check(Furble::Settings::load<uint8_t>(Furble::Settings::BRIGHTNESS) == 111,
            "a refused line changes no setting");
      check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "seed-network",
            "a refused line leaves the SSID alone");
    }
  }

  // An SSID over the 32-byte field limit.
  {
    const auto bytes = provisionRecord(SSID_TAG, Furble::ProvisionTLV::ValueType::STRING,
                                       std::vector<uint8_t>(33, 's'));
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "error: provision: value too long at byte 0",
                  "an over-long SSID is rejected by the field limit");
    check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "seed-network",
          "a rejected SSID changes nothing");
  }

  // A passphrase over the 63-byte field limit.
  {
    const auto bytes = provisionRecord(PSK_TAG, Furble::ProvisionTLV::ValueType::STRING,
                                       std::vector<uint8_t>(64, 'p'));
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "error: provision: value too long at byte 0",
                  "an over-long passphrase is rejected by the field limit");
    check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_PSK) == "seed-passphrase",
          "a rejected passphrase changes nothing");
  }

  // A passphrase under the WPA2 and WPA3-SAE minimum of 8 characters is refused
  // on the wire path, not stored and reported as applied.
  {
    const auto bytes =
        provisionRecord(PSK_TAG, Furble::ProvisionTLV::ValueType::STRING, textBytes("short"));
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "error: provision: bad setting",
                  "a 5-byte passphrase is rejected by the domain rule");
    check(!contains(output, "field(s) applied"), "a short passphrase reports no summary");
    check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_PSK) == "seed-passphrase",
          "a short passphrase changes nothing");
  }

  // An out-of-range TX power is refused rather than clamped to P3.
  {
    const auto bytes = provisionRecord(SETTING_TAG, Furble::ProvisionTLV::ValueType::U8, {4, 3});
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "TX power must be 0 (P3), 1 (P6) or 2 (P9)",
                  "an out-of-range TX power is rejected");
  }

  // A theme outside the closed set is refused.
  {
    const auto bytes = provisionRecord(SETTING_TAG, Furble::ProvisionTLV::ValueType::STRING,
                                       std::vector<uint8_t> {3, 'd', 'a', 'r', 'k'});
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "theme must be Dark, Default or Mono Furble",
                  "a theme outside the set is rejected");
  }

  // A frame that stops in the middle of its value.
  {
    std::vector<uint8_t> bytes =
        provisionRecord(SSID_TAG, Furble::ProvisionTLV::ValueType::STRING, textBytes("typed-net"));
    appendBytes(bytes, provisionRecord(SETTING_TAG, Furble::ProvisionTLV::ValueType::U8, {1, 200}));
    bytes.pop_back();
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "error: provision: truncated record", "a truncated frame is rejected");
    check(Furble::Settings::load<uint8_t>(Furble::Settings::BRIGHTNESS) == 111,
          "a truncated frame changes nothing");
  }

  // The same field twice, which is what a retried or duplicated frame looks
  // like after a line has been reassembled.
  {
    std::vector<uint8_t> bytes =
        provisionRecord(SSID_TAG, Furble::ProvisionTLV::ValueType::STRING, textBytes("typed-net"));
    appendBytes(bytes, provisionRecord(SSID_TAG, Furble::ProvisionTLV::ValueType::STRING,
                                       textBytes("other-net")));
    const std::string output = ConsoleHost::runLine("provision " + toHex(bytes));
    checkContains(output, "error: provision: duplicate field at byte 12",
                  "a repeated frame is rejected");
    check(!contains(output, "field(s) applied"), "a repeated frame reports no summary");
    check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "seed-network",
          "a repeated frame changes nothing");
  }

  // A refused NVS write on the SSID is reported, not counted as applied. The
  // summary line keeps the real counts and adds the failure.
  {
    Furble::ProvisionTLV::ProvisionBundle bundle;
    bundle.wifiSsid = textBytes("refused-network");
    std::vector<uint8_t> encoded;
    if (check(Furble::ProvisionTLV::encode(bundle, encoded), "the refused bundle encodes")) {
      nvs_test_fail_set_on(1);
      const std::string output = ConsoleHost::runLine("provision " + toHex(encoded));
      checkContains(output, "error: provision: storage failure",
                    "a refused SSID write is reported as a storage failure");
      checkContains(output, "wifi_ssid persistence failed", "the refused write names the key");
      checkContains(output, "0 field(s) applied, 0 field(s) deferred, 1 field(s) failed",
                    "the summary line reports the failed field");
      check(!contains(output, "provision: wifi_ssid applied"),
            "the refused write is never announced as applied");
      check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_SSID) == "seed-network",
            "the previous SSID survives the refused write");
    }
  }

  // The device answers the next command, so a failure above never wedges the
  // console the browser is holding open.
  checkContains(ConsoleHost::runLine("version"), "version: host",
                "the console still answers after a rejected frame");
}

// Test 12. WiFi and NTP commands route to the real handlers and their
// hardware-facing boundary, represented by the host double.
void testWiFiAndNtpCommands(void) {
  std::cerr << "test: WiFi and NTP commands reach their subsystem boundary\n";
  ConsoleHost::resetDoubles();
  auto &wifi = ConsoleHost::wifi();
  wifi.status.ssid = "furble-net";
  wifi.status.connected = true;
  wifi.status.state = Furble::WiFi::STATE_CONNECTED;
  wifi.status.ip = "192.0.2.10";
  wifi.status.rssi = -42;
  wifi.status.ntp_enabled = true;
  wifi.status.ntp_running = true;
  wifi.status.ntp_synced = true;

  check(runDirect("wifi set ssid furble-net").rc == 0, "wifi SSID setting succeeds");
  check(wifi.clearRememberedAccessPointCalls == 1,
        "wifi SSID setting clears the remembered access point");
  check(runDirect("wifi set psk furble-secret").rc == 0, "wifi PSK setting succeeds");
  const Result shortPsk = runDirect("wifi set psk short");
  check(shortPsk.rc != 0, "a WPA2 passphrase under 8 characters is refused");
  checkContains(shortPsk.out, "passphrase must be empty or 8 to 63 characters",
                "the refused passphrase names the accepted range");
  check(Furble::Settings::load<std::string>(Furble::Settings::WIFI_PSK) == "furble-secret",
        "a refused passphrase leaves the stored one alone");
  check(runDirect("wifi enable").rc == 0 && wifi.setEnabledCalls == 1,
        "wifi enable reaches setEnabled");
  check(runDirect("wifi connect").rc == 0 && wifi.connectCalls == 1,
        "wifi connect reaches the subsystem");
  wifi.connectResult = false;
  const Result failedConnect = runDirect("wifi connect");
  check(failedConnect.rc != 0, "wifi connect reports a subsystem failure");
  check(!contains(failedConnect.out, "queued: wifi connect"),
        "failed wifi connect is not reported as queued");
  wifi.connectResult = true;
  check(runDirect("wifi disconnect").rc == 0 && wifi.disconnectCalls == 1,
        "wifi disconnect reaches the subsystem");
  check(runDirect("wifi forget").rc == 0 && wifi.forgetCalls == 1,
        "wifi forget reaches the subsystem");

  check(runDirect("ntp set server pool.example").rc == 0 && wifi.reloadNtpCalls == 1,
        "ntp server setting reloads NTP");
  check(runDirect("ntp enable").rc == 0 && wifi.setNtpEnabledCalls == 1,
        "ntp enable reaches setNtpEnabled");
  check(runDirect("ntp sync").rc == 0 && wifi.syncNtpCalls == 1, "ntp sync reaches the subsystem");
  wifi.syncNtpResult = false;
  const Result failedSync = runDirect("ntp sync");
  check(failedSync.rc != 0, "ntp sync reports a subsystem failure");
  check(!contains(failedSync.out, "queued: ntp sync"), "failed ntp sync is not reported as queued");
  wifi.syncNtpResult = true;
  const Result status = runDirect("wifi status");
  checkContains(status.out, "ssid: furble-net", "wifi status reports the SSID");
  checkContains(status.out, "state: connected", "wifi status reports the state");
  checkContains(runDirect("ntp status").out, "server: pool.example",
                "ntp status reports the configured server");
}

// Test 13. Error handling at the dispatcher: an unknown command, an empty line,
// and a handler that reports failure.
void testErrorPaths(void) {
  std::cerr << "test: unknown commands and bad arguments fail loudly\n";
  ConsoleHost::resetDoubles();

  int rc = 0;
  check(esp_console_run("definitely_not_a_command", &rc) == ESP_ERR_NOT_FOUND,
        "an unknown command is not found");
  check(esp_console_run("   ", &rc) == ESP_ERR_INVALID_ARG, "an empty line is rejected");

  // The console task turns the not-found error into a message for the operator.
  checkContains(ConsoleHost::runLine("definitely_not_a_command"),
                "error: unknown command, try 'help'", "the task reports an unknown command");

  // Every usage error returns non-zero, which is what a host script branches on.
  const std::vector<std::string> failures = {
      "settings", "shutter", "focus",     "scan",  "gps raw bogus", "power",    "perf",
      "bt",       "log",     "provision", "debug", "imu",           "feedback", "ui",
  };
  for (const auto &line : failures) {
    const Result result = runDirect(line);
    check(result.err == ESP_OK, "'" + line + "' dispatches to its handler");
    check(result.rc != 0, "'" + line + "' returns a non-zero result");
    check(contains(result.out, "error: "), "'" + line + "' prints an error line");
  }
}

// Test 13. The transport and the line editor, driven by typing at the real
// console task rather than calling the dispatcher.
void testConsoleTaskTransport(void) {
  std::cerr << "test: the console task echoes, edits and dispatches typed lines\n";
  ConsoleHost::resetDoubles();

  check(ConsoleHost::misc().usbDriverInstalls == 1,
        "the console installed the USB-Serial/JTAG driver once");
  check(ConsoleHost::misc().vfsUseDriverCalls == 1,
        "the console moved its output onto that driver");

  checkContains(ConsoleHost::runLine("version"), "version: host",
                "a typed line reaches the command handler");

  // The line editor: a backspace removes the last character, so the mistyped
  // 'versionx' still dispatches as 'version'.
  const long start = ConsoleHost::captureOffset();
  ConsoleHost::feedBytes("versionx\bing\b\b\b\n");
  const bool dispatched = waitFor(
      [start] { return contains(ConsoleHost::capturedSince(start), "version: host"); }, 5000);
  check(dispatched, "a backspace edited line dispatches the corrected command");

  // A blank line just reprints the prompt, it does not dispatch.
  const std::string blank = ConsoleHost::runLine("");
  check(blank.empty(), "an empty line prints nothing but the prompt");

  // A long unknown line is a plain unknown command, not an overflow.
  const long overStart = ConsoleHost::captureOffset();
  ConsoleHost::feedBytes(std::string(200, 'z') + "\n");
  const bool rejected = waitFor(
      [overStart] {
        return contains(ConsoleHost::capturedSince(overStart), "error: unknown command");
      },
      5000);
  check(rejected, "a long unknown line is reported as an unknown command");
}

// Test 14. The debug dump family against a live camera through the real
// Control state machine and the mock BLE stack.
void testDebugWithLiveCamera(void) {
  std::cerr << "test: the debug dumps report a live camera through real Control\n";
  ConsoleHost::resetDoubles();

  NimBLEDevice::resetMock();
  Furble::Device::init(Furble::TxPower::P3);
  static bool controlStarted = false;
  if (!controlStarted) {
    controlStarted = true;
    // Through the shim, exactly as main() starts it on device: the shim owns
    // the thread and furbleHostStopTasks() joins it before this process exits.
    xTaskCreate(control_task, "control", 8192, &Furble::Control::getInstance(), 4, nullptr);
  }

  Furble::Host::FujifilmVirtualCamera peer;
  NimBLEDevice::setMockPeer(&peer);
  const NimBLEAdvertisedDevice advertisement = peer.advertisement();
  auto camera = std::make_shared<Furble::FujifilmBasic>(&advertisement);

  auto &control = Furble::Control::getInstance();
  control.addActive(camera);
  control.connectAll(false);
  const bool active =
      waitFor([&control] { return control.getState() == Furble::Control::STATE_ACTIVE; }, 8000);
  if (!check(active, "the virtual camera reaches the active state")) {
    control.disconnect();
    NimBLEDevice::resetMock();
    return;
  }

  const Result status = runDirect("status");
  checkContains(status.out, "state: active", "status reports the active state");
  checkContains(status.out, "targets: 1", "status counts the connected target");

  const Result cameras = runDirect("cameras status");
  check(cameras.rc == 0, "cameras status returns success");
  checkContains(cameras.out, "targets: 1", "cameras status counts the targets");
  checkContains(cameras.out, "target0.name: ", "cameras status names the target");
  checkContains(cameras.out, "target0.connected: true", "cameras status reports the link");

  const Result debugControl = runDirect("debug control");
  check(debugControl.rc == 0, "debug control returns success");
  checkContains(debugControl.out, "control.state: active", "the control dump reports the state");
  checkContains(debugControl.out, "control.targets: 1", "the control dump counts targets");
  checkContains(debugControl.out, "control.connected: 1", "the control dump counts live links");
  checkContains(debugControl.out, "control.zombies: 0", "the control dump counts drained targets");
  checkContains(debugControl.out,
                "control.sleep_lock_held: ", "the control dump reports the sleep lock");
  checkContains(debugControl.out,
                "control.power_level: ", "the control dump reports the transmit power");

  const Result debugCamera = runDirect("debug camera");
  check(debugCamera.rc == 0, "debug camera returns success");
  checkContains(debugCamera.out, "cameras.targets: 1", "the camera dump counts targets");
  checkContains(debugCamera.out, "camera0.type: fujifilm-basic", "the camera dump names the type");
  checkContains(debugCamera.out, "camera0.connected: true", "the camera dump reports the link");
  checkContains(debugCamera.out, "camera0.address: ", "the camera dump prints the address");
  checkContains(debugCamera.out,
                "camera0.profile: ", "the camera dump names the connection profile");

  checkContains(runDirect("debug camera 0").out,
                "camera0.name: ", "the camera dump takes a target index");
  const Result badIndex = runDirect("debug camera 9");
  check(badIndex.rc != 0, "an out of range target index fails");
  checkContains(badIndex.out, "expected a target index", "the index error is named");

  const Result debugBle = runDirect("debug ble");
  check(debugBle.rc == 0, "debug ble returns success");
  checkContains(debugBle.out, "ble.initialized: true", "the BLE dump reports the stack state");
  checkContains(debugBle.out, "ble.address: ", "the BLE dump prints the controller address");
  checkContains(debugBle.out, "ble.clients_created: ", "the BLE dump reports the client pool");
  checkContains(debugBle.out, "ble.clients_max: 3", "the BLE dump reports the pool ceiling");
  checkContains(debugBle.out, "ble.target0: ", "the BLE dump cross-references each target");
  checkContains(debugBle.out, "client=true", "the live target resolves to a NimBLE client");

  // The camera control commands only work in the active state, which is why
  // they report the state when they refuse.
  checkContains(runDirect("shutter press").out, "sent: ok", "shutter press reaches the target");
  checkContains(runDirect("shutter release").out, "sent: ok", "shutter release reaches the target");
  checkContains(runDirect("focus press").out, "sent: ok", "focus press reaches the target");
  checkContains(runDirect("focus release").out, "sent: ok", "focus release reaches the target");
  const Result hold = runDirect("shutter hold 20");
  check(hold.rc == 0, "shutter hold returns success");
  checkContains(hold.out, "sent: ok", "shutter hold pairs a press with a release");
  checkContains(runDirect("shutter hold 90000").out, "expected 0-60000 ms",
                "an out of range hold is rejected");

  // 'debug all' is the single paste a bug report carries.
  const Result all = runDirect("debug all");
  check(all.rc == 0, "debug all returns success");
  for (const char *section : {"== status ==", "== control ==", "== cameras ==", "== ble ==",
                              "== power ==", "== heap ==", "== gps ==", "== settings =="}) {
    checkContains(all.out, section, std::string("debug all includes ") + section);
  }

  // The aliases share their implementations with the perf and gps commands.
  checkContains(runDirect("debug heap").out, "heap.internal.free:", "debug heap aliases perf heap");
  checkContains(runDirect("debug gps").out, "enabled: ", "debug gps aliases the gps status");
  checkContains(runDirect("debug settings").out,
                "brightness: ", "debug settings aliases the settings list");
  checkContains(runDirect("debug power").out,
                "lock.no_light_sleep.held:", "debug power aliases power stats");

  control.disconnect();
  waitFor([&control] { return control.getState() == Furble::Control::STATE_IDLE; }, 5000);

  // With no camera the control commands report the state and refuse.
  const Result idle = runDirect("shutter press");
  check(idle.rc != 0, "shutter press fails with no camera connected");
  checkContains(idle.out, "state: idle", "the refusal reports the control state");
  checkContains(idle.out, "no camera connected", "the refusal names the reason");

  NimBLEDevice::resetMock();
}

// Set by the task the shim must refuse to start once shutdown has begun.
std::atomic<bool> g_LateTaskRan {false};

// Test 15. The host-harness task lifetime contract itself. furbleHostStopTasks()
// copies the task list before it joins, so a task created after that copy is
// never joined and outlives main() exactly as a detached task did. The shim has
// to refuse it. This test runs last because it stops every shim task: the
// console task is joined here, so nothing after it can drive a command.
void testTaskCreationAfterShutdownIsRejected(void) {
  std::cerr << "test: the shim refuses a task created after shutdown has begun\n";

  furbleHostStopTasks();

  g_LateTaskRan = false;
  const BaseType_t created =
      xTaskCreate([](void *) { g_LateTaskRan = true; }, "late", 2048, nullptr, 1, nullptr);
  check(created == pdFAIL, "xTaskCreate is refused once shutdown has begun");

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  check(!g_LateTaskRan.load(), "the refused task never ran");
}
}  // namespace

/**
 * The camera onboarding and shooting workflows a bench script drives.
 *
 * Every verb here stands in for a page the UI offers and nothing else: the
 * console side parses, gates, and hands one UI request to the task which owns
 * the list or the widget. So the assertions are on the request and its
 * argument reaching the UI queue double, which is the seam, plus the usage and
 * refusal text a script has to read.
 */
void testWorkflowCommands(void) {
  std::cerr << "test: the pairing, delete, multi-connect and shooting workflows dispatch\n";

  // Pairing. The index names a row of 'scan list'. Whether the connectable
  // list currently holds scan results is only knowable on the UI task, which
  // owns it, so the refusal for an index that names nothing is asserted by the
  // simulator scenario. What belongs here is the argument shape and the
  // dispatch.
  ConsoleHost::ui().requests.clear();

  const Result pairUsage = runDirect("pair");
  checkContains(pairUsage.out, "usage: pair <scan index>", "pair with no index prints its usage");
  check(pairUsage.rc != 0, "pair with no index returns non-zero");
  check(ConsoleHost::ui().requests.empty(), "a pair with no index queues nothing");

  const Result pairBad = runDirect("pair abc");
  checkContains(pairBad.out, "expected a scan result index", "pair rejects a non-numeric index");
  check(pairBad.rc != 0, "a non-numeric pair index returns non-zero");
  checkContains(runDirect("pair -1").out, "expected a scan result index",
                "pair rejects a negative index");
  check(ConsoleHost::ui().requests.empty(), "a refused pair queues nothing for the UI task");

  const Result paired = runDirect("pair 1");
  checkContains(paired.out, "completed: pair", "pair reports the double's completion");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::PAIR
            && ConsoleHost::ui().requests.back().arg == 1,
        "pair queues the scan result index for the UI task");

  // Delete, the Delete page. 'all' is the sweep the page has no button for.
  ConsoleHost::ui().requests.clear();
  const Result deleteUsage = runDirect("delete");
  checkContains(deleteUsage.out, "usage: delete <saved index> | delete all",
                "delete with no argument prints its usage");
  check(deleteUsage.rc != 0, "delete with no argument returns non-zero");
  checkContains(runDirect("delete nope").out, "expected a camera index",
                "delete rejects a non-numeric index");
  check(ConsoleHost::ui().requests.empty(), "a refused delete queues nothing");

  checkContains(runDirect("delete 3").out, "completed: delete", "delete reports completion");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::DELETE
            && ConsoleHost::ui().requests.back().arg == 3,
        "delete queues the saved camera index");
  checkContains(runDirect("delete all").out, "completed: delete all",
                "delete all reports completion");

  ConsoleHost::ui().workflowToken = "invalid_target";
  const Result failedDelete = runDirect("delete all");
  check(failedDelete.rc != 0, "a failed workflow returns a non-zero command code");
  checkContains(failedDelete.out, "failed: delete all: invalid_target",
                "a failed workflow names the failure token");
  check(!contains(failedDelete.out, "completed:"),
        "a failed workflow does not also claim completion");
  ConsoleHost::ui().workflowToken = "ok";
  check(ConsoleHost::ui().requests.back().arg == -1,
        "delete all queues the negative index the handler reads as a sweep");

  // The multi-connect selection. Listing and clearing are pure Settings, so
  // they run here; resolving an index onto a camera name is the UI task's.
  ConsoleHost::ui().requests.clear();
  check(runDirect("multiconnect clear").rc == 0, "multiconnect clear returns success");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::MULTI_CLEAR,
        "multiconnect clear runs on the UI task, which owns the active flags");

  const Result multiEmpty = runDirect("multiconnect list");
  checkContains(multiEmpty.out, "count: ", "multiconnect list reports the selection size");
  checkContains(multiEmpty.out, "enabled: ", "multiconnect list reports the feature setting");

  ConsoleHost::ui().requests.clear();
  checkContains(runDirect("multiconnect select").out, "usage: multiconnect select | deselect",
                "multiconnect select with no index prints its usage");
  checkContains(runDirect("multiconnect select abc").out, "expected a camera index",
                "multiconnect select rejects a non-numeric index");
  check(ConsoleHost::ui().requests.empty(), "a refused multiconnect select queues nothing");

  checkContains(runDirect("multiconnect select 2").out, "completed: multiconnect select",
                "multiconnect select reports completion");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::MULTI_SELECT
            && ConsoleHost::ui().requests.back().arg == 2,
        "multiconnect select queues the saved camera index");
  checkContains(runDirect("multiconnect deselect 2").out, "completed: multiconnect deselect",
                "multiconnect deselect reports completion");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::MULTI_DESELECT,
        "multiconnect deselect queues the matching request");

  // The intervalometer and bulb pages. Both fire the shutter, so both refuse
  // to start without a live link, exactly as the shutter command does.
  ConsoleHost::ui().requests.clear();
  const Result intervalUsage = runDirect("interval");
  checkContains(intervalUsage.out, "usage: interval start | stop | status",
                "interval with no subcommand prints its usage");
  check(intervalUsage.rc != 0, "interval with no subcommand returns non-zero");

  const Result intervalStart = runDirect("interval start");
  checkContains(intervalStart.out, "no active connection",
                "interval start refuses without a connection");
  check(ConsoleHost::ui().requests.empty(), "a refused interval start queues nothing");

  checkContains(runDirect("interval stop").out, "completed: interval stop",
                "interval stop completes through the UI task");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::INTERVAL
            && ConsoleHost::ui().requests.back().arg == 0,
        "interval stop queues the stop argument");

  ConsoleHost::ui().requests.clear();
  check(runDirect("interval status").rc == 0, "interval status returns success");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::INTERVAL
            && ConsoleHost::ui().requests.back().arg == -1,
        "interval status asks the UI task to print, like perf lvgl does");

  ConsoleHost::ui().requests.clear();
  checkContains(runDirect("bulb start").out, "no active connection",
                "bulb start refuses without a connection");
  check(ConsoleHost::ui().requests.empty(), "a refused bulb start queues nothing");
  checkContains(runDirect("bulb stop").out, "completed: bulb stop",
                "bulb stop completes through the UI task");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::BULB
            && ConsoleHost::ui().requests.back().arg == 0,
        "bulb stop queues the stop argument");

  ConsoleHost::ui().requests.clear();
  check(runDirect("bulb status").rc == 0, "bulb status returns success");
  check(!ConsoleHost::ui().requests.empty() && ConsoleHost::ui().requests.back().arg == -1,
        "bulb status asks the UI task to print");

  // The Display page. Brightness is the one control the slider applies live,
  // so it is a request rather than a plain settings write.
  ConsoleHost::ui().requests.clear();
  const Result brightnessBad = runDirect("display brightness 999");
  checkContains(brightnessBad.out, "expected 0-255", "display brightness range checks its value");
  check(ConsoleHost::ui().requests.empty(), "a refused brightness queues nothing");

  runDirect("settings set brightness 32");
  checkContains(runDirect("display brightness 96").out, "completed: display brightness",
                "display brightness completes through the UI task");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::DISPLAY_BRIGHTNESS
            && ConsoleHost::ui().requests.back().arg == 96,
        "display brightness carries the value to the UI task");
  check(Furble::Settings::load<Furble::Settings::BRIGHTNESS>() == 32,
        "display brightness applies and persists on the UI task, not the console task");

  // The usable brightness range is a board fact the UI task holds, so status
  // prints from there. The simulator scenario asserts the printed range and
  // the refusal below the board minimum.
  ConsoleHost::ui().requests.clear();
  const Result displayStatus = runDirect("display status");
  check(displayStatus.rc == 0, "display status returns success");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::DISPLAY_BRIGHTNESS
            && ConsoleHost::ui().requests.back().arg == -1,
        "display status asks the UI task to print, so it can report the board range");

  ConsoleHost::ui().requests.clear();
  runDirect("display mode console");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::DISPLAY_MODE,
        "display mode takes the same path as 'settings set display_mode'");
  runDirect("display mode gui");

  // Page identity and the header back button.
  ConsoleHost::ui().requests.clear();
  check(runDirect("ui page").rc == 0, "ui page returns success");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::PAGE,
        "ui page asks the UI task for the current page name");
  checkContains(runDirect("ui back").out, "completed: ui back", "ui back reports completion");
  check(ConsoleHost::ui().requests.back().request == Furble::UI::Request::BACK,
        "ui back queues the header back button");

  // Power off. The console says so before the request lands, because the rail
  // goes with it.
  ConsoleHost::ui().requests.clear();
  const Result powerOff = runDirect("power off");
  checkContains(powerOff.out, "queued: power off", "power off acknowledges before it is queued");
  check(!ConsoleHost::ui().requests.empty()
            && ConsoleHost::ui().requests.back().request == Furble::UI::Request::POWER_OFF,
        "power off queues the UI task shutdown sequence");
}

int main(void) {
  check(Furble::Console::READ_TIMEOUT_MS == 500, "the console idle read timeout is 500 ms");
  // Stop and join every shim task before this scope ends, so no firmware task
  // is still running when static destruction frees what it reads. The control
  // task reaps the zombie drain on every 50 ms tick, and the drain still holds
  // the target the last disconnect handed it, so a thread left running past
  // ~Control walks a freed vector.
  FurbleHostTaskScope taskScope;

  // Every command prints to stdout, so the suite reads its assertions back out
  // of a captured stdout. The file lives in the build tree, and carries the
  // process id so two concurrent runs never share one.
  char capturePath[256];
  snprintf(capturePath, sizeof(capturePath), "%s/furble-console-%d.out", FURBLE_CONSOLE_CAPTURE_DIR,
           static_cast<int>(getpid()));
  ConsoleHost::startCapture(capturePath);
  Furble::Settings::init();
  Furble::Console::init();

  // The console task prints its banner as soon as it starts. Wait for it so the
  // first captured offset is past the banner.
  waitFor([] { return ConsoleHost::misc().usbDriverInstalls > 0; }, 2000);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  testWorkflowCompletionState();
  testCommandTable();
  testSubcommandSets();
  testBootTiming();
  testStatusAndVersion();
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  testOTAStatus();
  testMQTTCommands();
#endif
  testSettings();
  testRailStatus();
  testGPS();
  testGPSDiagnostics();
  testTimePowerPerf();
  testBt();
  testBoundaryCommands();
  testFlashStateMachine();
  testLogLevels();
  testProvision();
  testProvisionReceivePath();
  testWiFiAndNtpCommands();
  testErrorPaths();
  testConsoleTaskTransport();
  testWorkflowCommands();
  testDebugWithLiveCamera();

  // Last: it stops and joins every shim task.
  testTaskCreationAfterShutdownIsRejected();

  std::cerr << (g_Failures == 0 ? "PASS" : "FAIL") << ": " << (g_Checks - g_Failures) << "/"
            << g_Checks << " checks\n";
  fflush(stdout);
  std::remove(capturePath);
  return (g_Failures == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
