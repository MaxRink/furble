#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <SDL2/SDL.h>
#include <lvgl.h>
#include <lgfx/v1/platforms/sdl/common.hpp>

#include <driver/uart.h>

#include <FauxNY.h>
#include <Preferences.h>
#include "CameraList.h"
#include "FurbleBoard.h"
// The capability header defines FURBLE_LILYGO_BOARD either way, so the test
// below is `#if` and not `#if defined`: the latter would be true on an M5 build
// too and hand it the LilyGO button names.
#include "FurbleBoardCaps.h"
#include "FurbleBootTimeline.h"
#include "FurbleControl.h"
#include "FurbleCrashLog.h"
#include "FurbleMemoryPressure.h"
#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
#include "FurbleMQTT.h"
#endif
#include "FurbleGPS.h"
#include "FurbleIR.h"
#include "FurblePlatform.h"
#include "FurbleRtcCountdown.h"
#include "FurbleSD.h"
#include "FurbleSettings.h"
#include "FurbleTimeKeeper.h"

#include "FurbleTypes.h"
#include "FurbleUI.h"
#include "Scan.h"
#include "ble_sim.h"
#include "capture.h"
#include "clock.h"
#include "crash_log_sim.h"
#include "driver.h"
#include "fuzz.h"
#include "hardware_model.h"
#include "heap_count.h"
#include "heap_model.h"
#include "memory_profile.h"
#include "platform_state.h"
#include "power_profiler.h"
#include "preferences_sweep.h"
#include "ui_buttons.h"
#include "watchdog.h"
#include "webui_memory_model.h"

namespace Furble::Sim {
namespace {

enum class StepType {
  WAIT,
  STALL,
  KEY,
  BTN,
  BTN_HOLD,
  CAPTURE,
  UART_DUMP,
  UART_MODE,
  UART_EVENT,
  GPS_RESTART,
  GPS_EPH_CORRUPT,
  GPS_RECEIVER,
  GPS_SATS,
  GPS_MONHW,
  GPS_FIX_DATE,
  HOME,
  BACK,
  REPORT,
  RESTART,
  ACTION,
  ASSERT,
  ASSERT_EVENTUALLY,
  ASSERT_EVENTUALLY_VIRTUAL,
  XASSERT,
  ASSERT_MAX,
  ASSERT_MIN,
  PRINT,
  EXIT,
};

struct Step {
  StepType type;
  // The scenario line this step was parsed from. The crash handler prints it,
  // which is the whole diagnosis for a fault inside a scripted run.
  std::string source;
  uint32_t milliseconds = 0;
  SDL_Keycode key = SDLK_UNKNOWN;
  bool hold = false;
  std::string name;
  std::string expected;
  uint32_t timeoutMilliseconds = 0;
  // xassert only: the documented gap is board dependent, so a match is
  // informational rather than a promotion signal. See the xassert parser.
  bool boardVaries = false;
  scenario_action_t action;
};

constexpr uint32_t MAX_EVENTUAL_TIMEOUT_MS = 60000;

std::vector<Step> steps;
std::map<std::string, std::string> scenarioSettings;
std::string captureDirectory = ".pio/furble-sim-captures";
std::string reportDirectory = ".pio/furble-sim-reports";
std::string scenarioName = "interactive";
// True only when --script supplied a scenario file. A script may legitimately
// be named interactive.txt, so the filename stem is not an interactive-run
// sentinel.
bool scriptProvided = false;
size_t stepIndex = 0;
uint32_t waitUntil = 0;
uint32_t releaseAt = 0;
SDL_Keycode pressedKey = SDLK_UNKNOWN;
Furble::UI *scenarioUi = nullptr;
bool configured = false;
Furble::UI *backTarget = nullptr;
bool waiting = false;
std::atomic<int> requestedExit {-1};
battery_reading_t simulatedBattery = {80, 4000, 0, false};
bool simulatedPowerOff = false;

// Restart seam (plan 156). The `restart` verb models a device reboot by
// re-executing the simulator binary with the same arguments: every thread,
// singleton, and RAM state is wiped exactly as an esp_restart() wipes them,
// while the NVS-backed preferences file persists exactly as flash does. The
// resumed process skips the steps already executed via FURBLE_SIM_RESTART_STEP
// and skips the fresh-scenario preferences wipe, so scripted state written
// before the restart is what the rebooted app boots from. A production UI
// restart records the active script continuation in the same way as the DSL
// step; interactive runs have no script continuation and simply re-exec.
// The request only asks for the orderly shutdown that plan 158 built for
// `exit`; main() runs the re-exec after every task has joined and the panel has
// closed.
//
// restartPending is its own shutdown request rather than a requestExit(0) call:
// requestExit() is first-wins, so pinning zero here would swallow every failure
// raised between this step and the re-exec (a liveness violation, an action
// error) and reboot anyway. Leaving requestedExit unset lets any of them win,
// and main() only re-execs when exitResult() is still zero.
std::vector<std::string> savedArguments;
bool resumedBoot = false;
std::atomic<bool> restartPending {false};
// Written by driverTick and read only after main() joins the simulator thread.
size_t restartStepIndex = 0;
const char *RESTART_STEP_ENV = "FURBLE_SIM_RESTART_STEP";
const char *RESTART_BOOT_ENV = "FURBLE_SIM_RESTARTED";
const char *GENERATED_PREFS_ENV = "FURBLE_SIM_PREFS_GENERATED";
std::string generatedPreferencesPath;
bool generatedPreferencesOwned = false;

// Continuous UI liveness invariant (plan 155). Every driver tick, if the UI
// presents the Connected screen (the same three-way check the ui.connected
// query makes) while fewer camera links are actually up than the session has
// targets, a grace timer starts. Divergence outliving the grace period is a
// liveness violation: the 2026-08-28 hardware incident kept a Connected screen
// up while neither camera had a live link. Scenarios that deliberately
// construct the divergence opt out of enforcement with "seed liveness_check
// false"; detection still counts violations so such a scenario can assert the
// invariant would have fired.
constexpr uint32_t LIVENESS_GRACE_DEFAULT_MS = 3000;
bool livenessArmed = false;
bool livenessLatched = false;
uint32_t livenessDeadline = 0;
uint32_t livenessViolations = 0;

struct SimResumeState {
  uint32_t magic;
  uint16_t version;
  uint16_t length;
  uint32_t count;
  uint32_t target;
  uint8_t camera_id;
  uint8_t reserved[3];
  int64_t wake_time;
  interval_t interval;
} __attribute__((packed));

constexpr uint32_t kResumeMagic = 0x49564c31;
constexpr uint16_t kResumeVersion = 2;

SDL_Keycode keyCode(const std::string &name) {
  if (name == "up") {
    return SDLK_UP;
  }
  if (name == "down") {
    return SDLK_DOWN;
  }
  if (name == "left") {
    return SDLK_LEFT;
  }
  if (name == "right") {
    return SDLK_RIGHT;
  }
  if (name == "return" || name == "enter") {
    return SDLK_RETURN;
  }
  return SDLK_UNKNOWN;
}

bool parseBool(const std::string &value) {
  return value == "1" || value == "true" || value == "yes" || value == "on";
}

uint32_t parseUnsigned(const std::string &value) {
  try {
    if (value.empty() || value[0] == '+' || value[0] == '-') {
      throw std::invalid_argument("signed or empty unsigned value");
    }
    size_t parsed = 0;
    const unsigned long number = std::stoul(value, &parsed, 10);
    if (parsed != value.size() || number > std::numeric_limits<uint32_t>::max()) {
      throw std::out_of_range("uint32 range");
    }
    return static_cast<uint32_t>(number);
  } catch (const std::exception &) {
    std::cerr << "Invalid scenario setting value: " << value << '\n';
    std::exit(2);
  }
}

std::string trim(std::string value) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
  return value;
}

void pushKey(SDL_Keycode key, bool pressed) {
  int gpio = -1;
  switch (key) {
    case SDLK_LEFT:
      gpio = 39;
      break;
    case SDLK_DOWN:
      gpio = 38;
      break;
    case SDLK_RIGHT:
      gpio = 37;
      break;
    case SDLK_UP:
      gpio = 36;
      break;
    default:
      break;
  }

  if (gpio >= 0) {
    if (pressed) {
      lgfx::gpio_lo(static_cast<uint32_t>(gpio));
    } else {
      lgfx::gpio_hi(static_cast<uint32_t>(gpio));
    }
  }
}

// Physical button set per simulated board, used to reject at parse time a
// scenario that presses a button the board does not carry. The Sticks expose
// front BtnA, top BtnB and the side BtnPWR; the Cores expose front BtnA/BtnB/
// BtnC. The press itself runs through UI::simPressButton, which maps each
// silk-screen button to the same per-board input device furble wires up in
// initInputDevices, so the UI reacts exactly as it does to a hardware press.
// This verb is the headless UI-task injection path. It does not toggle the
// emulated GPIOs; the interactive on-screen control window and the keyboard
// letters are the GPIO path.
#if FURBLE_LILYGO_BOARD
// A LilyGO board has no M5 silk-screen buttons. The names below are its own
// input devices: the T-Deck's trackball directions and center switch, and the
// two keyboard keys with a navigation role. `enter` and `back` go through
// LilyGo::Buttons::injectKey with the bytes the ESP32-C3 keyboard firmware
// sends (0x0D and 0x08), so a scenario exercises the same decode the hardware
// path uses.
constexpr const char *kSimButtons[] = {"left", "right", "select", "enter", "back"};
#elif defined(FURBLE_M5COREX)
// M5Stack Core / Core2: three front buttons A/B/C, no dedicated power button.
constexpr const char *kSimButtons[] = {"a", "b", "c"};
#else
// M5StickC / M5StickC-Plus / M5StickS3: front BtnA, top BtnB, side BtnPWR.
constexpr const char *kSimButtons[] = {"a", "b", "pwr"};
#endif

bool buttonKnown(const std::string &name) {
  for (const char *button : kSimButtons) {
    if (name == button) {
      return true;
    }
  }
  return false;
}

int32_t parseSigned(const std::string &value, const char *name);
uint16_t batteryVoltage(const std::string &value);

uint64_t parseUnsigned64(const std::string &value, const char *name) {
  try {
    if (value.empty() || value[0] == '+' || value[0] == '-') {
      throw std::invalid_argument("negative or empty");
    }
    size_t parsed = 0;
    const uint64_t number = std::stoull(value, &parsed, 10);
    if (parsed != value.size()) {
      throw std::invalid_argument("trailing characters");
    }
    return number;
  } catch (const std::exception &) {
    std::cerr << "Invalid " << name << ": " << value << '\n';
    std::exit(2);
  }
}

// An RTC calendar seed has to land inside the window every production clock
// check uses: 2020-01-01 to 2100-01-01, the same bounds TimeKeeperPolicy
// enforces. Parsed strictly so a trailing character is a load error, not a
// silently narrowed value.
bool epochSeedIsValid(const std::string &value) {
  const uint64_t seconds = parseUnsigned64(value, "rtc_epoch");
  return (seconds >= 1577836800ULL) && (seconds <= 4102444800ULL);
}

bool booleanSeedValue(const std::string &value) {
  return value == "0" || value == "1" || value == "true" || value == "false" || value == "yes"
         || value == "no" || value == "on" || value == "off";
}

std::vector<std::string> scriptWords(const std::string &line) {
  std::istringstream input(line);
  std::vector<std::string> result;
  std::string word;
  while (input >> word) {
    result.push_back(word);
  }
  return result;
}

// A failure-injection seed for either modelled allocator entry point:
//
//   alloc_fail <owner|any>:<bytes|any>[:<nth>]
//
// owner is the device task name or model tag the request must come from, bytes
// is the exact request size, and nth is the 1-based occurrence to fail, so the
// retry, reconnect or second handshake can be the attempt that fails while the
// first one is left alone. Both wildcards apply independently.
struct alloc_fail_seed_t {
  std::string owner;
  size_t bytes = 0;
  uint32_t nth = 1;
};

[[noreturn]] void rejectAllocFail(const std::string &value, const char *reason) {
  std::cerr << "Invalid alloc_fail: " << value << " (" << reason << ")\n";
  std::exit(2);
}

uint32_t allocFailNumber(const std::string &value, const std::string &whole, const char *field) {
  try {
    if (value.empty() || value[0] == '+' || value[0] == '-') {
      throw std::invalid_argument("signed or empty");
    }
    size_t parsed = 0;
    const unsigned long number = std::stoul(value, &parsed, 10);
    if (parsed != value.size()) {
      throw std::invalid_argument("trailing characters");
    }
    if (number > std::numeric_limits<uint32_t>::max()) {
      throw std::out_of_range("uint32 range");
    }
    return static_cast<uint32_t>(number);
  } catch (const std::exception &) {
    rejectAllocFail(whole, field);
  }
}

alloc_fail_seed_t parseAllocFailSeed(const std::string &value) {
  std::vector<std::string> parts;
  std::string current;
  for (const char character : value) {
    if (character == ':') {
      parts.push_back(current);
      current.clear();
    } else {
      current.push_back(character);
    }
  }
  parts.push_back(current);
  if ((parts.size() < 2) || (parts.size() > 3)) {
    rejectAllocFail(value, "expected owner:bytes[:nth]");
  }
  if (parts[0].empty()) {
    rejectAllocFail(value, "empty owner");
  }
  alloc_fail_seed_t seed;
  seed.owner = (parts[0] == "any") ? std::string() : parts[0];
  if (parts[1].empty()) {
    rejectAllocFail(value, "empty size");
  }
  seed.bytes = (parts[1] == "any") ? 0 : allocFailNumber(parts[1], value, "bytes");
  if (parts.size() == 3) {
    seed.nth = allocFailNumber(parts[2], value, "nth");
    if (seed.nth == 0) {
      rejectAllocFail(value, "nth is 1-based");
    }
  }
  return seed;
}

void validateSeed(const std::string &name, const std::string &value) {
  if (name == "clock_ms" || name == "liveness_grace_ms" || name == "heap_internal_free"
      || name == "heap_internal_largest" || name == "mqtt_owner_stack"
      || name == "mqtt_worker_stack" || name == "mqtt_buffer" || name == "mqtt_discovery_payload"
      || name == "main_stack" || name == "main_high_water" || name == "psram_free"
      || name == "psram_largest") {
    parseUnsigned(value);
    return;
  }

  constexpr const char *byteSeeds[] = {
      "brightness",  "inactivity", "display_off", "display_mode", "gps_rate",
      "gps_constel", "gps_power",  "gps_duty",    "cpu_freq",     "tx_power",
      "scan_mode",   "text_size",  "auto_off",    "low_batt",     "fb_output",
      "gps_hold",    "imu_wake",   "gps_assist",  "gps_platform", "hw_motion",
      "legend",      "timezone",   "gps_gnss",    "gps_psm",      "ip5306_sys_ctl2",
  };
  if (std::find(std::begin(byteSeeds), std::end(byteSeeds), name) != std::end(byteSeeds)) {
    if (parseUnsigned(value) > std::numeric_limits<uint8_t>::max()) {
      std::cerr << "Invalid " << name << ": " << value << '\n';
      std::exit(2);
    }
    return;
  }

  constexpr const char *booleanSeeds[] = {
      "gps",
      "gps_nmea",
      "gps_motion",
      "gps_motion_prearm",
      "fauxny",
      "autoconnect",
      "reconnect",
      "sleep_conn",
      "boot_splash",
      "connect_fail",
      "no_touch",
      "touch",
      "saved_camera",
      "scan_start_probe",
      "ble_saved",
      "recon_backoff",
      "auto_off_charging",
      "imu",
      "imu_sensor",
      "liveness_check",
      "ble_client_selfdelete",
      "gps_extrap",
      "gps_stationary",
      "gps_uart_noise",
      "gps_ana",
      "gps_rail_fixed",
      "gps_rail_refused",
      "pmic_pwr_cfg_stale",
      "gps_m10_unresolved",
      "gps_m10_backup",
      "gps_m10_flash",
      "gps_m10_hot",
      "gps_quectel_no_fix_rate",
      "gps_quectel_no_search_mode",
      "gps_quectel_lc76g",
      "gps_unicore_no_flash",
      "gps_unicore_silent",
      "gps_quectel_qzss_stuck",
      "gps_unicore_save_drops_sys",
      "sd_gpx",
      "imu_trigger",
      "ivl_sleep",
      "timed_wake",
      "timed_poweroff_fail",
      "timed_wake_write_fail",
      "web_ui",
      "webui_password",
      "webui_identity_absent",
      "wifi_connected",
      "mqtt_tls",
      "mqtt_expect_overflow",
      "mqtt_ha",
      "companion_enabled",
      "psram_memtest",
  };
  if (std::find(std::begin(booleanSeeds), std::end(booleanSeeds), name) != std::end(booleanSeeds)) {
    if (!booleanSeedValue(value)) {
      std::cerr << "Invalid " << name << ": " << value << '\n';
      std::exit(2);
    }
    return;
  }

  if (name == "ip5306_load_ma" || name == "ip5306_light_load_ms") {
    parseUnsigned(value);
    return;
  }

  if (name == "alloc_fail") {
    (void)parseAllocFailSeed(value);
    return;
  }

  if (name == "saved_cameras") {
    const uint32_t count = parseUnsigned(value);
    if ((count < 1) || (count > Settings::MULTISELECT_MAX)) {
      std::cerr << "Invalid saved_cameras: " << value << " (expected 1-"
                << Settings::MULTISELECT_MAX << ")\n";
      std::exit(2);
    }
    return;
  }

  if (name == "watchdog") {
#if defined(FURBLE_M5STICKS3)
    if (!booleanSeedValue(value)) {
      std::cerr << "Invalid watchdog: " << value << '\n';
      std::exit(2);
    }
    return;
#else
    std::cerr << "Unsupported scenario seed on this board: watchdog\n";
    std::exit(2);
#endif
  }

  constexpr const char *intervalSeeds[] = {
      "interval_count", "interval_delay", "interval_shutter", "interval_wait", "bulb_duration",
  };
  if (std::find(std::begin(intervalSeeds), std::end(intervalSeeds), name)
      != std::end(intervalSeeds)) {
    if (parseUnsigned(value) > std::numeric_limits<uint16_t>::max()) {
      std::cerr << "Invalid " << name << ": " << value << '\n';
      std::exit(2);
    }
    return;
  }

  if (name == "battery_level") {
    if (parseUnsigned(value) > 100) {
      std::cerr << "Invalid battery_level: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "ivl_sleep_thr") {
    if (parseUnsigned(value) > 999) {
      std::cerr << "Invalid ivl_sleep_thr: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "resume_fixture") {
    if (value != "invalid" && value != "stale" && value != "completed" && value != "outofrange"
        && value != "mismatched" && value != "early" && value != "future" && value != "late"
        && value != "wrong_camera" && value != "second_camera") {
      std::cerr << "Invalid resume_fixture: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "battery_voltage") {
    batteryVoltage(value);
    return;
  } else if (name == "battery_current") {
    parseSigned(value, "battery_current");
    return;
  } else if (name == "battery_charging") {
    if (!booleanSeedValue(value)) {
      std::cerr << "Invalid battery_charging: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "ble_peers") {
    if (!bleTopologyIsValid(value)) {
      std::cerr << "Invalid ble_peers: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "scan_timeout") {
    parseUnsigned(value);
    return;
  } else if (name == "secure_stall_ms" || name == "gps_reader_hold_ms") {
    parseUnsigned(value);
    return;
  } else if (name == "ble_max_clients") {
    parseUnsigned(value);
    return;
  } else if (name == "board") {
    // Which board profile row the run exercises. "detected" keeps the board
    // M5Unified reports; "stamps3" is the Waveshare ESP32-S3-ETH image's row and
    // "core" the M5Stack Core's, the two whose Port A carries no GPS UART.
    if (value != "detected" && value != "stamps3" && value != "core") {
      std::cerr << "Invalid board: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "rail_supply") {
    if (value != "battery" && value != "usb" && value != "port" && value != "unknown"
        && value != "unreadable") {
      std::cerr << "Invalid rail_supply: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "ir_burst_ms") {
    parseUnsigned(value);
    return;
  } else if (name == "gps_baud") {
    if (value != "auto" && value != "0" && value != "9600" && value != "115200") {
      std::cerr << "Invalid gps_baud: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_receiver") {
    // "any" answers whatever the driver programmed, "none" is an empty port,
    // otherwise the receiver only answers at that one rate.
    if (value != "any" && value != "none" && value != "4800" && value != "9600" && value != "19200"
        && value != "38400" && value != "57600" && value != "115200") {
      std::cerr << "Invalid gps_receiver: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_sats") {
    if (value != "default" && value != "none" && value != "one" && value != "twelve"
        && value != "duplicate" && value != "range" && value != "multi" && value != "partial"
        && value != "malformed") {
      std::cerr << "Invalid gps_sats: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_uart_chunk") {
    parseUnsigned(value);
    return;
  } else if (name == "gps_fix_date") {
    if (value != "fixture" && value != "modern" && value != "nodate" && value != "stale"
        && value != "coldstart" && value != "badrmc" && value != "emptyrmc"
        && value != "walkback") {
      std::cerr << "Invalid gps_fix_date: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_model") {
    // The receiver on the port: the historic CASIC unit, a virtual L1-only
    // u-blox MAX-M10S or MIA-M10Q, a virtual dual-band NEO-F10N (named, or
    // behind an unknown module string), a receiver that answers no binary
    // protocol, or one of the vendor text parts of plan 388.
    if (value != "casic" && value != "m10" && value != "m10-mia" && value != "f10"
        && value != "f10-unnamed" && value != "nmea" && value != "quectel" && value != "unicore") {
      std::cerr << "Invalid gps_model: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_m10_unknown_key") {
    // a UBX key id in hex the virtual M10 firmware refuses: NAV-PVT output,
    // AssistNow Autonomous or the power save mode
    if (value != "20910007" && value != "10230001" && value != "20d00001") {
      std::cerr << "Invalid gps_m10_unknown_key: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_uart_mode") {
    if (value != "ack" && value != "nack" && value != "timeout" && value != "malformed"
        && value != "partial" && value != "write-error" && value != "pause") {
      std::cerr << "Invalid gps_uart_mode: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "gps_uart_install") {
    // "fail" makes the fake driver refuse the install, which leaves the
    // firmware with no queue and no GPS task.
    if (value != "ok" && value != "fail") {
      std::cerr << "Invalid gps_uart_install: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "imu_chip") {
    if (value != "bmi270" && value != "mpu6886" && value != "none") {
      std::cerr << "Invalid imu_chip: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "webui_gate") {
    if (value != "on" && value != "off") {
      std::cerr << "Invalid webui_gate: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "task_create_fail") {
    // A FreeRTOS task name, or "all". The name is matched exactly when the task
    // is created; an unknown name is a silent no-op, so scenarios assert the
    // failure counter rather than assuming the injection fired.
    return;
  } else if (name == "hw_profile") {
    // "core-4mb" is the committed 4 MB build configuration and "core-16mb" is
    // the 16 MB part current Basic units ship; the bare name "core" is refused
    // so a scenario always states which flash assumption it means.
    if (value != "stickc" && value != "stickc-plus" && value != "stickc-plus2" && value != "sticks3"
        && value != "core-4mb" && value != "core-16mb" && value != "core2" && value != "tough"
        && value != "cores3" && value != "headless-s3" && value != "waveshare-s3-eth"
        && value != "tdeck" && value != "twatch-ultra" && value != "tbeam-supreme") {
      std::cerr << "Invalid hw_profile: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "psram_mode") {
    if (value != "absent" && value != "quad" && value != "octal" && value != "init_fail") {
      std::cerr << "Invalid psram_mode: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "pmic_variant") {
    if (value != "m5pm1" && value != "axp192" && value != "axp2101" && value != "ip5306"
        && value != "none") {
      std::cerr << "Invalid pmic_variant: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "battery_gauge") {
    if (value != "none" && value != "voltage" && value != "voltage_only"
        && value != "voltage_current" && value != "voltage_charge"
        && value != "four_level") {
      std::cerr << "Invalid battery_gauge: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "battery_state") {
    if (value != "present" && value != "absent" && value != "charging" && value != "full"
        && value != "low") {
      std::cerr << "Invalid battery_state: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "reset_reason") {
    if (value != "poweron" && value != "software" && value != "panic" && value != "int_wdt"
        && value != "task_wdt" && value != "tg1wdt" && value != "other_wdt" && value != "brownout"
        && value != "usb_uart_chip_reset" && value != "jtag" && value != "power_glitch"
        && value != "deepsleep") {
      std::cerr << "Invalid reset_reason: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "task_stack_region") {
    if (value != "internal" && value != "psram") {
      std::cerr << "Invalid task_stack_region: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "ota_boot") {
    if (value != "valid" && value != "pending" && value != "pending_no_fallback"
        && value != "factory" && value != "unrecorded") {
      std::cerr << "Invalid ota_boot: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "boot_defaults_marker") {
    if (value != "current" && value != "missing" && value != "stale") {
      std::cerr << "Invalid boot_defaults_marker: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "boot_profile") {
    if (value != "debug" && value != "release") {
      std::cerr << "Invalid boot_profile: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "wifi_fast_connect") {
    if (value != "usable" && value != "unusable") {
      std::cerr << "Invalid wifi_fast_connect: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "wifi_auth") {
    if (value != "known" && value != "unknown") {
      std::cerr << "Invalid wifi_auth: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "rtc_model") {
    if (value != "off" && value != "unbacked" && value != "backed") {
      std::cerr << "Invalid rtc_model: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "rtc_epoch") {
    if (!epochSeedIsValid(value)) {
      std::cerr << "Invalid rtc_epoch: " << value << " (expected 1577836800-4102444800)\n";
      std::exit(2);
    }
    return;
  } else if (name == "rtc_clock_lost") {
    if (!booleanSeedValue(value)) {
      std::cerr << "Invalid rtc_clock_lost: " << value << '\n';
      std::exit(2);
    }
    return;
  } else if (name == "time_epoch") {
    if (!epochSeedIsValid(value)) {
      std::cerr << "Invalid time_epoch: " << value << " (expected 1577836800-4102444800)\n";
      std::exit(2);
    }
    return;
  }

  std::cerr << "Unknown scenario seed: " << name << '\n';
  std::exit(2);
}

void readScript(const std::string &path) {
  std::ifstream file(path);
  if (!file) {
    std::cerr << "Could not open simulator script: " << path << '\n';
    std::exit(2);
  }

  std::string line;
  while (std::getline(file, line)) {
    const size_t comment = line.find('#');
    if (comment != std::string::npos) {
      line.resize(comment);
    }
    std::istringstream input(line);
    std::string command;
    input >> command;
    if (command.empty()) {
      continue;
    }

    const std::vector<std::string> args = scriptWords(trim(line));
    const size_t stepsBefore = steps.size();
    const auto rejectArity = [](const std::string &name, const std::string &usage) {
      std::cerr << name << " requires " << usage << '\n';
      std::exit(2);
    };
    const auto exactArgs = [&args](size_t count) { return args.size() == count; };

    if (command == "seed") {
      if (!exactArgs(3)) {
        rejectArity("seed", "exactly a name and value");
      }
      if (scenarioSettings.find(args[1]) != scenarioSettings.end()) {
        std::cerr << "Duplicate scenario seed: " << args[1] << '\n';
        std::exit(2);
      }
      validateSeed(args[1], args[2]);
      scenarioSettings[args[1]] = args[2];
      continue;
    }

    if (command == "wait" || command == "advance") {
      if (!exactArgs(2)) {
        rejectArity(command, "exactly one duration");
      }
      Step step;
      step.type = StepType::WAIT;
      step.milliseconds = parseUnsigned(args[1]);
      steps.push_back(step);
    } else if (command == "stall") {
      if (!exactArgs(2)) {
        rejectArity("stall", "exactly one non-zero duration");
      }
      Step step;
      step.type = StepType::STALL;
      step.milliseconds = parseUnsigned(args[1]);
      if (step.milliseconds == 0) {
        rejectArity("stall", "exactly one non-zero duration");
      }
      steps.push_back(step);
    } else if (command == "key" || command == "press") {
      if (!exactArgs(2)) {
        rejectArity(command, "exactly one key");
      }
      Step step;
      step.type = StepType::KEY;
      step.key = keyCode(args[1]);
      if (step.key == SDLK_UNKNOWN) {
        std::cerr << "Unknown simulator key: " << args[1] << '\n';
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "btn" || command == "button") {
      // Press a physical button by name: a, b, c or pwr. An optional second
      // token "hold"/"long" selects the left-button long-press escape. Absent
      // it, the button taps. The name is validated against the board's button
      // set here so pressing an absent button (BtnC on a Stick, BtnPWR on a
      // Core) fails at parse time.
      if (args.size() < 2 || args.size() > 3) {
        rejectArity(command, "a button and optional hold modifier");
      }
      std::string name = args[1];
      std::transform(name.begin(), name.end(), name.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (!buttonKnown(name)) {
        std::cerr << "Unknown or unavailable simulator button for this board: " << name << '\n';
        std::exit(2);
      }
      Step step;
      step.type = StepType::BTN;
      step.name = name;
      std::string hold = args.size() == 3 ? args[2] : "";
      if (hold == "hold" || hold == "long") {
        step.hold = true;
      } else if (!hold.empty()) {
        std::cerr << "Unknown simulator button modifier: " << hold << '\n';
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "btn-hold" || command == "button-hold") {
      // Press a physical button for a virtual duration, sampling LVGL at the
      // same cadence its input timer uses. This is the repeat-timing seam:
      // a short hold is one event, a hold past the long-press threshold
      // repeats at the configured interval.
      if (!exactArgs(3)) {
        rejectArity(command, "a button and a duration in milliseconds");
      }
      std::string name = args[1];
      std::transform(name.begin(), name.end(), name.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (!buttonKnown(name)) {
        std::cerr << "Unknown or unavailable simulator button for this board: " << name << '\n';
        std::exit(2);
      }
      Step step;
      step.type = StepType::BTN_HOLD;
      step.name = name;
      step.milliseconds = parseUnsigned(args[2]);
      if (step.milliseconds == 0 || step.milliseconds > MAX_EVENTUAL_TIMEOUT_MS) {
        rejectArity(command, "a duration between 1 and 60000 milliseconds");
      }
      steps.push_back(step);
    } else if (command == "capture") {
      if (!exactArgs(2)) {
        rejectArity("capture", "exactly one file name");
      }
      Step step;
      step.type = StepType::CAPTURE;
      step.name = args[1];
      steps.push_back(step);
    } else if (command == "uart-dump") {
      if (!exactArgs(1)) {
        rejectArity("uart-dump", "no arguments");
      }
      Step step;
      step.type = StepType::UART_DUMP;
      steps.push_back(step);
    } else if (command == "uart-mode" || command == "gps-uart") {
      if (!exactArgs(2)) {
        rejectArity(command, "exactly one mode");
      }
      Step step;
      step.type = StepType::UART_MODE;
      step.name = args[1];
      if (step.name != "ack" && step.name != "nack" && step.name != "timeout"
          && step.name != "malformed" && step.name != "partial" && step.name != "write-error"
          && step.name != "pause") {
        std::cerr
            << "uart-mode requires ack, nack, timeout, malformed, partial, write-error or pause\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "uart-event" || command == "gps-uart-event") {
      if (!exactArgs(2)) {
        rejectArity(command, "exactly one event");
      }
      Step step;
      step.type = StepType::UART_EVENT;
      step.name = args[1];
      if (step.name != "data" && step.name != "fifo" && step.name != "buffer"
          && step.name != "break" && step.name != "parity" && step.name != "frame"
          && step.name != "pattern") {
        std::cerr << "uart-event requires data, fifo, buffer, break, parity, frame or pattern\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-restart") {
      if (!exactArgs(2)) {
        rejectArity("gps-restart", "exactly one mode");
      }
      Step step;
      step.type = StepType::GPS_RESTART;
      step.name = args[1];
      if (step.name != "hot" && step.name != "warm" && step.name != "cold") {
        std::cerr << "gps-restart requires hot, warm or cold\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-receiver") {
      if (!exactArgs(2)) {
        rejectArity("gps-receiver", "exactly one receiver rate");
      }
      Step step;
      step.type = StepType::GPS_RECEIVER;
      step.name = args[1];
      if (step.name != "any" && step.name != "none" && step.name != "4800" && step.name != "9600"
          && step.name != "19200" && step.name != "38400" && step.name != "57600"
          && step.name != "115200") {
        std::cerr << "gps-receiver requires any, none, or one of the six ladder rates\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-sats") {
      if (!exactArgs(2)) {
        rejectArity("gps-sats", "exactly one fixture name");
      }
      Step step;
      step.type = StepType::GPS_SATS;
      step.name = args[1];
      if (step.name != "default" && step.name != "none" && step.name != "one"
          && step.name != "twelve" && step.name != "duplicate" && step.name != "range"
          && step.name != "multi" && step.name != "partial" && step.name != "malformed") {
        std::cerr << "gps-sats requires default, none, one, twelve, duplicate, range, multi, "
                     "partial or malformed\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-monhw") {
      if (!exactArgs(2)) {
        rejectArity("gps-monhw", "exactly one response length");
      }
      Step step;
      step.type = StepType::GPS_MONHW;
      step.name = args[1];
      if (step.name != "full" && step.name != "short") {
        std::cerr << "gps-monhw requires full or short\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-fix-date") {
      if (!exactArgs(2)) {
        rejectArity("gps-fix-date", "exactly one date fixture");
      }
      Step step;
      step.type = StepType::GPS_FIX_DATE;
      step.name = args[1];
      if (step.name != "fixture" && step.name != "modern" && step.name != "nodate"
          && step.name != "stale" && step.name != "coldstart" && step.name != "badrmc"
          && step.name != "emptyrmc" && step.name != "walkback") {
        std::cerr << "gps-fix-date requires fixture, modern, stale, coldstart, badrmc, emptyrmc, "
                     "walkback or nodate\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "gps-eph-corrupt") {
      if (!exactArgs(1)) {
        rejectArity("gps-eph-corrupt", "no arguments");
      }
      Step step;
      step.type = StepType::GPS_EPH_CORRUPT;
      steps.push_back(step);
    } else if (command == "home") {
      if (!exactArgs(1)) {
        rejectArity("home", "no arguments");
      }
      Step step;
      step.type = StepType::HOME;
      steps.push_back(step);
    } else if (command == "back") {
      if (!exactArgs(1)) {
        rejectArity("back", "no arguments");
      }
      Step step;
      step.type = StepType::BACK;
      steps.push_back(step);
    } else if (command == "report") {
      if (!exactArgs(2)) {
        rejectArity("report", "exactly one file name");
      }
      Step step;
      step.type = StepType::REPORT;
      step.name = args[1];
      steps.push_back(step);
    } else if (command == "restart") {
      // Simulated reboot. Takes no arguments and must be followed by at least
      // one step: a resumed run that starts past the last step would idle
      // forever, which is a scenario authoring error worth catching at parse
      // time.
      if (!exactArgs(1)) {
        rejectArity("restart", "no arguments");
      }
      Step step;
      step.type = StepType::RESTART;
      steps.push_back(step);
    } else if (command == "action") {
      Step step;
      step.type = StepType::ACTION;
      std::getline(input, step.name);
      step.name = trim(step.name);
      if (step.name.empty()) {
        std::cerr << "action requires a name\n";
        std::exit(2);
      }
      std::string error;
      if (!parseScenarioAction(step.name, &step.action, &error)) {
        std::cerr << "Invalid simulator action '" << step.name << "': " << error << '\n';
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "print") {
      if (!exactArgs(2)) {
        rejectArity("print", "exactly one key");
      }
      Step step;
      step.type = StepType::PRINT;
      step.name = args[1];
      steps.push_back(step);
    } else if (command == "assert") {
      if (!exactArgs(3)) {
        rejectArity("assert", "exactly a key and an expected value");
      }
      Step step;
      step.type = StepType::ASSERT;
      step.name = args[1];
      step.expected = args[2];
      steps.push_back(step);
    } else if (command == "assert-eventually" || command == "assert-eventually-virtual") {
      if (!exactArgs(4)) {
        rejectArity(command, "exactly TIMEOUT_MS KEY VALUE");
      }
      Step step;
      step.type = command == "assert-eventually" ? StepType::ASSERT_EVENTUALLY
                                                 : StepType::ASSERT_EVENTUALLY_VIRTUAL;
      step.timeoutMilliseconds = parseUnsigned(args[1]);
      step.name = args[2];
      step.expected = args[3];
      if (step.timeoutMilliseconds == 0 || step.timeoutMilliseconds > MAX_EVENTUAL_TIMEOUT_MS) {
        std::cerr << command << " timeout must be between 1 and " << MAX_EVENTUAL_TIMEOUT_MS
                  << " ms\n";
        std::exit(2);
      }
      steps.push_back(step);
    } else if (command == "xassert") {
      // Expected-fail assert. Documents a value the app SHOULD produce once a
      // pending product fix lands, without failing the run today. A mismatch
      // prints XFAIL and continues; a match fails the run so the follow-up fix
      // PR knows to promote the line back to a plain "assert". See sim/CLAUDE.md.
      //
      // "xassert board-varies KEY VALUE" is the one exception: a gap that is
      // already closed on some panels and open on others. One scenario file
      // runs on every board, so a match there is expected on the good panels
      // and must not fail the run. It still prints, so the line is visible.
      Step step;
      step.type = StepType::XASSERT;
      if (args.size() > 1 && args[1] == "board-varies") {
        if (!exactArgs(4)) {
          rejectArity("xassert board-varies", "exactly a key and an expected value");
        }
        step.boardVaries = true;
        step.name = args[2];
        step.expected = args[3];
      } else {
        if (!exactArgs(3)) {
          rejectArity("xassert", "exactly a key and an expected value");
        }
        step.name = args[1];
        step.expected = args[2];
      }
      steps.push_back(step);
    } else if (command == "assert_max") {
      // Numeric upper bound: the query value parsed as an integer must be at
      // most the expected value. Used for the redraw-storm probe, where a steady
      // page must hold its invalidation count low rather than at an exact value.
      if (!exactArgs(3)) {
        rejectArity("assert_max", "exactly a key and a maximum value");
      }
      Step step;
      step.type = StepType::ASSERT_MAX;
      step.name = args[1];
      step.expected = args[2];
      parseSigned(step.expected, "assert_max");
      steps.push_back(step);
    } else if (command == "assert_min") {
      // Numeric lower bound: the query value parsed as an integer must be at
      // least the expected value. Used to assert a page rendered widgets
      // (visible_objects >= 1) and that the bubble tracked a tilt in the right
      // direction without pinning an exact per-panel pixel value.
      if (!exactArgs(3)) {
        rejectArity("assert_min", "exactly a key and a minimum value");
      }
      Step step;
      step.type = StepType::ASSERT_MIN;
      step.name = args[1];
      step.expected = args[2];
      parseSigned(step.expected, "assert_min");
      steps.push_back(step);
    } else if (command == "exit") {
      if (!exactArgs(1)) {
        rejectArity("exit", "no arguments");
      }
      Step step;
      step.type = StepType::EXIT;
      steps.push_back(step);
    } else {
      std::cerr << "Unknown simulator script command: " << command << '\n';
      std::exit(2);
    }

    // Exactly one step per line, or none for a line that only carries a seed.
    if (steps.size() > stepsBefore) {
      steps.back().source = trim(line);
    }
  }

  for (const Step &step : steps) {
    if (step.type != StepType::ACTION) {
      continue;
    }
    const bool simpleFault =
        step.action.kind == scenario_action_kind_t::SIMPLE
        && (step.action.name == "ble-kill" || step.action.name == "ble-standby"
            || step.action.name == "ble-connect-fail" || step.action.name == "ble-connect-ok"
            || step.action.name == "ble-withhold-registration"
            || step.action.name == "ble-allow-registration");
    // The transport faults act on virtual BLE peers, so a scenario that uses
    // one without seeding a topology is a scripting error, not a silent no-op.
    if ((simpleFault || step.action.kind == scenario_action_kind_t::SECURE_STALL)
        && (scenarioSettings.find("ble_peers") == scenarioSettings.end()
            || scenarioSettings.at("ble_peers") == "none")) {
      std::cerr << "Invalid simulator action '" << step.name
                << "': requires seed ble_peers <topology>\n";
      std::exit(2);
    }
  }

  if (!steps.empty() && steps.back().type == StepType::RESTART) {
    std::cerr << "restart must not be the final step\n";
    std::exit(2);
  }
}

int32_t parseSigned(const std::string &value, const char *name) {
  try {
    size_t parsed = 0;
    const long number = std::stol(value, &parsed, 10);
    if (parsed != value.size()) {
      throw std::invalid_argument("trailing characters");
    }
    if (number < std::numeric_limits<int32_t>::min()
        || number > std::numeric_limits<int32_t>::max()) {
      throw std::out_of_range("int32 range");
    }
    return static_cast<int32_t>(number);
  } catch (const std::exception &) {
    std::cerr << "Invalid " << name << ": " << value << '\n';
    std::exit(2);
  }
}

uint16_t batteryVoltage(const std::string &value) {
  const uint32_t voltage = parseUnsigned(value);
  if (voltage > 65535) {
    std::cerr << "Invalid battery_voltage: " << value << '\n';
    std::exit(2);
  }
  return static_cast<uint16_t>(voltage);
}

uint32_t parseUnsigned(const std::string &value, const char *option, uint32_t maximum) {
  try {
    if (value.empty() || value[0] == '+' || value[0] == '-') {
      throw std::invalid_argument("signed or empty unsigned value");
    }
    size_t parsed = 0;
    const unsigned long number = std::stoul(value, &parsed, 10);
    if (parsed != value.size() || number > maximum) {
      throw std::out_of_range("range");
    }
    return static_cast<uint32_t>(number);
  } catch (const std::exception &) {
    std::cerr << "Invalid " << option << ": " << value << '\n';
    std::exit(2);
  }
}

std::filesystem::path reportPath(const std::string &name) {
  std::filesystem::path path(name);
  if (!path.has_extension()) {
    path += ".json";
  }
  if (path.is_absolute() || name.find('/') != std::string::npos) {
    return path;
  }
  return std::filesystem::path(reportDirectory) / path;
}

std::string capturePath(const std::string &name) {
  const std::string filename =
      name.size() >= 4 && name.substr(name.size() - 4) == ".png" ? name : name + ".png";
  return captureDirectory + "/" + filename;
}

void saveBoolean(const std::string &name, Settings::type_t type) {
  const auto found = scenarioSettings.find(name);
  if (found != scenarioSettings.end()) {
    Settings::save<bool>(type, parseBool(found->second));
  }
}

void saveByte(const std::string &name, Settings::type_t type) {
  const auto found = scenarioSettings.find(name);
  if (found != scenarioSettings.end()) {
    Settings::save<uint8_t>(type, static_cast<uint8_t>(parseUnsigned(found->second)));
  }
}

const char *controlStateName(Control::state_t state) {
  switch (state) {
    case Control::STATE_IDLE:
      return "idle";
    case Control::STATE_CONNECT:
      return "connect";
    case Control::STATE_CONNECTING:
      return "connecting";
    case Control::STATE_CONNECT_FAILED:
      return "connect_failed";
    case Control::STATE_ACTIVE:
      return "active";
    case Control::STATE_DISCONNECTING:
      return "disconnecting";
  }
  return "unknown";
}

// Report a boolean setting as "1" or "0" so scenarios can assert persistence.
std::string settingBoolValue(const std::string &name) {
  static const std::map<std::string, Settings::type_t> booleans = {
      {"fauxny",            Settings::FAUXNY           },
      {"autoconnect",       Settings::AUTOCONNECT      },
      {"reconnect",         Settings::RECONNECT        },
      {"multiconnect",      Settings::MULTICONNECT     },
      {"companion",         Settings::COMPANION        },
      {"ivl_sleep",         Settings::IVL_SLEEP        },
#if defined(FURBLE_M5STICKS3)
      {"watchdog",          Settings::WATCHDOG         },
#endif
      {"gps",               Settings::GPS              },
      {"gps_nmea",          Settings::GPS_NMEA         },
      {"gps_motion",        Settings::GPS_MOTION       },
      {"gps_extrap",        Settings::GPS_EXTRAP       },
      {"sd_gpx",            Settings::SD_GPX           },
      {"ir",                Settings::IR               },
      {"conn_saver",        Settings::CONN_SAVER       },
      {"preset_picker",     Settings::PRESET_PICKER    },
      {"show_title",        Settings::SHOW_TITLE       },
      {"tx_adaptive",       Settings::TX_ADAPTIVE      },
      {"recon_backoff",     Settings::RECON_BACKOFF    },
      {"auto_off_charging", Settings::AUTO_OFF_CHARGING},
      {"imu",               Settings::IMU              },
      {"imu_trigger",       Settings::IMU_TRIG         },
  };
  const auto found = booleans.find(name);
  if (found == booleans.end()) {
    return "";
  }
  return Settings::load<bool>(found->second) ? "1" : "0";
}

// Report a byte setting as its unsigned decimal value so scenarios can assert
// persistence of multi-choice settings such as the UI text size.
std::string settingByteValue(const std::string &name) {
  static const std::map<std::string, Settings::type_t> bytes = {
      {"text_size", Settings::TEXT_SIZE},
      {"legend",    Settings::LEGEND   },
      {"imu_wake",  Settings::IMU_WAKE },
      {"hw_motion", Settings::HW_MOTION},
  };
  const auto found = bytes.find(name);
  if (found == bytes.end()) {
    return "";
  }
  return std::to_string(static_cast<unsigned>(Settings::load<uint8_t>(found->second)));
}

// Enforcement default is on. "seed liveness_check false" opts a scenario out
// of failing the run; detection and the violation counter keep running.
bool livenessEnforced(void) {
  const auto found = scenarioSettings.find("liveness_check");
  return found == scenarioSettings.end() || parseBool(found->second);
}

uint32_t livenessGraceMs(void) {
  const auto found = scenarioSettings.find("liveness_grace_ms");
  return found == scenarioSettings.end() ? LIVENESS_GRACE_DEFAULT_MS : parseUnsigned(found->second);
}

// The converse invariant the per-step asserts cannot watch continuously: a UI
// that presents Connected implies the camera links are actually up. Runs every
// driver tick on the UI task, reusing the exact ui.connected presentation
// check plus the per-camera link truth behind control.connected.
void checkLivenessInvariant(void) {
  if (scenarioUi == nullptr) {
    return;
  }

  auto &control = Control::getInstance();
  const size_t targets = control.getTargetCount();
  const size_t connected = control.getConnectedTargetCount();
  const bool presentsConnected = scenarioUi->simQueryState("connected") == "yes";
  const bool diverged = presentsConnected && connected < targets;
  if (!diverged) {
    livenessArmed = false;
    livenessLatched = false;
    return;
  }

  const uint32_t now = clockMillis();
  if (!livenessArmed) {
    livenessArmed = true;
    livenessDeadline = now + livenessGraceMs();
    return;
  }
  if (livenessLatched || !clockDeadlineReached(now, livenessDeadline)) {
    return;
  }

  livenessLatched = true;
  ++livenessViolations;
  if (livenessEnforced()) {
    std::cerr << "LIVENESS INVARIANT FAILED: UI shows Connected but only " << connected << " of "
              << targets << " camera links are live beyond the " << livenessGraceMs()
              << " ms grace period\n";
    std::cout.flush();
    requestExit(1);
    return;
  }
  std::cout << "liveness violation recorded (enforcement off): " << connected << " of " << targets
            << " camera links live\n";
}

// Transport faults. These act on the real MockNimBLE link behind a production
// Camera, so the observable is exactly the observable on hardware: the link is
// gone and whatever the production stack does next is what the scenario sees.
// There is no simulator-side control-state override any more.
//
//   ble-kill         sever every live link and leave the GAP disconnect event
//                    queued, so the camera keeps reporting connected over a
//                    link that is physically dead
//   ble-standby      run the standby drop of every flappy virtual peer: the
//                    peer re-arms its handshake failure budget, announces its
//                    power state and severs the link
//   ble-connect-fail make NimBLEClient::connect() fail at the transport
//   ble-connect-ok   let connects succeed again
//   ble-withhold-registration / ble-allow-registration
//                    make every Fujifilm peer answer the link but never
//                    confirm registration, so the production connect blocks
//                    in its registration wait
//   ble-secure-stall <ms>
//                    hold every Fujifilm peer inside secureConnection() for
//                    <ms> virtual milliseconds. 0 restores the instant
//                    handshake, which is how a scenario models the bond being
//                    refreshed after a stale-bond cycle
//
// Returns true when the action was one of these, so the caller does not also
// dispatch it into the UI.
bool applyTransportFaultAction(const scenario_action_t &action, bool *applied) {
  if (action.kind == scenario_action_kind_t::MEMORY_DUMP) {
    *applied = memoryDump(action.name, scenarioName);
    return true;
  }

  if (action.kind == scenario_action_kind_t::SECURE_STALL) {
    bleSetSecureStallMs(action.index);
    *applied = true;
    return true;
  }

  if (action.kind == scenario_action_kind_t::RTC_COUNTDOWN) {
    // Probe the BM8563 countdown the platform drives, through the same model
    // entry points powerOffUntil() uses: program, then record the firmware
    // verdict. Both sides apply the rule in FurbleRtcCountdown.h, so a scenario
    // pins the 270 s mode switch, the 255 clamp and the early-wake window.
    const int requested = static_cast<int>(action.index);
    const int programmed = hwRtcProgram(requested);
    hwRtcNotePlan(requested, Platform::TIMED_WAKE_MAX_EARLY_S);
    if (!RtcCountdown::accepted(requested, programmed, Platform::TIMED_WAKE_MAX_EARLY_S)) {
      // Same cleanup as the platform: a rejected request must not leave a
      // countdown armed that a later manual power off could wake on.
      hwRtcClearTimer();
      hwRtcDisableIrq();
    }
    ESP_LOGI("platform", "rtc-countdown %d -> %d seconds", requested, programmed);
    *applied = true;
    return true;
  }

  if (action.kind != scenario_action_kind_t::SIMPLE) {
    return false;
  }

  if (action.name == "ble-kill") {
    *applied = bleDropLink(-1, /*deliverCallback=*/false);
    return true;
  }
  if (action.name == "ble-standby") {
    *applied = blePeerStandbyDrop(-1);
    return true;
  }
  if (action.name == "ble-withhold-registration") {
    *applied = bleSetWithholdRegistration(true);
    return true;
  }
  if (action.name == "ble-allow-registration") {
    *applied = bleSetWithholdRegistration(false);
    return true;
  }
  if (action.name == "ble-connect-fail") {
    bleSetConnectFail(true);
    *applied = true;
    return true;
  }
  if (action.name == "ble-connect-ok") {
    bleSetConnectFail(false);
    *applied = true;
    return true;
  }
  if (action.name == "ir-fire") {
    // Same gates as the console `ir fire` command, so the action cannot claim a
    // burst the firmware would refuse. The rail hold then follows the shim in
    // sim/shim/FurbleIR.h.
    IR &ir = IR::getInstance();
    *applied = ir.isSupported() && Settings::load<Settings::IR>();
    if (*applied) {
      ir.fire();
    }
    return true;
  }
  if (action.name == "ir-frame") {
    // The lowest-level pin injector for the IR model: no firmware gate, because
    // the point is to model a frame the emitter drove, not to drive it. A real
    // burst reaches the same entry point through sim/shim/FurbleIR.h.
    hwIrFrame();
    *applied = true;
    return true;
  }
  if (action.name == "feedback-light") {
    // The feedback LED's pin write, so a pulse can be placed inside an IR frame
    // window on a board whose LED and emitter are one pin.
    hwLightPulse();
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-panic") {
    crashLogInject(4, "ui", "Guru Meditation Error: synthetic panic record");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-task-wdt") {
    crashLogInject(6, "mqtt", "Task watchdog got triggered: mqtt");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-tg1wdt") {
    crashLogInject(6, "sys_evt", "TG1WDT_SYS_RST");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-brownout") {
    crashLogInject(9, "pmic", "brownout reset");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-usb-uart") {
    crashLogInject(11, "usb_serial_jtag", "USB_UART_CHIP_RESET");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-software") {
    crashLogInject(3, "ui", "software restart");
    *applied = true;
    return true;
  }
  if (action.name == "crash-inject-poweron") {
    crashLogInject(1, "pmic", "power-on reset");
    *applied = true;
    return true;
  }

  // Board, PMIC, power-button, USB, radio and peripheral quirks. The model
  // returns false for actions it does not own, so the normal UI dispatch still
  // sees those.
  if (action.name == "webui-enable") {
    webuiMemoryEnable();
    *applied = true;
    return true;
  }
  // Board-level PMIC events the retained model owns rather than the chips the
  // hardware model aggregates.
  if (action.name == "pmic-irq-5vin") {
    // A 5VIN event latches in M5PM1 IRQ Status 2. The motion path only clears
    // Status 1, so this latch holds the aggregated IRQ line on its own.
    *applied = pmicInjectSystemIrq(M5PM1_IRQ_SYS_5VIN_OUT);
    return true;
  }
  if (action.name == "pmic-irq-clear") {
    // Status 2 is write-0-to-clear, so only a write releases the latch.
    *applied = pmicClearSystemIrq();
    return true;
  }

  // A disturbance of the virtual text receiver at the wire, below the driver
  // (docs/sim.md, plan 388 third follow-up).
  if (action.name.rfind("gps-text-", 0) == 0) {
    *applied = furble_sim_text_action(action.name);
    return true;
  }

  // The shared EXT 5 V output, through the production call, so the model sees
  // the same switch traffic the GPS driver produces. #493 gave that rail one
  // owner and a reference count, so the step takes the GPS holder and releases
  // it again, which is exactly what the receiver does. A board whose profile
  // has no switchable rail reports no effect rather than failing the step.
  if (action.name == "gps-rail-on" || action.name == "gps-rail-off") {
    const bool on = action.name == "gps-rail-on";
    *applied = Platform::getInstance().setRail(PowerBackend::Rail::EXT_5V, on);
    return true;
  }
  if (hwAction(action.name)) {
    *applied = true;
    return true;
  }

  return false;
}

const char *simActionResultName(UI::sim_action_result_t result) {
  switch (result) {
    case UI::sim_action_result_t::APPLIED:
      return "APPLIED";
    case UI::sim_action_result_t::VALID_NO_EFFECT:
      return "VALID_NO_EFFECT";
    case UI::sim_action_result_t::UNAVAILABLE:
      return "UNAVAILABLE";
    case UI::sim_action_result_t::INVALID:
      return "INVALID";
  }
  return "INVALID";
}

bool expectedSimActionResult(const scenario_action_t &action, UI::sim_action_result_t actual) {
  switch (action.expectation) {
    case scenario_action_expectation_t::APPLIED:
      return actual == UI::sim_action_result_t::APPLIED;
    case scenario_action_expectation_t::VALID_NO_EFFECT:
      return actual == UI::sim_action_result_t::VALID_NO_EFFECT;
    case scenario_action_expectation_t::UNAVAILABLE:
      return actual == UI::sim_action_result_t::UNAVAILABLE;
  }
  return false;
}

std::string queryValueUnscoped(const std::string &key);

// Resolve an assertable state key to a string. UI keys run on the UI task, so
// LVGL reads stay single threaded. Control and camera keys read the shared
// state the real app maintains. An observation must not move the device heap,
// so the whole query runs in a host allocation scope.
std::string queryValue(const std::string &key) {
  const HostAllocScope scope;
  return queryValueUnscoped(key);
}

std::string queryValueUnscoped(const std::string &key) {
  const auto prefixed = [&key](const char *prefix) {
    const size_t length = std::char_traits<char>::length(prefix);
    return key.size() >= length && key.compare(0, length, prefix) == 0;
  };

  if (key == "ui.liveness_violations") {
    // Driver-owned counter: how many times the continuous liveness invariant
    // fired. With "seed liveness_check false" the run keeps going, so this
    // query proves the invariant would have failed the scenario.
    return std::to_string(livenessViolations);
  }
  if (prefixed("ui.")) {
    if (scenarioUi == nullptr) {
      return "";
    }
    return scenarioUi->simQueryState(key.substr(3).c_str());
  }
  if (prefixed("control.")) {
    auto &control = Control::getInstance();
    const std::string sub = key.substr(std::char_traits<char>::length("control."));
    if (sub == "state") {
      return controlStateName(control.getState());
    }
    if (sub == "connected") {
      return std::to_string(control.getConnectedTargetCount());
    }
    if (sub == "targets") {
      return std::to_string(control.getTargetCount());
    }
    // The internals the 2026-08-28 wedge was diagnosed from: a control task
    // stuck in disconnecting with a connect still in progress, and quarantined
    // targets that never drained. Production exposes them to the debug console;
    // the simulator reads the same snapshot.
    const auto debug = control.getDebugState();
    if (sub == "zombies") {
      return std::to_string(debug.zombieCount);
    }
    if (sub == "connect_in_progress") {
      return debug.connectInProgress ? "yes" : "no";
    }
    if (sub == "connect_abort") {
      return debug.connectAbort ? "yes" : "no";
    }
    if (sub == "reconnect_attempt") {
      return std::to_string(debug.reconnectAttempt);
    }
    if (sub == "reconnect_backoff") {
      return debug.reconnectBackoff ? "yes" : "no";
    }
    if (sub == "infinite_reconnect") {
      return debug.infiniteReconnect ? "yes" : "no";
    }
    if (sub == "connecting_camera") {
      return debug.connectingCamera;
    }
    if (sub == "target_camera") {
      const auto cameras = control.getTargetCameras();
      if (cameras.empty() || cameras.front() == nullptr) {
        return "";
      }
      std::string name = cameras.front()->getName();
      // Assertions are whitespace-separated. Keep the existing target-camera
      // observable assertable for vendor names such as "FUJIFILM X-S20", as
      // row_text already does for rendered camera rows.
      for (char &character : name) {
        if (std::isspace(static_cast<unsigned char>(character))) {
          character = '_';
        }
      }
      return name;
    }
  }
  // Track points the firmware queued for the SD writer. Fix hold deliberately
  // keeps the camera geotagged without recording anything, so a scenario proves
  // the split by holding this count still while camera.geo_count climbs.
  if (key == "gpx.points") {
    return std::to_string(SD::getInstance().loggedPoints());
  }

  if (prefixed("camera.")) {
    const std::string sub = key.substr(std::char_traits<char>::length("camera."));
    if (sub == "count") {
      return std::to_string(CameraList::size());
    }
    // The geotag that actually reached the camera. Fix hold exists so this
    // keeps arriving after the receiver loses its fix, so a scenario asserts
    // the far end of the production GPS to camera path here rather than
    // inferring it from the GPS page. Coordinates are reported in units of
    // 1e-5 degrees so assert_min and assert_max can bound them.
    if (sub == "geo_count" || sub == "geo_lat_e5" || sub == "geo_lon_e5" || sub == "geo_utc_s") {
      const auto geo = FauxNY::getGeoRecord();
      if (sub == "geo_count") {
        return std::to_string(geo.count);
      }
      if (sub == "geo_utc_s") {
        return std::to_string((geo.hour * 3600) + (geo.minute * 60) + geo.second);
      }
      const double degrees = (sub == "geo_lat_e5") ? geo.latitude : geo.longitude;
      return std::to_string(static_cast<long long>(std::llround(degrees * 100000.0)));
    }
    if (sub == "shutter_presses") {
      return std::to_string(cameraShutterPresses());
    }
    if (sub == "shutter_releases") {
      return std::to_string(cameraShutterReleases());
    }
    if (sub == "focus_presses") {
      return std::to_string(cameraFocusPresses());
    }
    if (sub == "focus_releases") {
      return std::to_string(cameraFocusReleases());
    }
  }
  if (key == "control.idle_ticks") {
    return std::to_string(Furble::Control::getInstance().getIdleTicks());
  }
  if (key == "camera.idle_ticks") {
    return std::to_string(Furble::Sim::targetIdleTicks());
  }
  if (key == "sim.radio_connected") {
    return Furble::Sim::profilerRadioConnected() ? "yes" : "no";
  }
  if (key == "sim.icon_timer") {
    return std::to_string(Furble::Sim::profilerTimerFireCount("icon_timer"));
  }
  if (key == "scan.end_callbacks") {
    return std::to_string(Scan::getInstance().endCallbackCount());
  }
  if (key == "scan.active") {
    return Scan::getInstance().isActive() ? "yes" : "no";
  }
  if (key == "scan.timeout") {
    return std::to_string(Furble::Settings::load<uint32_t>(Furble::Settings::SCAN_TIMEOUT));
  }
  if (key == "scan.advertisements") {
    return std::to_string(bleAdvertisementCount());
  }
  if (key == "ble.peers") {
    return std::to_string(blePeerCount());
  }
  if (prefixed("ble.peer.")) {
    // Per-peer write observability: `ble.peer.<n>.writes` is the journal count
    // and `ble.peer.<n>.last_write` is its final payload as lowercase hex
    // without separators. `<n>` is the seeded topology registration order, so
    // a scenario asserts the far end of a shutter or focus path without the
    // driver knowing any vendor's payload layout.
    const std::string sub = key.substr(std::char_traits<char>::length("ble.peer."));
    const size_t dot = sub.find('.');
    if (dot == std::string::npos) {
      std::cerr << "Peer write assert needs <index>.writes or <index>.last_write\n";
      requestExit(2);
      return "";
    }
    const std::string indexText = sub.substr(0, dot);
    const std::string field = sub.substr(dot + 1);
    size_t parsed = 0;
    size_t index = 0;
    try {
      if (indexText.empty() || indexText[0] == '+' || indexText[0] == '-') {
        throw std::invalid_argument("empty or signed index");
      }
      const unsigned long value = std::stoul(indexText, &parsed, 10);
      if (parsed != indexText.size()) {
        throw std::invalid_argument("trailing index");
      }
      index = static_cast<size_t>(value);
    } catch (const std::exception &) {
      std::cerr << "Invalid peer write index: " << indexText << '\n';
      requestExit(2);
      return "";
    }
    if (field != "writes" && field != "last_write") {
      std::cerr << "Unknown peer write field: " << field << '\n';
      requestExit(2);
      return "";
    }
    size_t count = 0;
    std::string lastWrite;
    if (!blePeerWriteStats(index, &count, &lastWrite)) {
      std::cerr << "No peer write journal at index " << index << '\n';
      requestExit(2);
      return "";
    }
    return field == "writes" ? std::to_string(count) : lastWrite;
  }
  if (key == "ble.unmatched_peers") {
    return std::to_string(bleUnmatchedPeerCount());
  }
  if (key == "ble.saved_cameras") {
    return std::to_string(bleSavedCameraCount());
  }
  if (key == "scan.start_probe_blocked") {
    return Scan::getInstance().startProbeBlocked() ? "1" : "0";
  }
  if (prefixed("rail.")) {
    // The EXT_5V ownership model: who holds the rail, whether it is powered,
    // what the modelled PMIC reports for the supply, and how many requests were
    // refused. See include/FurbleRail.h and plans/364.
    auto &platform = Furble::Platform::getInstance();
    const std::string sub = key.substr(std::char_traits<char>::length("rail."));
    if (sub == "on") {
      return furble_sim_uart_rail_on() ? "1" : "0";
    }
    if (sub == "supply") {
      return Furble::Sim::hwRailSupplyName();
    }
    if (sub == "cuts_refused") {
      return std::to_string(platform.railCutRefusals());
    }
    if (sub == "enables_refused") {
      return std::to_string(platform.railEnableRefusals());
    }
    if (sub == "interlock") {
      return Furble::PlatformPolicy::railEnableVerdictName(platform.railLastVerdict());
    }
    if (sub == "ir_held") {
      return Furble::IR::getInstance().railHeld() ? "1" : "0";
    }
    if (sub == "ir_bursts") {
      return std::to_string(Furble::IR::getInstance().bursts());
    }
  }
  if (prefixed("gps.")) {
    auto &gps = Furble::GPS::getInstance();
    const std::string sub = key.substr(std::char_traits<char>::length("gps."));
    if (sub == "enabled") {
      return gps.isEnabled() ? "1" : "0";
    }
    if (sub == "source") {
      return Furble::GPS::sourceName(gps.getSource());
    }
    if (sub == "satellites") {
      return std::to_string(gps.getSatellites());
    }
    if (sub == "backend") {
      return Furble::GPS::backendName(gps.getBackend());
    }
    if (sub == "from_pvt") {
      return gps.getStatusSnapshot().from_pvt ? "1" : "0";
    }
    if (sub == "time_resolved") {
      return gps.getStatusSnapshot().time_resolved ? "1" : "0";
    }
    if (sub == "hacc_mm") {
      // NAV-PVT horizontal accuracy as the snapshot carries it, "none" when
      // the fix did not come with one
      const auto status = gps.getStatusSnapshot();
      return status.accuracy_valid
                 ? std::to_string(static_cast<long>(std::lround(status.h_acc_m * 1000.0F)))
                 : "none";
    }
    if (sub.rfind("ubx.", 0) == 0) {
      const auto ubx = gps.getUbxStatus();
      const std::string field = sub.substr(4);
      if (field == "firmware") {
        // a scenario value is one token, so spaces read as underscores
        std::string firmware = ubx.firmware.empty() ? "none" : ubx.firmware;
        std::replace(firmware.begin(), firmware.end(), ' ', '_');
        return firmware;
      }
      if (field == "module") {
        return ubx.module.empty() ? "none" : ubx.module;
      }
      if (field == "verified") {
        return std::to_string(ubx.config_verified);
      }
      // The signal band capability: which bands the receiver implements, how
      // furble learned it, and whether the configuration wrote them.
      if (field == "bands") {
        return std::to_string(ubx.bands);
      }
      if (field == "band_probed") {
        return ubx.bands_probed ? "1" : "0";
      }
      if (field == "family") {
        return std::to_string(ubx.family);
      }
      if (field == "psm_supported") {
        return ubx.psm_supported ? "1" : "0";
      }
      if (field == "l5_written") {
        return ubx.l5_written ? "1" : "0";
      }
      if (field == "l5_refused") {
        return ubx.l5_refused ? "1" : "0";
      }
      if (field == "sos_restore") {
        return std::to_string(ubx.sos_restore);
      }
      if (field == "sos_backup") {
        return std::to_string(ubx.sos_backup);
      }
      if (field == "naks") {
        return std::to_string(ubx.naks);
      }
      if (field == "fix_type") {
        return ubx.have_pvt ? std::to_string(ubx.pvt.fixType) : "none";
      }
      // What the last configuration sent, from Ubx::Plan.
      const std::pair<const char *, uint32_t> plan[] = {
          {"gnss",         ubx.gnss         },
          {"psm",          ubx.psm          },
          {"rate_ms",      ubx.rate_ms      },
          {"ana",          ubx.ana          },
          {"gnss_refused", ubx.gnss_refused },
          {"psm_refused",  ubx.psm_refused  },
          {"rate_clamped", ubx.rate_clamped },
          {"backup",       ubx.backup_supply},
      };
      for (const auto &entry : plan) {
        if (field == entry.first) {
          return ubx.configured ? std::to_string(entry.second) : "none";
        }
      }
    }
#if defined(FURBLE_SIM)
    if (sub == "fresh_fixes_parsed") {
      return std::to_string(gps.simFreshFixesParsed());
    }
    if (sub == "duty_wake_fixes_parsed") {
      return std::to_string(gps.simDutyWakeFixesParsed());
    }
    if (sub == "readers_lock_free") {
      return gps.simReadersLockFree() ? "yes" : "no";
    }
    if (sub == "duty_settled") {
      return gps.simDutySettled() ? "yes" : "no";
    }
#endif
    if (sub == "sats_in_view") {
      return std::to_string(gps.getSatelliteReport().in_view);
    }
    if (sub == "sats_used") {
      return std::to_string(gps.getSatelliteReport().used);
    }
    if (sub == "sats_fix") {
      return std::to_string(gps.getSatelliteReport().dop.fix_type);
    }
    if (sub == "sats_capture") {
      return gps.satelliteCaptureEnabled() ? "1" : "0";
    }
    if (sub == "monhw") {
      // "none" until a MON-HW frame has been decoded, then the four fields the
      // console prints, so a scenario can assert the decode and not just the
      // poll leaving the port.
      const auto report = gps.getMonHw();
      if (!report.have || !report.hw.valid) {
        return "none";
      }
      return std::to_string(report.hw.noise) + "/" + std::to_string(report.hw.agc) + "/"
             + std::to_string(report.hw.antenna_status) + "/"
             + std::to_string(report.hw.jam_indicator);
    }
    if (sub == "receiver") {
      return Furble::GPS::receiverStateName(gps.getReceiverState());
    }
    if (sub == "baud") {
      return std::to_string(gps.getDetectedBaud());
    }
    if (sub == "eph_cached") {
      // Bytes the ephemeris cache occupies in NVS. Read through Preferences so
      // the query needs no knowledge of the record layout.
      Preferences prefs;
      if (!prefs.begin(FURBLE_STR, true)) {
        return "0";
      }
      const size_t length = prefs.isKey("gps_eph") ? prefs.getBytesLength("gps_eph") : 0;
      prefs.end();
      return std::to_string(length);
    }
    if (sub == "idle_wakes") {
      return std::to_string(gps.simIdleWakes());
    }
    if (sub == "timeouts") {
      return std::to_string(gps.simTimeouts());
    }
    if (sub == "state") {
      return Furble::Sim::profilerGpsState();
    }
    // The phase 1 detector state. "off" means the detector is not running at
    // all, which is the default and the state a receiver policy must never see.
    if (sub == "motion_state") {
      if (!gps.isMotionEnabled()) {
        return "off";
      }
      return gps.isStationary() ? "stationary" : "moving";
    }
    if (sub == "degraded") {
      return gps.getCycleStatusSnapshot().degraded ? "1" : "0";
    }
    if (sub == "degraded_retries") {
      return std::to_string(gps.getCycleStatusSnapshot().retries);
    }
    if (sub.rfind("text.", 0) == 0) {
      // The vendor text driver's own status, not the virtual receiver's view.
      // A refusal flag is only ever set by the planner, so a regression that
      // stopped publishing one fails here rather than passing silently.
      const auto text = gps.getTextStatus();
      const std::string field = sub.substr(5);
      if (field == "configured") {
        return text.configured ? "1" : "0";
      }
      if (field == "model") {
        return text.model.empty() ? "none" : text.model;
      }
      if (field == "fw") {
        return text.firmware.empty() ? "none" : text.firmware;
      }
      if (field == "platform") {
        return std::to_string(text.platform);
      }
      if (field == "acks") {
        return std::to_string(text.acks);
      }
      if (field == "naks") {
        return std::to_string(text.naks);
      }
      if (field == "timeouts") {
        return std::to_string(text.timeouts);
      }
      if (field == "save") {
        return (text.save == 1) ? "saved" : ((text.save == 2) ? "refused" : "not_tried");
      }
      if (field == "standby") {
        return (text.standby == 1) ? "sent" : ((text.standby == 2) ? "refused" : "not_tried");
      }
      if (field == "readback") {
        return text.readback_off ? "off" : "on";
      }
      if (field == "flash") {
        return text.flash_off ? "stopped" : "allowed";
      }
      if (field == "last") {
        return std::string(Furble::GpsText::opName(static_cast<Furble::GpsText::Op>(text.last_op)))
               + " "
               + Furble::GpsText::verdictName(
                   static_cast<Furble::GpsText::Verdict>(text.last_verdict));
      }
      if (field == "refused") {
        // fixed order so one scenario token compares the whole set
        std::string out;
        const std::pair<bool, const char *> flags[] = {
            {text.gnss_refused,     "gnss"    },
            {text.rate_refused,     "rate"    },
            {text.sbas_refused,     "sbas"    },
            {text.platform_refused, "platform"},
            {text.psm_refused,      "standby" },
        };
        for (const auto &flag : flags) {
          if (flag.first) {
            out += (out.empty() ? "" : ",");
            out += flag.second;
          }
        }
        return out.empty() ? "none" : out;
      }
    }
    if (sub.rfind("config.", 0) == 0) {
      const std::string field = sub.substr(7);
      const size_t dot = field.find('.');
      if (dot == std::string::npos) {
        std::cerr << "GPS config assert needs <index>.state or <index>.attempts\n";
        requestExit(2);
        return "";
      }
      size_t parsed = 0;
      size_t index = 0;
      try {
        const std::string indexText = field.substr(0, dot);
        if (indexText.empty() || indexText[0] == '+' || indexText[0] == '-') {
          throw std::invalid_argument("negative or empty index");
        }
        const unsigned long value = std::stoul(indexText, &parsed, 10);
        if (parsed != indexText.size()) {
          throw std::invalid_argument("trailing index");
        }
        index = static_cast<size_t>(value);
      } catch (const std::exception &) {
        std::cerr << "Invalid GPS config index: " << field.substr(0, dot) << '\n';
        requestExit(2);
        return "";
      }
      const auto status = gps.getConfigStatus();
      if (index >= status.size()) {
        return "";
      }
      const std::string property = field.substr(dot + 1);
      if (property == "state") {
        return Furble::GPS::configStateName(status[index].state);
      }
      if (property == "attempts") {
        return std::to_string(status[index].attempts);
      }
    }
  }
  if (key == "power.no_light_sleep") {
    return std::to_string(Power::getInstance().getCount(Power::LockType::NO_LIGHT_SLEEP));
  }
  if (key == "power.no_light_sleep_acquires") {
    return std::to_string(
        Power::getInstance().getStats(Power::LockType::NO_LIGHT_SLEEP).totalAcquires);
  }
  if (key == "time.gps") {
    // the wall clock was last set from GPS
    return (TimeKeeper::getInstance().status().source == TimeSource::GPS) ? "1" : "0";
  }
  if (key == "time.valid" || key == "time.source" || key == "time.rtc_available"
      || key == "time.rtc_battery" || key == "time.epoch_s" || key == "time.uncertainty_ms") {
    // The production clock's own answers, so a scenario asserts the seam the
    // firmware reads instead of a simulator copy of the rule.
    const auto status = TimeKeeper::getInstance().status();
    if (key == "time.valid") {
      return status.valid ? "yes" : "no";
    }
    if (key == "time.rtc_available") {
      return status.rtc_available ? "yes" : "no";
    }
    if (key == "time.rtc_battery") {
      return status.rtc_battery_backed ? "yes" : "no";
    }
    if (key == "time.epoch_s") {
      return std::to_string(status.epoch_us / 1000000ULL);
    }
    if (key == "time.uncertainty_ms") {
      // The claim the firmware makes about its own clock, so a scenario can
      // assert the bound a recovered value carries.
      return std::to_string(status.uncertainty_ms);
    }
    switch (status.source) {
      case TimeSource::NVS:
        return "nvs";
      case TimeSource::RTC:
        return "rtc";
      case TimeSource::COMPANION:
        return "companion";
      case TimeSource::GPS:
        return "gps";
      case TimeSource::NTP:
        return "ntp";
      case TimeSource::TIMED_WAKE:
        return "timed_wake";
      default:
        return "none";
    }
  }
  if (prefixed("m10.")) {
    // The virtual M10's own view: state, start type, counters and its
    // configuration database (m10.ram.<hex key>, m10.bbr.<hex key>).
    return furble_sim_m10_query(key.substr(std::char_traits<char>::length("m10.")));
  }
  if (prefixed("text.")) {
    // The virtual vendor text receiver on the port, Quectel or Unicore.
    return furble_sim_text_query(key.substr(std::char_traits<char>::length("text.")));
  }
  if (prefixed("uart.")) {
    const std::string sub = key.substr(std::char_traits<char>::length("uart."));
    const auto writes = furble_sim_uart_writes_snapshot();
    if (sub == "count") {
      return std::to_string(writes.size());
    }
    if (sub == "last") {
      if (writes.empty()) {
        return "";
      }
      std::string last = writes.back();
      while (!last.empty() && (last.back() == '\r' || last.back() == '\n')) {
        last.pop_back();
      }
      return last;
    }
    if (sub == "standby_5s_commands") {
      size_t count = 0;
      for (const auto &write : writes) {
        if (write == "$PCAS12,5*1B\r\n") {
          ++count;
        }
      }
      return std::to_string(count);
    }
    if (sub == "pcas03") {
      // The last $PCAS03 sentence the driver wrote, CRLF stripped, or empty.
      // The sentence prune reaches the wire only as the fallback for a CFG-MSG
      // write the receiver did not acknowledge, and the fake CASIC receiver
      // acknowledges every CFG-MSG frame by default, so a scenario reads this
      // only with `gps_uart_mode nack`. `uart.last` cannot stand in for it: the
      // prune's own binary frames follow the fallback on the wire.
      for (auto write = writes.rbegin(); write != writes.rend(); ++write) {
        if (write->rfind("$PCAS03,", 0) == 0) {
          std::string sentence = *write;
          while (!sentence.empty() && (sentence.back() == '\r' || sentence.back() == '\n')) {
            sentence.pop_back();
          }
          return sentence;
        }
      }
      return "";
    }
    // Binary traffic the write count cannot see: replayed assistance frames and
    // MON-HW polls, plus the rate the driver has the port set to.
    if (sub == "baud") {
      return std::to_string(furble_sim_uart_baud());
    }
    if (sub == "ubx_polls") {
      // UBX-MON-VER detection polls the driver wrote, B5 62 0A 04 00 00 0E 34
      const std::string poll("\xB5\x62\x0A\x04\x00\x00\x0E\x34", 8);
      return std::to_string(std::count(writes.begin(), writes.end(), poll));
    }
    if (sub == "eph_replay") {
      return std::to_string(furble_sim_uart_eph_replay_frames());
    }
    if (sub == "monhw_polls") {
      return std::to_string(furble_sim_uart_monhw_polls());
    }
  }
  if (prefixed("setting.")) {
    const std::string name = key.substr(std::char_traits<char>::length("setting."));
    std::string value = settingByteValue(name);
    if (value.empty()) {
      value = settingBoolValue(name);
    }
    if (value.empty()) {
      std::cerr << "Unknown setting for assert: " << name << '\n';
      requestExit(2);
      return "";
    }
    return value;
  }
  if (key == "platform.display_off") {
    return Furble::Sim::displayOffState();
  }
  if (key == "platform.power_off") {
    return simulatedPowerOff ? "yes" : "no";
  }
  if (key == "platform.light_sleep") {
    return esp_pm_sim_light_sleep_allowed() ? "yes" : "no";
  }
  if (prefixed("platform.battery.")) {
    const std::string field = key.substr(std::char_traits<char>::length("platform.battery."));
    if (field == "present") {
      return hwBatteryPresent() ? "yes" : "no";
    }
    if (field == "level") {
      return hwGaugeLevel() ? std::to_string(simulatedBattery.level) : "-1";
    }
    if (field == "voltage") {
      return hwGaugeVoltage() ? std::to_string(simulatedBattery.voltage) : "-1";
    }
    if (field == "current") {
      return hwGaugeCurrent() ? std::to_string(simulatedBattery.current) : "-1";
    }
    if (field == "charging") {
      return simulatedBattery.charging ? "yes" : "no";
    }
    if (field == "capacity") {
      return std::to_string(Platform::getInstance().getBatteryCapacity());
    }
    // The gauge capability the platform reports, which is the model side of
    // the charge-state agreement a board-row scenario asserts.
    if (field == "caps.level") {
      return hwGaugeLevel() ? "yes" : "no";
    }
    if (field == "caps.voltage") {
      return hwGaugeVoltage() ? "yes" : "no";
    }
    if (field == "caps.current") {
      return hwGaugeCurrent() ? "yes" : "no";
    }
    if (field == "caps.charging") {
      return hwGaugeCharge() ? "yes" : "no";
    }
  }
  if (prefixed("board.")) {
    // The firmware Profile row for the selected board. A scenario asserts the
    // same literal against this and against hw.*/power.*, so a row that drifts
    // from the hardware model fails instead of being checked against itself.
    const Board::Profile &profile = Board::profile();
    const std::string field = key.substr(std::char_traits<char>::length("board."));
    if (field == "name") {
      return profile.name;
    }
    if (field == "sd") {
      return profile.sdSlot ? "yes" : "no";
    }
    if (field == "audio") {
      return profile.feedbackSound ? "yes" : "no";
    }
    if (field == "rtc_backed") {
      return profile.rtcBatteryBacked ? "yes" : "no";
    }
    if (field == "can_power_off") {
      return profile.canPowerOff ? "yes" : "no";
    }
    if (field == "battery_mah") {
      return std::to_string(profile.batteryCapacityMah);
    }
    if (field == "battery_charging") {
      return profile.battery.charging ? "yes" : "no";
    }
    if (field == "battery_voltage") {
      return profile.battery.voltage ? "yes" : "no";
    }
    if (field == "ir") {
      return profile.irPin >= 0 ? "yes" : "no";
    }
    if (field == "gps_rail") {
      return profile.gpsRail ? "yes" : "no";
    }
    if (field == "rtc_on_bus") {
      return profile.rtcOnBus ? "yes" : "no";
    }
    if (field == "power_off_path") {
      return profile.powerOffPath ? "yes" : "no";
    }
    if (field == "led_active_low") {
      return profile.ledActiveLow ? "yes" : "no";
    }
    if (field == "ir_mark_low") {
      return profile.irMarkLow ? "yes" : "no";
    }
    if (field == "gps_pin_source") {
      switch (profile.gpsPinSource) {
        case Board::GpsPinSource::BOARD_SUPPORT:
          return "board-support";
        case Board::GpsPinSource::PROFILE:
          return "profile";
        default:
          return "none";
      }
    }
    if (field == "gps_rx_pin") {
      return std::to_string(profile.gpsRxPin);
    }
    if (field == "gps_tx_pin") {
      return std::to_string(profile.gpsTxPin);
    }
    if (field == "timed_wake") {
      switch (profile.timedWake) {
        case Board::TimedWake::PMIC_TIMER:
          return "pmic-timer";
        case Board::TimedWake::RTC_ALARM:
          return "rtc-alarm";
        default:
          return "none";
      }
    }
  }
  if (key == "platform.watchdog") {
    return watchdogState();
  }
  if (key == "platform.motion_wake") {
    return motionWakeState();
  }
  if (key == "platform.pmic_irq") {
    return pmicIrqState();
  }
  if (key == "platform.pmic_irq_status") {
    return pmicIrqStatus();
  }
  if (key == "boot_settings_imu") {
    return bootSettings().imu ? "1" : "0";
  }
  if (key == "boot_settings_fb_output") {
    return std::to_string(bootSettings().fb_output);
  }
  if (key == "platform.download_lock") {
    return downloadLockState();
  }
  if (key == "ble.secure_stall_aborted") {
    return bleSecureStallAborted() ? "yes" : "no";
  }
  if (key == "ble.live_clients") {
    return std::to_string(bleLiveClientCount());
  }
  if (key == "companion.boosts") {
    return std::to_string(companionBoostCount());
  }
  if (key == "ble.pairing_answers") {
    return std::to_string(blePairingAnswerCount());
  }
  if (key == "ble.pairing_answer") {
    if (blePairingAnswerCount() == 0) {
      return "none";
    }
    return bleLastPairingAnswerAccepted() ? "accept" : "reject";
  }
  if (key == "clock.ms") {
    return std::to_string(clockMillis());
  }
  if (prefixed("crash.")) {
    const std::string sub = key.substr(std::char_traits<char>::length("crash."));
    if (sub == "recovered") {
      return CrashLog::recovered() ? "yes" : "no";
    }
    if (sub == "pending") {
      return crashLogInjected() ? "yes" : "no";
    }
    const CrashRecord::record_t *record = CrashLog::lastRecord();
    if (record == nullptr) {
      return (sub == "clear") ? "yes" : "none";
    }
    if (sub == "reset") {
      return CrashRecord::resetReasonName(record->reset_reason);
    }
    if (sub == "task") {
      return record->task;
    }
    if (sub == "uptime") {
      return std::to_string(record->uptime_s);
    }
    if (sub == "heap_free") {
      return std::to_string(record->heap_free);
    }
    if (sub == "heap_largest") {
      return std::to_string(record->heap_largest);
    }
    if (sub == "last_log") {
      return CrashRecord::lastLogLine(*record);
    }
    if (sub == "last_log_present") {
      return CrashRecord::lastLogLine(*record)[0] == '\0' ? "no" : "yes";
    }
    if (sub == "clean") {
      return CrashRecord::clean(*record) ? "yes" : "no";
    }
    if (sub == "alloc_size") {
      return std::to_string(record->alloc_size);
    }
    if (sub == "alloc_caps") {
      char caps[16];
      std::snprintf(caps, sizeof(caps), "0x%08lx", static_cast<unsigned long>(record->alloc_caps));
      return caps;
    }
    if (sub == "alloc_task") {
      return record->alloc_size == 0 ? "none" : record->alloc_task;
    }
    if (sub == "alloc_function") {
      return record->alloc_size == 0 ? "none" : record->alloc_function;
    }
    if (sub == "summary") {
      char summary[CrashRecord::SUMMARY_BYTES] = {};
      CrashRecord::formatSummary(*record, summary, sizeof(summary));
      return summary;
    }
  }
#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
  if (prefixed("mqtt.")) {
    auto &mqtt = MQTT::getInstance();
    const std::string sub = key.substr(std::char_traits<char>::length("mqtt."));
    if (sub == "connected") {
      return mqtt.isConnected() ? "yes" : "no";
    }
    if (sub == "task") {
      return mqtt.simTaskCreated() ? "created" : "failed";
    }
    if (sub == "connect_failures") {
      return std::to_string(mqtt.simConnectFailures());
    }
    if (sub == "retry_delay") {
      return std::to_string(mqtt.simRetryDelayMs());
    }
    if (sub == "blocked") {
      return mqtt.simBlocked() ? "yes" : "no";
    }
  }
#endif
  if (prefixed("heap.")) {
    const std::string sub = key.substr(std::char_traits<char>::length("heap."));
    if (sub == "free") {
      return std::to_string(heapFree());
    }
    if (sub == "largest") {
      return std::to_string(heapLargest());
    }
    if (sub == "minimum") {
      return std::to_string(heapMinimumFree());
    }
    if (sub == "active") {
      return heapActive() ? "yes" : "no";
    }
    if (sub == "counting") {
      return heapCounting() ? "yes" : "no";
    }
    if (sub == "counted_internal") {
      return std::to_string(heapCountedBytes(false));
    }
    if (sub == "counted_external") {
      return std::to_string(heapCountedBytes(true));
    }
    if (sub == "counted_tasks") {
      return std::to_string(heapCountedTaskBytes());
    }
    if (sub == "pressure") {
      return MemoryPressure::levelName(MemoryPressure::current());
    }
    if (sub == "alloc_failures" || sub == "task_failures") {
      return std::to_string(heapAllocationFailures());
    }
    if (sub == "last_failed_task") {
      const char *task = heapLastFailedTask();
      return (task == nullptr || task[0] == '\0') ? "none" : task;
    }
    if (sub == "spiram_present") {
      return heapPsramPresent() ? "yes" : "no";
    }
    if (sub == "spiram_mode") {
      return heapPsramMode();
    }
    if (sub == "spiram_state") {
      return heapPsramState();
    }
    if (sub == "spiram_free") {
      return std::to_string(heapPsramFree());
    }
    if (sub == "spiram_largest") {
      return std::to_string(heapPsramLargest());
    }
    if (sub == "task_stack_region") {
      return heapTaskStackRegion();
    }
    if (sub == "flash_writes") {
      return std::to_string(heapFlashWrites());
    }
    if (sub == "flash_unsafe") {
      return heapFlashUnsafe() ? "yes" : "no";
    }
  }
  if (prefixed("webui.")) {
    const std::string sub = key.substr(std::char_traits<char>::length("webui."));
    if (sub == "supervisor") {
      return webuiSupervisorState();
    }
    if (sub == "server") {
      return webuiServerState();
    }
    if (sub == "gate") {
      return webuiGateReason();
    }
    if (sub == "attempts") {
      return std::to_string(webuiServerAttempts());
    }
    if (sub == "fail_closed") {
      return webuiFailClosed() ? "yes" : "no";
    }
    if (sub == "identity") {
      return webuiIdentityState();
    }
    if (sub == "gate_message") {
      const char *message = webuiGateMessage();
      return (message == nullptr) ? "" : message;
    }
  }

  if (key == "platform.timed_wake") {
    return Platform::getInstance().canTimedWake() ? "yes" : "no";
  }

  if (key == "platform.rail") {
    // The modelled Port A 5 V rail, which is what Platform::getRail() answers:
    // the board row sets the level at boot (M5GFX leaves EXTEN on for the StickC
    // and Plus, the StickS3 starts off) and the firmware's own acquire and
    // release move it from there. The fake receiver keeps answering after a cut,
    // so its own flag is not this answer.
    return hwRailOn() ? "on" : "off";
  }

  if (key == "platform.wake_marker") {
    Preferences prefs;
    prefs.begin(FURBLE_STR, true);
    const bool marker = prefs.get<bool>("sim_timed_wake", false);
    prefs.end();
    return marker ? "yes" : "no";
  }

  if (key == "boot.splash_shown") {
    return BootTimeline::recorded(BootTimeline::BOOT_SPLASH_SHOWN) ? "yes" : "no";
  }

  {
    const std::string hardware = hwQuery(key);
    if (!hardware.empty()) {
      return hardware;
    }
    const std::string memory = memoryQuery(key);
    if (!memory.empty()) {
      return memory;
    }
  }

  std::cerr << "Unknown assert key: " << key << '\n';
  requestExit(2);
  return "";
}

}  // namespace

namespace {
std::atomic<uint32_t> companionBoosts {0};
}  // namespace

void noteCompanionBoost(void) {
  companionBoosts.fetch_add(1, std::memory_order_relaxed);
}

uint32_t companionBoostCount(void) {
  return companionBoosts.load(std::memory_order_relaxed);
}

uint32_t livenessViolationCount(void) {
  return livenessViolations;
}

bool scenarioSettingIs(const char *name, const char *value) {
  if (name == nullptr || value == nullptr) {
    return false;
  }
  const auto found = scenarioSettings.find(name);
  return found != scenarioSettings.end() && found->second == value;
}

void preparePreferences(void) {
  generatedPreferencesPath.clear();
  generatedPreferencesOwned = false;
  const char *inherited = std::getenv("FURBLE_SIM_PREFS");
  const char *generated = std::getenv(GENERATED_PREFS_ENV);
  if (interactiveRun()) {
    unsetenv(GENERATED_PREFS_ENV);
    return;
  }
  // The deep-sleep runner deliberately supplies one flash image to two fresh
  // processes. Keep this opt-in seam separate from ordinary scripted runs,
  // which remain isolated per scenario and pid.
  const char *fixedPathEnv = std::getenv("FURBLE_SIM_DEEP_SLEEP_PREFS");
  if (fixedPathEnv != nullptr && fixedPathEnv[0] != '\0') {
    // setenv may reallocate the environment block, invalidating fixedPathEnv.
    const std::string fixedPath = fixedPathEnv;
    if (setenv("FURBLE_SIM_PREFS", fixedPath.c_str(), 1) != 0) {
      std::cerr << "simulator failed to set FURBLE_SIM_PREFS: " << std::strerror(errno) << '\n';
      std::exit(1);
    }
    const char *preserve = std::getenv("FURBLE_SIM_PRESERVE_PREFS");
    if (preserve == nullptr || preserve[0] == '\0' || preserve[0] == '0') {
      std::remove(fixedPath.c_str());
    }
    return;
  }
  // A resumed boot after a `restart` step keeps the store it was handed: that
  // file is the flash NVS the reboot carries over, and the re-exec gave the
  // rebooted device a new process id.
  // A resumed boot after a `restart` step keeps the exact generated store it
  // was handed. execvp() preserves the PID, but ownership still has to be
  // carried explicitly because process-local state was reinitialized.
  if (resumedBoot && inherited != nullptr && inherited[0] != 0 && generated != nullptr
      && std::string(generated) == std::string(inherited) + "|" + std::to_string(getpid())) {
    generatedPreferencesPath = inherited;
    generatedPreferencesOwned = true;
    return;
  }
  if (resumedBoot && inherited != nullptr && inherited[0] != 0) {
    return;
  }
  // A caller-selected path is persistent, even for a scripted run. A stale
  // generated marker is not authority to overwrite or remove that path.
  if (inherited != nullptr && inherited[0] != 0) {
    unsetenv(GENERATED_PREFS_ENV);
    return;
  }

  // Reclaim generated stores from runs that died without orderly cleanup. This
  // runs only when this run is about to create its own generated store, after
  // every caller-owned and fixed-path branch has returned. A live pid always
  // keeps its store; an encoded pid cannot prove more than liveness, so the
  // sweep is deliberately conservative.
  {
    std::error_code directoryError;
    std::filesystem::create_directories(".pio", directoryError);
    if (!directoryError) {
      (void)sweepStalePreferences(".pio", static_cast<int>(getpid()));
    }
  }

  // One flash image per simulator run. mkstemps() reserves the name and the
  // four-byte zero count makes the new store valid to PreferencesSim. No
  // existing path is truncated or removed here.
  const std::filesystem::path directory = ".pio";
  std::error_code directoryError;
  std::filesystem::create_directories(directory, directoryError);
  if (directoryError) {
    std::cerr << "simulator failed to create preference directory: " << directoryError.message()
              << '\n';
    std::exit(1);
  }
  std::string pathTemplate = (directory
                              / ("furble-sim-preferences-" + scenarioName + "-"
                                 + std::to_string(getpid()) + "-XXXXXX.bin"))
                                 .string();
  std::vector<char> writablePath(pathTemplate.begin(), pathTemplate.end());
  writablePath.push_back('\0');
  const int descriptor = mkstemps(writablePath.data(), 4);
  if (descriptor < 0) {
    std::cerr << "simulator failed to create preference store: " << std::strerror(errno) << '\n';
    std::exit(1);
  }
  const uint32_t emptyStore = 0;
  const ssize_t written = ::write(descriptor, &emptyStore, sizeof(emptyStore));
  const int closeResult = ::close(descriptor);
  if (written != static_cast<ssize_t>(sizeof(emptyStore)) || closeResult != 0) {
    std::remove(writablePath.data());
    std::cerr << "simulator failed to initialize preference store\n";
    std::exit(1);
  }
  generatedPreferencesPath = writablePath.data();
  generatedPreferencesOwned = true;
  const std::string markerPath = generatedPreferencesPath + ".generated";
  {
    std::ofstream marker(markerPath, std::ios::trunc);
    marker << getpid() << '\n';
    if (!marker) {
      std::remove(generatedPreferencesPath.c_str());
      std::remove(markerPath.c_str());
      std::cerr << "simulator failed to create the preference ownership marker\n";
      std::exit(1);
    }
  }
  const std::string generatedMarker = generatedPreferencesPath + "|" + std::to_string(getpid());
  if (setenv("FURBLE_SIM_PREFS", generatedPreferencesPath.c_str(), 1) != 0
      || setenv(GENERATED_PREFS_ENV, generatedMarker.c_str(), 1) != 0) {
    std::remove(generatedPreferencesPath.c_str());
    std::remove(markerPath.c_str());
    std::cerr << "simulator failed to set FURBLE_SIM_PREFS: " << std::strerror(errno) << '\n';
    std::exit(1);
  }
  const char *preserve = std::getenv("FURBLE_SIM_PRESERVE_PREFS");
  generatedPreferencesOwned = preserve == nullptr || preserve[0] == '\0' || preserve[0] == '0';
}

void removePreferences(void) {
  // Scratch state, not an artifact worth keeping. A reboot still needs it, so
  // this only runs once the process is really finished with the device.
  if (interactiveRun() || restartPending.load() || !generatedPreferencesOwned
      || generatedPreferencesPath.empty()) {
    return;
  }
  std::remove(generatedPreferencesPath.c_str());
  std::remove((generatedPreferencesPath + ".generated").c_str());
  // The modelled RTC chip writes its register file beside the store
  // (hardware_model.cpp rtcSidecarPath()). It is scratch state too, and
  // leaving it behind would outlive the run that created it.
  std::remove((generatedPreferencesPath + ".rtc").c_str());
  // The modelled OTA slot record is flash state too (hardware_model.cpp
  // otaSidecarPath()), and it belongs to the run that wrote it.
  std::remove((generatedPreferencesPath + ".ota").c_str());
  const std::string temporaryPath = generatedPreferencesPath + ".tmp." + std::to_string(getpid());
  std::remove(temporaryPath.c_str());
  crashLogRemovePersisted();
  unsetenv(GENERATED_PREFS_ENV);
}

/**
 * Model profile name to the board identity `Board::profile()` reports.
 *
 * `headless-s3` is a devkit with no M5 board identity in this tree, so it keeps
 * board_unknown and the no-hardware row, exactly as an unrecognized board does
 * on device. `waveshare-s3-eth` is board_M5StampS3, the identity M5Unified
 * detects there and the row #500 gave it (plans/349). The two Core profiles are
 * the 4 MB build and the 16 MB retail part, which report the same board.
 */
m5::board_t boardProfileForName(const std::string &profile) {
  if (profile == "stickc") {
    return m5::board_t::board_M5StickC;
  }
  if (profile == "stickc-plus") {
    return m5::board_t::board_M5StickCPlus;
  }
  if (profile == "stickc-plus2") {
    return m5::board_t::board_M5StickCPlus2;
  }
  if (profile == "sticks3") {
    return m5::board_t::board_M5StickS3;
  }
  if (profile == "core-4mb" || profile == "core-16mb" || profile == "core") {
    return m5::board_t::board_M5Stack;
  }
  if (profile == "core2") {
    return m5::board_t::board_M5StackCore2;
  }
  if (profile == "tough") {
    return m5::board_t::board_M5Tough;
  }
  if (profile == "cores3") {
    return m5::board_t::board_M5StackCoreS3;
  }
  if (profile == "waveshare-s3-eth" || profile == "stamps3") {
    return m5::board_t::board_M5StampS3;
  }
  return m5::board_t::board_unknown;
}

void applyScenarioSettings(void) {
  // The profile row is picked before boot, because Platform::init() and the GPS
  // task read it. A run without the seed keeps the detected board.
  // The board identity is read from the seeds rather than from the model, so
  // this block does not depend on the order the seeds are applied in.
  const auto board = scenarioSettings.find("board");
  const auto profileSeed = scenarioSettings.find("hw_profile");
  if (board != scenarioSettings.end()) {
    // Explicit `seed board` wins over the profile's own identity.
    Sim::setBoardProfile(boardProfileForName(board->second));
  } else if (profileSeed != scenarioSettings.end()) {
    // The seeded `hw_profile` is also the board identity Board::profile()
    // returns. Without this a scenario that seeds a Core, Core2 or Tough
    // profile would still read the SDL panel class's own row, because the
    // simulator compiles one M5GFX panel and the host build reports the board
    // it detected. An unseeded run keeps that detected board.
    Sim::setBoardProfile(boardProfileForName(profileSeed->second));
  }

  saveByte("brightness", Settings::BRIGHTNESS);
  saveByte("inactivity", Settings::INACTIVITY);
  saveByte("display_off", Settings::DISPLAY_OFF);
  saveByte("display_mode", Settings::DISPLAY_MODE);
  saveByte("gps_rate", Settings::GPS_RATE);
  saveByte("gps_constel", Settings::GPS_CONSTEL);
  saveByte("gps_power", Settings::GPS_POWER);
  saveByte("gps_duty", Settings::GPS_DUTY);
  saveByte("gps_hold", Settings::GPS_HOLD);
  saveByte("gps_assist", Settings::GPS_ASSIST);
  saveByte("gps_platform", Settings::GPS_PLATFORM);
  saveByte("gps_gnss", Settings::GPS_GNSS);
  saveByte("gps_psm", Settings::GPS_PSM);
  saveByte("cpu_freq", Settings::CPU_FREQ);
  saveByte("tx_power", Settings::TX_POWER);
  saveByte("scan_mode", Settings::SCAN_MODE);
  saveByte("text_size", Settings::TEXT_SIZE);
  saveByte("auto_off", Settings::AUTO_OFF);
  saveByte("low_batt", Settings::LOW_BATT);
  saveByte("fb_output", Settings::FB_OUTPUT);
  saveByte("hw_motion", Settings::HW_MOTION);
  saveByte("legend", Settings::LEGEND);
  saveByte("timezone", Settings::TIMEZONE);
  const auto heapFreeSeed = scenarioSettings.find("heap_internal_free");
  const auto heapLargestSeed = scenarioSettings.find("heap_internal_largest");
  if (heapFreeSeed != scenarioSettings.end() || heapLargestSeed != scenarioSettings.end()) {
    const size_t freeBytes =
        (heapFreeSeed != scenarioSettings.end()) ? parseUnsigned(heapFreeSeed->second) : heapFree();
    const size_t largestBytes = (heapLargestSeed != scenarioSettings.end())
                                    ? parseUnsigned(heapLargestSeed->second)
                                    : freeBytes;
    if (largestBytes > freeBytes) {
      std::cerr << "Invalid heap_internal_largest: " << largestBytes
                << " exceeds heap_internal_free " << freeBytes << '\n';
      requestExit(2);
      return;
    }
    heapSet(freeBytes, largestBytes);
  }
  if (scenarioSettingIsTrue("wifi_connected")) {
    hwWifiSetConnected(true);
  }
  const auto taskCreateFail = scenarioSettings.find("task_create_fail");
  if (taskCreateFail != scenarioSettings.end()) {
    heapSetTaskCreateFail(taskCreateFail->second);
  }
  // Exact-size allocation failure for either modelled allocator entry point.
  // Applied here, after the pool seeds and the profile, so a rule cannot be
  // consumed by a boot allocation that precedes the scenario's own pressure.
  const auto allocFail = scenarioSettings.find("alloc_fail");
  if (allocFail != scenarioSettings.end()) {
    const alloc_fail_seed_t rule = parseAllocFailSeed(allocFail->second);
    heapSetAllocFailureAfter(rule.bytes, rule.owner.empty() ? nullptr : rule.owner.c_str(),
                             rule.nth - 1, 1);
  }
  if (scenarioSettingIsTrue("companion_enabled")) {
    hwAction("companion-boot");
  }
  const auto hwProfile = scenarioSettings.find("hw_profile");
  if (hwProfile != scenarioSettings.end()) {
    hwSetProfile(hwProfile->second);
  }
  const auto psramMode = scenarioSettings.find("psram_mode");
  if (psramMode != scenarioSettings.end()) {
    hwSetPsramMode(psramMode->second);
  }
  const auto loadSeed = scenarioSettings.find("ip5306_load_ma");
  if (loadSeed != scenarioSettings.end()) {
    hwSetLoadMa(static_cast<int>(parseUnsigned(loadSeed->second)));
  }
  const auto lightWindowSeed = scenarioSettings.find("ip5306_light_load_ms");
  if (lightWindowSeed != scenarioSettings.end()) {
    hwSetLightLoadWindowMs(static_cast<uint32_t>(parseUnsigned(lightWindowSeed->second)));
  }
  const auto sysCtl2Seed = scenarioSettings.find("ip5306_sys_ctl2");
  if (sysCtl2Seed != scenarioSettings.end()) {
    hwSetIp5306SysCtl2(static_cast<uint8_t>(parseUnsigned(sysCtl2Seed->second)));
  }
  // A ready but nearly full external pool. `psram_mode` alone only offers the
  // full 8 MiB module, so without these seeds no scenario can reach a PSRAM
  // allocation that fails while the internal pool is healthy.
  const auto psramFreeSeed = scenarioSettings.find("psram_free");
  const auto psramLargestSeed = scenarioSettings.find("psram_largest");
  if (psramFreeSeed != scenarioSettings.end() || psramLargestSeed != scenarioSettings.end()) {
    // The trim has to outlive boot: a pool a profile seeded is re-seeded from
    // the profile unless psram_mode pinned it explicitly, which would silently
    // undo the trim. Requiring the seed keeps the pair deterministic.
    const std::string mode = heapPsramMode();
    if ((psramMode == scenarioSettings.end()) || (mode != "quad" && mode != "octal")) {
      std::cerr << "psram_free and psram_largest require psram_mode quad or psram_mode octal, not "
                << (psramMode == scenarioSettings.end() ? std::string("a profile") : mode) << '\n';
      requestExit(2);
      return;
    }
    const size_t freeBytes = (psramFreeSeed != scenarioSettings.end())
                                 ? parseUnsigned(psramFreeSeed->second)
                                 : heapPsramFree();
    const size_t largestBytes = (psramLargestSeed != scenarioSettings.end())
                                    ? parseUnsigned(psramLargestSeed->second)
                                    : freeBytes;
    // The modelled part carries an 8 MiB module (hwSetPsramMode). A larger
    // seed would model hardware nobody builds, so it is a load error.
    constexpr size_t PSRAM_MODULE_BYTES = 8u * 1024u * 1024u;
    if (freeBytes > PSRAM_MODULE_BYTES) {
      std::cerr << "Invalid psram_free: " << freeBytes << " exceeds the modelled "
                << PSRAM_MODULE_BYTES << "-byte PSRAM module\n";
      requestExit(2);
      return;
    }
    if (largestBytes > freeBytes) {
      std::cerr << "Invalid psram_largest: " << largestBytes << " exceeds psram_free " << freeBytes
                << '\n';
      requestExit(2);
      return;
    }
    heapSetPsram(mode, freeBytes, largestBytes);
  }
  const auto pmicVariant = scenarioSettings.find("pmic_variant");
  if (pmicVariant != scenarioSettings.end()) {
    hwSetPmicVariant(pmicVariant->second);
  }
  const auto batteryGauge = scenarioSettings.find("battery_gauge");
  if (batteryGauge != scenarioSettings.end()) {
    hwSetBatteryGauge(batteryGauge->second);
  }
  const auto batteryState = scenarioSettings.find("battery_state");
  if (batteryState != scenarioSettings.end()) {
    hwSetBatteryState(batteryState->second);
    simulatedBattery = {static_cast<uint8_t>(hwBatteryPercent()),
                        static_cast<uint16_t>(hwBatteryMillivolts()),
                        static_cast<int16_t>(hwBatteryCurrentMa()), hwBatteryCharging()};
  }
  const auto resetReason = scenarioSettings.find("reset_reason");
  if (resetReason != scenarioSettings.end()) {
    hwSetResetReasonName(resetReason->second);
  }
  const auto taskStackRegion = scenarioSettings.find("task_stack_region");
  if (taskStackRegion != scenarioSettings.end()) {
    heapSetTaskStackRegion(taskStackRegion->second);
  }
  const auto otaBoot = scenarioSettings.find("ota_boot");
  if (otaBoot != scenarioSettings.end()) {
    hwSetOtaBoot(otaBoot->second);
  }
  const auto bootMarker = scenarioSettings.find("boot_defaults_marker");
  if (bootMarker != scenarioSettings.end()) {
    hwSetBootDefaultsMarker(bootMarker->second);
  }
  const auto bootProfile = scenarioSettings.find("boot_profile");
  if (bootProfile != scenarioSettings.end()) {
    hwSetBootProfile(bootProfile->second);
  }
  // The modelled calendar chip. It is configured here, before Platform::init()
  // reads the clock, so TimeKeeper sees the same boot-time sample a board
  // reads from M5.Rtc. A scenario that seeds no model keeps the host clock.
  const auto rtcModel = scenarioSettings.find("rtc_model");
  hwSetRtcModel(rtcModel == scenarioSettings.end() ? "off" : rtcModel->second);
  const auto rtcEpoch = scenarioSettings.find("rtc_epoch");
  if (rtcEpoch != scenarioSettings.end()) {
    hwSetRtcEpoch(parseUnsigned64(rtcEpoch->second, "rtc_epoch"));
  }
  if (scenarioSettingIsTrue("rtc_clock_lost")) {
    hwSetRtcClockLost(true);
  }
  // An installed wall clock, as SNTP or a companion would set one before the
  // scripted run. It goes through the production TimeKeeper, so the modelled
  // running clock and the clock the firmware reads are one value and a board
  // with no RTC chip can start a run with a clock to predict a timed wake
  // from. Placed before the resume fixtures so their wake times use it.
  const auto timeEpoch = scenarioSettings.find("time_epoch");
  if (timeEpoch != scenarioSettings.end()) {
    const uint64_t seconds = parseUnsigned64(timeEpoch->second, "time_epoch");
    if (!TimeKeeper::getInstance().update(TimeSource::NTP, seconds * 1000000ULL, 1000)) {
      std::cerr << "time_epoch was rejected by the wall clock\n";
      std::exit(2);
    }
  }
  if (scenarioSettings.find("psram_memtest") != scenarioSettings.end()) {
    hwSetPsramMemtest(scenarioSettingIsTrue("psram_memtest"));
  }
  const auto wifiFast = scenarioSettings.find("wifi_fast_connect");
  if (wifiFast != scenarioSettings.end()) {
    hwSetWifiFastConnect(wifiFast->second);
  }
  const auto wifiAuth = scenarioSettings.find("wifi_auth");
  if (wifiAuth != scenarioSettings.end()) {
    hwSetWifiAuth(wifiAuth->second);
  }
  const auto mqttOwner = scenarioSettings.find("mqtt_owner_stack");
  const auto mqttWorker = scenarioSettings.find("mqtt_worker_stack");
  if (mqttOwner != scenarioSettings.end() || mqttWorker != scenarioSettings.end()) {
    const size_t owner =
        (mqttOwner != scenarioSettings.end()) ? parseUnsigned(mqttOwner->second) : 10240;
    const size_t worker =
        (mqttWorker != scenarioSettings.end()) ? parseUnsigned(mqttWorker->second) : 4096;
    hwSetMqttStackModel(true, owner, worker, scenarioSettingIsTrue("mqtt_tls"),
                        scenarioSettingIsTrue("mqtt_expect_overflow"));
    hwSetMqttHa(scenarioSettingIsTrue("mqtt_ha"));
    const auto mqttPayload = scenarioSettings.find("mqtt_discovery_payload");
    if (mqttPayload != scenarioSettings.end()) {
      hwSetMqttDiscoveryPayload(parseUnsigned(mqttPayload->second));
    }
    const auto mqttBuffer = scenarioSettings.find("mqtt_buffer");
    if (mqttBuffer != scenarioSettings.end()) {
      hwSetMqttBuffer(parseUnsigned(mqttBuffer->second));
    }
    const auto mainStack = scenarioSettings.find("main_stack");
    const auto mainHighWater = scenarioSettings.find("main_high_water");
    if (mainStack != scenarioSettings.end() || mainHighWater != scenarioSettings.end()) {
      hwSetMqttMainStack(
          mainStack != scenarioSettings.end() ? parseUnsigned(mainStack->second) : 12288,
          mainHighWater != scenarioSettings.end() ? parseUnsigned(mainHighWater->second) : 9268);
    }
  }
  const auto scanTimeout = scenarioSettings.find("scan_timeout");
  if (scanTimeout != scenarioSettings.end()) {
    Settings::save<uint32_t>(Settings::SCAN_TIMEOUT, parseUnsigned(scanTimeout->second));
  }
  saveBoolean("auto_off_charging", Settings::AUTO_OFF_CHARGING);
  saveBoolean("gps", Settings::GPS);
  saveBoolean("gps_nmea", Settings::GPS_NMEA);
  saveBoolean("gps_extrap", Settings::GPS_EXTRAP);
  saveBoolean("gps_ana", Settings::GPS_ANA);
  saveBoolean("sd_gpx", Settings::SD_GPX);
  saveBoolean("fauxny", Settings::FAUXNY);
  saveBoolean("autoconnect", Settings::AUTOCONNECT);
  saveBoolean("reconnect", Settings::RECONNECT);
  saveBoolean("recon_backoff", Settings::RECON_BACKOFF);
  saveBoolean("sleep_conn", Settings::SLEEP_CONN);
  saveBoolean("ivl_sleep", Settings::IVL_SLEEP);
  saveBoolean("boot_splash", Settings::BOOT_SPLASH);
#if defined(FURBLE_M5STICKS3)
  saveBoolean("watchdog", Settings::WATCHDOG);
#endif

  const auto batteryLevel = scenarioSettings.find("battery_level");
  const auto batteryVoltageSetting = scenarioSettings.find("battery_voltage");
  const auto batteryCurrent = scenarioSettings.find("battery_current");
  const auto batteryCharging = scenarioSettings.find("battery_charging");
  if (batteryLevel != scenarioSettings.end() || batteryVoltageSetting != scenarioSettings.end()
      || batteryCurrent != scenarioSettings.end() || batteryCharging != scenarioSettings.end()) {
    battery_reading_t reading = simulatedBattery;
    if (batteryLevel != scenarioSettings.end()) {
      const uint32_t level = parseUnsigned(batteryLevel->second);
      if (level > 100) {
        std::cerr << "Invalid battery_level: " << batteryLevel->second << '\n';
        requestExit(2);
        return;
      }
      reading.level = static_cast<uint8_t>(level);
    }
    if (batteryVoltageSetting != scenarioSettings.end()) {
      reading.voltage = batteryVoltage(batteryVoltageSetting->second);
    }
    if (batteryCurrent != scenarioSettings.end()) {
      reading.current = parseSigned(batteryCurrent->second, "battery_current");
    }
    if (batteryCharging != scenarioSettings.end()) {
      const std::string &value = batteryCharging->second;
      if (value != "0" && value != "1" && value != "true" && value != "false" && value != "yes"
          && value != "no" && value != "on" && value != "off") {
        std::cerr << "Invalid battery_charging: " << value << '\n';
        requestExit(2);
        return;
      }
      reading.charging = parseBool(value);
    }
    simulatedBattery = reading;
  }

  const auto uartMode = scenarioSettings.find("gps_uart_mode");
  if (uartMode != scenarioSettings.end()) {
    furble_sim_uart_set_mode(uartMode->second.c_str());
  }
  const auto uartInstall = scenarioSettings.find("gps_uart_install");
  furble_sim_uart_set_install_failure(uartInstall != scenarioSettings.end()
                                      && uartInstall->second == "fail");
  const auto threshold = scenarioSettings.find("ivl_sleep_thr");
  if (threshold != scenarioSettings.end()) {
    Settings::save<uint32_t>(Settings::IVL_SLEEP_THR, parseUnsigned(threshold->second));
  }
  furble_sim_uart_set_stationary(scenarioSettingIsTrue("gps_stationary"));

  const auto gpsBaud = scenarioSettings.find("gps_baud");
  if (gpsBaud != scenarioSettings.end()) {
    const std::string &value = gpsBaud->second;
    const uint32_t baud = (value == "auto") ? 0 : parseUnsigned(value);
    Settings::save<Settings::GPS_BAUD>(baud);
  }
  const auto receiver = scenarioSettings.find("gps_receiver");
  if (receiver != scenarioSettings.end()) {
    const std::string &value = receiver->second;
    if (value == "none") {
      furble_sim_uart_set_receiver(0, false);
    } else if (value == "any") {
      furble_sim_uart_set_receiver(0, true);
    } else {
      furble_sim_uart_set_receiver(parseUnsigned(value), true);
    }
  }
  const auto satFixture = scenarioSettings.find("gps_sats");
  if (satFixture != scenarioSettings.end()) {
    furble_sim_uart_set_satellite_fixture(satFixture->second.c_str());
  }
  const auto fixDate = scenarioSettings.find("gps_fix_date");
  if (fixDate != scenarioSettings.end()) {
    furble_sim_uart_set_fix_date(fixDate->second.c_str());
  }
  const auto fixChunk = scenarioSettings.find("gps_uart_chunk");
  if (fixChunk != scenarioSettings.end()) {
    furble_sim_uart_set_fix_chunk(parseUnsigned(fixChunk->second));
  }
  furble_sim_uart_set_noise(scenarioSettingIsTrue("gps_uart_noise"));
  hwSetRailFixed(scenarioSettingIsTrue("gps_rail_fixed"));
  hwSetRailRefused(scenarioSettingIsTrue("gps_rail_refused"));
  hwSetPwrCfgStale(scenarioSettingIsTrue("pmic_pwr_cfg_stale"));
  const auto railSupply = scenarioSettings.find("rail_supply");
  if (railSupply != scenarioSettings.end()) {
    hwSetRailSupply(railSupply->second);
  }
  const auto irBurst = scenarioSettings.find("ir_burst_ms");
  if (irBurst != scenarioSettings.end()) {
    hwSetIrBurstMs(parseUnsigned(irBurst->second));
  }
  furble_sim_uart_set_text_variant(
      scenarioSettingIsTrue("gps_quectel_no_fix_rate"),
      scenarioSettingIsTrue("gps_quectel_no_search_mode"),
      scenarioSettingIsTrue("gps_quectel_lc76g"), scenarioSettingIsTrue("gps_unicore_no_flash"),
      scenarioSettingIsTrue("gps_unicore_silent"), scenarioSettingIsTrue("gps_quectel_qzss_stuck"),
      scenarioSettingIsTrue("gps_unicore_save_drops_sys"));
  const auto model = scenarioSettings.find("gps_model");
  if (model != scenarioSettings.end()) {
    const auto unknown = scenarioSettings.find("gps_m10_unknown_key");
    furble_sim_uart_set_model(
        model->second.c_str(), scenarioSettingIsTrue("gps_m10_backup"),
        scenarioSettingIsTrue("gps_m10_flash"), scenarioSettingIsTrue("gps_m10_hot"),
        (unknown == scenarioSettings.end())
            ? 0
            : static_cast<uint32_t>(std::strtoul(unknown->second.c_str(), nullptr, 16)),
        scenarioSettingIsTrue("gps_m10_unresolved"));
  }
  saveBoolean("gps_motion", Settings::GPS_MOTION);
  saveBoolean("imu", Settings::IMU);
  saveBoolean("imu_trigger", Settings::IMU_TRIG);
  saveByte("imu_wake", Settings::IMU_WAKE);
  // Keep the host sensor surface in step with the setting used to construct
  // the UI. The SDL platform cannot initialize a physical IMU, so the shared
  // seam owns the enabled state for both page visibility and sensor reads.
  bool imu_sensor = scenarioSettingIsTrue("imu");
  const auto imu_sensor_setting = scenarioSettings.find("imu_sensor");
  if (imu_sensor_setting != scenarioSettings.end()) {
    imu_sensor = parseBool(imu_sensor_setting->second);
  }
  imuSetEnabled(imu_sensor);
  // Which motion engine the modelled board carries. Default none, so a scenario
  // that does not ask for a chip exercises the software fallback.
  imu_chip_t chip = imu_chip_t::NONE;
  const auto chip_setting = scenarioSettings.find("imu_chip");
  if (chip_setting != scenarioSettings.end()) {
    chip = (chip_setting->second == "bmi270")    ? imu_chip_t::BMI270
           : (chip_setting->second == "mpu6886") ? imu_chip_t::MPU6886
                                                 : imu_chip_t::NONE;
  }
  imuSetChip(chip);

  interval_t interval = Settings::load<Settings::INTERVAL>();
  bool interval_changed = false;
  const auto set_interval = [&](const char *name, SpinValue::nvs_t &value, SpinValue::unit_t unit) {
    const auto found = scenarioSettings.find(name);
    if (found != scenarioSettings.end()) {
      value = {static_cast<uint16_t>(parseUnsigned(found->second)), unit};
      interval_changed = true;
    }
  };
  set_interval("interval_count", interval.count, SpinValue::UNIT_NIL);
  set_interval("interval_delay", interval.delay, SpinValue::UNIT_SEC);
  set_interval("interval_shutter", interval.shutter, SpinValue::UNIT_MS);
  set_interval("interval_wait", interval.wait, SpinValue::UNIT_SEC);
  if (interval_changed) {
    Settings::save<Settings::INTERVAL>(interval);
  }

  const auto bulb_duration = scenarioSettings.find("bulb_duration");
  if (bulb_duration != scenarioSettings.end()) {
    Settings::save<Settings::BULB>(SpinValue::nvs_t {
        static_cast<uint16_t>(parseUnsigned(bulb_duration->second)), SpinValue::UNIT_SEC});
  }

  // These fixtures deliberately use the production NVS key and packed record
  // layout. They let the real Intervalometer::loadResume validation run on a
  // fresh UI construction, including invalid metadata and stale wake times.
  const auto fixture = scenarioSettings.find("resume_fixture");
  if (fixture != scenarioSettings.end()) {
    SimResumeState state = {};
    state.magic = kResumeMagic;
    state.version = kResumeVersion;
    state.length = sizeof(state);
    state.count = 1;
    state.target = 2;
    state.camera_id = 1;
    state.interval = interval;
    state.wake_time = std::time(nullptr);
    if (fixture->second == "stale") {
      state.wake_time -= 7200;
    } else if (fixture->second == "invalid") {
      state.magic ^= 1;
    } else if (fixture->second == "completed") {
      state.count = state.target;
    } else if (fixture->second == "outofrange") {
      state.count = state.target + 1;
    } else if (fixture->second == "mismatched") {
      state.target = state.interval.count.value + 1;
    } else if (fixture->second == "early") {
      // Leave enough wall-clock headroom for the virtual connection gate. The
      // resume timer itself runs on virtual time, so a short wall deadline
      // would make this regression depend on host scheduling latency.
      state.wake_time += 30;
    } else if (fixture->second == "future") {
      // A minute ahead: beyond RESUME_WAKE_MARGIN_S, inside the acceptance
      // window, and far enough that a trusted resume is still waiting after
      // the connection gate has consumed its virtual time.
      state.wake_time += 60;
    } else if (fixture->second == "late") {
      state.wake_time -= 5;
    } else if (fixture->second == "wrong_camera") {
      state.camera_id = 254;
    } else if (fixture->second == "second_camera") {
      state.camera_id = 2;
    }

    Preferences prefs;
    prefs.begin(FURBLE_STR, false);
    prefs.put("ivl_resume", &state, sizeof(state));
    prefs.end();
  }

  if (scenarioSettingIsTrue("timed_wake")) {
    Preferences prefs;
    prefs.begin(FURBLE_STR, false);
    prefs.put<bool>("sim_timed_wake", true);
    prefs.end();
  }
}

bool scenarioSettingIsTrue(const char *name) {
  if (name == nullptr) {
    return false;
  }
  const auto found = scenarioSettings.find(name);
  return found != scenarioSettings.end() && parseBool(found->second);
}

std::string scenarioSetting(const char *name, const char *fallback) {
  if (name == nullptr) {
    return fallback == nullptr ? std::string() : std::string(fallback);
  }
  const auto found = scenarioSettings.find(name);
  if (found == scenarioSettings.end()) {
    return fallback == nullptr ? std::string() : std::string(fallback);
  }
  return found->second;
}

void registerUI(UI *ui) {
  scenarioUi = ui;
}

battery_reading_t batteryReading(void) {
  return simulatedBattery;
}

void notePowerOff(void) {
  simulatedPowerOff = true;
}

void configure(int argc, char **argv) {
  requestedExit.store(-1);
  if (configured) {
    return;
  }
  configured = true;

  // Keep the exact invocation so a `restart` step can re-execute it.
  savedArguments.assign(argv, argv + argc);

  if (const char *restarted = std::getenv(RESTART_BOOT_ENV); restarted != nullptr) {
    if (std::strcmp(restarted, "1") != 0 || unsetenv(RESTART_BOOT_ENV) != 0) {
      std::cerr << "Invalid " << RESTART_BOOT_ENV << '\n';
      std::exit(2);
    }
    resumedBoot = true;
  }

  std::string script;
  bool rig = false;
  uint16_t rigPort = 6737;
  bool ignoreUuidMismatch = false;
  bool dropNotify = false;
  uint32_t delayMs = 0;
  bool fuzz = false;
  uint64_t fuzzSeed = 1;
  uint32_t fuzzSteps = 500;
  bool fuzzVerbose = false;
  bool fuzzRequested = false;
  bool seedOptionProvided = false;
  bool stepsOptionProvided = false;
  bool scriptOptionProvided = false;
  bool fuzzOptionProvided = false;
  bool fuzzVerboseProvided = false;
  bool helpRequested = false;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    const auto optionValue = [&](const char *option) {
      if (i + 1 >= argc || argv[i + 1][0] == '-') {
        std::cerr << option << " requires a value\n";
        std::exit(2);
      }
      return std::string(argv[++i]);
    };
    if (argument == "--script") {
      if (scriptOptionProvided) {
        std::cerr << "Duplicate --script option\n";
        std::exit(2);
      }
      scriptOptionProvided = true;
      script = optionValue("--script");
      if (script.empty()) {
        std::cerr << "--script requires a non-empty path\n";
        std::exit(2);
      }
    } else if (argument == "--fuzz") {
      if (fuzzOptionProvided) {
        std::cerr << "Duplicate --fuzz option\n";
        std::exit(2);
      }
      fuzzOptionProvided = true;
      fuzz = true;
      fuzzRequested = true;
    } else if (argument == "--seed") {
      if (seedOptionProvided) {
        std::cerr << "Duplicate --seed option\n";
        std::exit(2);
      }
      fuzz = true;
      fuzzRequested = true;
      seedOptionProvided = true;
      fuzzSeed = parseUnsigned64(optionValue("--seed"), "--seed");
    } else if (argument == "--fuzz-steps") {
      if (stepsOptionProvided) {
        std::cerr << "Duplicate --fuzz-steps option\n";
        std::exit(2);
      }
      fuzz = true;
      fuzzRequested = true;
      stepsOptionProvided = true;
      const uint64_t steps = parseUnsigned64(optionValue("--fuzz-steps"), "--fuzz-steps");
      if (steps == 0 || steps > std::numeric_limits<uint32_t>::max()) {
        std::cerr << "Invalid --fuzz-steps: " << steps << '\n';
        std::exit(2);
      }
      fuzzSteps = static_cast<uint32_t>(steps);
    } else if (argument == "--fuzz-verbose") {
      if (fuzzVerboseProvided) {
        std::cerr << "Duplicate --fuzz-verbose option\n";
        std::exit(2);
      }
      fuzzVerboseProvided = true;
      fuzzVerbose = true;
      fuzz = true;
      fuzzRequested = true;
    } else if (argument == "--capture-dir" || argument == "--out") {
      captureDirectory = optionValue(argument.c_str());
    } else if (argument == "--report-dir") {
      reportDirectory = optionValue("--report-dir");
    } else if (argument == "--rig") {
      rig = true;
    } else if (argument == "--rig-port") {
      const uint32_t port = parseUnsigned(optionValue("--rig-port"), "--rig-port", 65535);
      if (port == 0) {
        std::cerr << "Invalid --rig-port: 0\n";
        std::exit(2);
      }
      rigPort = static_cast<uint16_t>(port);
    } else if (argument == "--ignore-uuid-mismatch") {
      ignoreUuidMismatch = true;
    } else if (argument == "--drop-notify") {
      dropNotify = true;
    } else if (argument == "--delay-ms") {
      delayMs = parseUnsigned(optionValue("--delay-ms"), "--delay-ms",
                              std::numeric_limits<uint32_t>::max());
    } else if (argument == "--help") {
      helpRequested = true;
    } else {
      std::cerr << "Unknown simulator option: " << argument << '\n';
      std::exit(2);
    }
  }

  // Environment fallbacks let CI drive the fuzzer without argv edits. Explicit
  // command-line values are authoritative, including when a wrapper leaves
  // the corresponding fallback variable exported.
  if (const char *env = std::getenv("FURBLE_FUZZ_SEED"); env != nullptr) {
    if (!seedOptionProvided) {
      if (env[0] == '\0') {
        std::cerr << "FURBLE_FUZZ_SEED must not be empty\n";
        std::exit(2);
      }
      fuzz = true;
      fuzzRequested = true;
      fuzzSeed = parseUnsigned64(env, "FURBLE_FUZZ_SEED");
    }
  }
  if (const char *env = std::getenv("FURBLE_FUZZ_STEPS"); env != nullptr) {
    if (!stepsOptionProvided) {
      if (env[0] == '\0') {
        std::cerr << "FURBLE_FUZZ_STEPS must not be empty\n";
        std::exit(2);
      }
      fuzz = true;
      fuzzRequested = true;
      const uint64_t steps = parseUnsigned64(env, "FURBLE_FUZZ_STEPS");
      if (steps == 0 || steps > std::numeric_limits<uint32_t>::max()) {
        std::cerr << "Invalid FURBLE_FUZZ_STEPS: " << env << '\n';
        std::exit(2);
      }
      fuzzSteps = static_cast<uint32_t>(steps);
    }
  }

  if (!script.empty() && fuzzRequested) {
    std::cerr << "--script cannot be combined with fuzz options or FURBLE_FUZZ_*\n";
    std::exit(2);
  }

  if (helpRequested) {
    std::cout << "furble-sim [--script FILE] [--out DIR] [--report-dir DIR] [--rig] "
                 "[--rig-port PORT] [--ignore-uuid-mismatch] [--drop-notify] [--delay-ms MS] "
                 "[--fuzz] [--seed N] [--fuzz-steps N] [--fuzz-verbose]\n";
    std::exit(0);
  }

  rigConfigure(rig, rigPort, ignoreUuidMismatch, dropNotify, delayMs);
  scriptProvided = scriptOptionProvided;

  if (fuzz) {
    scenarioName = "fuzz";
    fuzzConfigure(fuzzSeed, fuzzSteps, fuzzVerbose);
    resumedBoot = resumedBoot || fuzzResumedBoot();
    setInteractivePacing(false);
    return;
  }

  if (!script.empty()) {
    scenarioName = std::filesystem::path(script).stem().string();
    readScript(script);
    const auto clock = scenarioSettings.find("clock_ms");
    if (clock != scenarioSettings.end()) {
      setClockMillis(parseUnsigned(clock->second));
    }

    // A resumed boot continues the scenario after its `restart` step. Seeds
    // were reparsed above and are reapplied at this boot, exactly as boot-time
    // configuration is; everything else restarts from scratch.
    if (const char *resume = std::getenv(RESTART_STEP_ENV);
        resume != nullptr && resume[0] != '\0') {
      const uint32_t index = parseUnsigned(resume);
      // A value at or past the end would park the driver on no step at all.
      if (index == 0 || index >= steps.size()) {
        std::cerr << "Invalid " << RESTART_STEP_ENV << ": " << resume << '\n';
        std::exit(2);
      }
      stepIndex = index;
      resumedBoot = true;
      // Consume it. A leftover export in the caller's environment would make
      // every later scenario resume mid-script against a preserved store, so
      // the variable lives exactly one boot and a `restart` step sets it again.
      if (unsetenv(RESTART_STEP_ENV) != 0) {
        std::cerr << "simulator failed to clear " << RESTART_STEP_ENV << ": "
                  << std::strerror(errno) << '\n';
        std::exit(2);
      }
    }
  }
  setInteractivePacing(interactiveRun());
}

bool resumedDeviceBoot(void) {
  return resumedBoot;
}

void setBackTarget(Furble::UI *ui) {
  backTarget = ui;
}

void startProfiler(void) {
  const bool reporting_enabled = std::any_of(
      steps.begin(), steps.end(), [](const Step &step) { return step.type == StepType::REPORT; });
  profilerBegin(scenarioName.c_str(), reporting_enabled);
}

// One period of the UI's one-second housekeeping timers.
constexpr uint32_t COUNT_SETTLE_MS = 1000;

void driverTick(void) {
  // The seeded heap pair was measured from the console of an idle, booted
  // device: after the production boot timeline's first frame, after the boot
  // focus transitions released their style copies, and after the one-second
  // UI timers had run once and sized their labels and layouts. From there
  // every device allocation is charged. This thread is the firmware UI task.
  static bool countingStarted = false;
  static bool firstFrameSeen = false;
  static uint32_t firstFrameAt = 0;
  if (!firstFrameSeen && BootTimeline::recorded(BootTimeline::UI_FIRST_FRAME)) {
    firstFrameSeen = true;
    firstFrameAt = clockMillis();
  }
  if (!countingStarted && firstFrameSeen && clockMillis() - firstFrameAt >= COUNT_SETTLE_MS
      && lv_anim_count_running() == 0) {
    countingStarted = true;
    heapMarkDeviceThread("main");
    heapCountingActivate();
  }
  // The scenario driver is host work. Only the steps that call straight into
  // a firmware handler re-enter device counting below.
  const HostAllocScope hostScope;

  // Test-only fault injection for the runSimulator SchedulerStopped fail-fast
  // path. This executes from UI::task after its LVGL mutex is held and exits on
  // the first tick, so it does not alter normal scenarios.
  static const bool stopSchedulerForTest = []() {
    const char *value = std::getenv("FURBLE_SIM_TEST_SCHEDULER_STOP");
    return value != nullptr && std::strcmp(value, "1") == 0;
  }();
  static bool stopSchedulerTriggered = false;
  if (stopSchedulerForTest && !stopSchedulerTriggered) {
    stopSchedulerTriggered = true;
    schedulerStop();
    throw SchedulerStopped {};
  }

  // Keep the continuous liveness check ahead of the fuzzer's phase dispatcher.
  // A fuzz settle or finish phase must not create a blind spot for a sustained
  // false-connected presentation.
  checkLivenessInvariant();

  // Keep the panel active while the on-screen control window exists so an idle
  // interactive session does not dim or sleep between clicks. Interactive runs
  // pace vTaskDelay with wall time, while scenario and fuzz runs never create
  // the window and still exercise the real inactivity path.
  if (interactiveRun() && uiButtonsActive()) {
    if (lv_display_t *display = lv_display_get_default(); display != nullptr) {
      lv_display_trigger_activity(display);
    }
  }

  if (fuzzActive()) {
    // fuzzTick keeps its bookkeeping on the host heap and re-enters device
    // counting only around the firmware dispatch.
    fuzzTick(scenarioUi);
    return;
  }

  if (stepIndex >= steps.size()) {
    return;
  }

  const uint32_t now = clockMillis();
  if (pressedKey != SDLK_UNKNOWN) {
    if (!clockDeadlineReached(now, releaseAt)) {
      return;
    }
    pushKey(pressedKey, false);
    pressedKey = SDLK_UNKNOWN;
    ++stepIndex;
    return;
  }
  Step &step = steps[stepIndex];
  // UI restart callbacks run while a scripted step is being dispatched. Record
  // the continuation before the callback can request the reboot. This covers
  // synchronous `btn` injection and a keyboard press whose release advances
  // stepIndex on a later driver tick.
  restartStepIndex = stepIndex + 1;
  // Name this line in the crash report if the step faults (issue 283). The
  // steps vector is fixed after parsing, so the pointer stays valid.
  watchdogScenarioStep(step.source.c_str());
  // Self test for that reporter. Faulting deliberately at a chosen step is the
  // only way to prove the handler names the right line, and there is no other
  // way to produce a SIGSEGV on demand. Read once: this runs every tick.
  static const int64_t crashAtStep = []() {
    const char *step = std::getenv("FURBLE_SIM_CRASH_STEP");
    return step == nullptr || step[0] == '\0' ? int64_t {-1}
                                              : static_cast<int64_t>(parseUnsigned(step));
  }();
  if (crashAtStep >= 0 && static_cast<size_t>(crashAtStep) == stepIndex) {
    std::raise(SIGSEGV);
  }
  switch (step.type) {
    case StepType::WAIT:
      if (!waiting) {
        waitUntil = now + step.milliseconds;
        waiting = true;
      } else if (clockDeadlineReached(now, waitUntil)) {
        // Give joinable production tasks one final host scheduling quantum
        // after virtual time reaches the deadline. Without this handoff a
        // GPS retry deadline can be observed by the UI before serviceCycle()
        // gets to run, making boundary assertions race the worker.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        waiting = false;
        ++stepIndex;
      }
      break;

    case StepType::STALL:
      // Advance scenario time without returning to Platform::update. This
      // models a wedged UI task, so the virtual PM1 watchdog cannot be fed.
      advanceClock(step.milliseconds);
      // The UI loop resumes once to process the next assertion. Prevent that
      // bookkeeping cycle from feeding the retained PMIC: on hardware the
      // watchdog would have expired asynchronously during the stall.
      suppressNextWatchdogFeed();
      ++stepIndex;
      break;

    case StepType::KEY:
      pushKey(step.key, true);
      pressedKey = step.key;
      releaseAt = now + 80;
      break;

    case StepType::BTN:
      // Route the press through the UI so it runs the board's real button->nav
      // path (the same handlers furble uses on hardware), not the SDL panel's
      // emulated GPIOs, which do not reach the UI in a headless run.
      if (scenarioUi == nullptr) {
        std::cerr << "Scenario button ran before the UI was ready: " << step.name << '\n';
        requestExit(1);
        return;
      }
      if (const DeviceAllocScope deviceScope;
          !scenarioUi->simPressButton(step.name.c_str(), step.hold)) {
        std::cerr << "Simulator button not available on this board: " << step.name << '\n';
        requestExit(1);
        return;
      }
      ++stepIndex;
      break;

    case StepType::BTN_HOLD:
      if (scenarioUi == nullptr) {
        std::cerr << "Scenario button hold ran before the UI was ready: " << step.name << '\n';
        requestExit(1);
        return;
      }
      if (const DeviceAllocScope deviceScope;
          !scenarioUi->simHoldButton(step.name.c_str(), step.milliseconds)) {
        std::cerr << "Simulator button not available on this board: " << step.name << '\n';
        requestExit(1);
        return;
      }
      ++stepIndex;
      break;

    case StepType::CAPTURE:
      if (!captureFrame(capturePath(step.name))) {
        std::cerr << "Could not capture simulator frame: " << step.name << '\n';
        requestExit(1);
        return;
      }
      std::cout << "Captured " << capturePath(step.name) << '\n';
      ++stepIndex;
      break;

    case StepType::UART_DUMP:
      // Print every captured GPS UART command, assertable by the caller.
      for (const auto &payload : furble_sim_uart_take_writes()) {
        std::string line = payload;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
          line.pop_back();
        }
        std::cout << "uart-tx " << line << '\n';
      }
      ++stepIndex;
      break;

    case StepType::UART_MODE:
      furble_sim_uart_set_mode(step.name.c_str());
      ++stepIndex;
      break;

    case StepType::UART_EVENT:
      furble_sim_uart_inject_event(step.name.c_str());
      ++stepIndex;
      break;

    case StepType::GPS_RESTART:
    {
      const DeviceAllocScope deviceScope;
      Furble::GPS::getInstance().restart(step.name == "hot" ? 0 : step.name == "warm" ? 1 : 2);
      ++stepIndex;
      break;
    }

    case StepType::GPS_RECEIVER:
      if (step.name == "none") {
        furble_sim_uart_set_receiver(0, false);
      } else if (step.name == "any") {
        furble_sim_uart_set_receiver(0, true);
      } else {
        furble_sim_uart_set_receiver(parseUnsigned(step.name), true);
      }
      ++stepIndex;
      break;

    case StepType::GPS_MONHW:
    {
      furble_sim_uart_set_monhw_short(step.name == "short");
      const DeviceAllocScope deviceScope;
      Furble::GPS::getInstance().pollMonHw();
      ++stepIndex;
      break;
    }

    case StepType::GPS_SATS:
      furble_sim_uart_set_satellite_fixture(step.name.c_str());
      ++stepIndex;
      break;

    case StepType::GPS_FIX_DATE:
      furble_sim_uart_set_fix_date(step.name.c_str());
      ++stepIndex;
      break;

    case StepType::GPS_EPH_CORRUPT:
    {
      // Flip one payload byte of the last stored frame. The record layout stays
      // private to the GPS driver. Corrupting the last frame rather than the
      // first is deliberate: a reload that stopped at the first bad frame
      // instead of refusing the whole blob would still replay the good ones,
      // and that is the difference this has to be able to see.
      Preferences prefs;
      if (prefs.begin(FURBLE_STR, false) && prefs.isKey("gps_eph")) {
        std::vector<uint8_t> blob(prefs.getBytesLength("gps_eph"));
        if (!blob.empty() && (prefs.get("gps_eph", blob.data(), blob.size()) == blob.size())) {
          blob[blob.size() - 8] ^= 0xff;
          prefs.put("gps_eph", blob.data(), blob.size());
        }
        prefs.end();
      }
      ++stepIndex;
      break;
    }

    case StepType::HOME:
      if (const DeviceAllocScope deviceScope;
          backTarget == nullptr || !backTarget->simulatorHome()) {
        std::cerr << "Could not navigate home in simulator\n";
        requestExit(1);
        return;
      }
      ++stepIndex;
      break;

    case StepType::BACK:
      if (const DeviceAllocScope deviceScope;
          backTarget == nullptr || !backTarget->simulatorBack()) {
        std::cerr << "Could not navigate back in simulator\n";
        requestExit(1);
        return;
      }
      ++stepIndex;
      break;

    case StepType::REPORT:
    {
      const std::filesystem::path path = reportPath(step.name);
      const std::string reportName = path.stem().string();
      profilerWriteReport(path.string().c_str(), reportName.c_str());
      profilerResetWindow();
      std::cout << "Reported " << path.string() << '\n';
      ++stepIndex;
      break;
    }

    case StepType::RESTART:
    {
      // Simulated reboot. In-process teardown cannot model it honestly: the UI,
      // LVGL, and every singleton would survive, so the scenario would prove
      // nothing about what really crosses flash. Re-executing the binary wipes
      // all RAM state exactly as esp_restart() does while the preferences file
      // persists exactly as flash does, and the resumed process parses the same
      // script and continues at the step after this one.
      //
      // The re-exec itself happens in main(), after the plan 158 shutdown has
      // stopped and joined every simulator task and closed the panel. Execing
      // from here would tear the process image out from under running tasks,
      // which is a crash, not a reboot.
      const size_t next = stepIndex + 1;
      restartStepIndex = next;
      std::cout << "restart: rebooting simulator, resuming at step " << next << '\n';
      std::cout.flush();
      // Advance past this step so a tick racing the shutdown cannot run it
      // twice. The resumed process takes its index from the environment.
      ++stepIndex;
      requestRestart();
      return;
    }

    case StepType::ACTION:
    {
      if (scenarioUi == nullptr) {
        std::cerr << "Scenario action ran before the UI was ready: " << step.name << '\n';
        requestExit(1);
        return;
      }
      UI::sim_action_result_t result = UI::sim_action_result_t::INVALID;
      if (step.action.kind == scenario_action_kind_t::BATTERY) {
        simulatedBattery = {step.action.batteryLevel, step.action.batteryVoltage,
                            step.action.batteryCurrent, step.action.batteryCharging};
        result = UI::sim_action_result_t::APPLIED;
      } else if (bool applied = false; applyTransportFaultAction(step.action, &applied)) {
        result =
            applied ? UI::sim_action_result_t::APPLIED : UI::sim_action_result_t::VALID_NO_EFFECT;
      } else {
        const DeviceAllocScope deviceScope;
        result = scenarioUi->simScenarioAction(step.action);
      }
      if (!expectedSimActionResult(step.action, result)) {
        std::cerr << "Simulator action '" << step.name << "' returned "
                  << simActionResultName(result) << ", expected "
                  << (step.action.expectation == scenario_action_expectation_t::APPLIED ? "APPLIED"
                      : step.action.expectation == scenario_action_expectation_t::VALID_NO_EFFECT
                          ? "VALID_NO_EFFECT"
                          : "UNAVAILABLE")
                  << '\n';
        requestExit(result == UI::sim_action_result_t::INVALID ? 2 : 1);
        return;
      }
      ++stepIndex;
      break;
    }

    case StepType::ASSERT:
    {
      const std::string actual = queryValue(step.name);
      if (actual != step.expected) {
        std::cerr << "ASSERT FAILED: " << step.name << " expected '" << step.expected << "' got '"
                  << actual << "'\n";
        std::cout.flush();
        requestExit(1);
        return;
      }
      std::cout << "assert ok: " << step.name << " = " << actual << '\n';
      ++stepIndex;
      break;
    }

    case StepType::ASSERT_EVENTUALLY:
    {
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(step.timeoutMilliseconds);
      std::string actual;
      for (;;) {
        actual = queryValue(step.name);
        if (actual == step.expected) {
          std::cout << "assert-eventually ok: " << step.name << " = " << actual << '\n';
          ++stepIndex;
          break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          std::cerr << "ASSERT-EVENTUALLY FAILED: " << step.name << " expected '" << step.expected
                    << "' got '" << actual << "' after " << step.timeoutMilliseconds << " ms\n";
          std::cout.flush();
          requestExit(1);
          return;
        }
        // This is a host-side observation wait. It leaves the UI task blocked
        // while allowing background simulator tasks to process the state that
        // the preceding virtual-time steps made due.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      break;
    }

    case StepType::ASSERT_EVENTUALLY_VIRTUAL:
    {
      if (!waiting) {
        waitUntil = now + step.timeoutMilliseconds;
        waiting = true;
      }

      const std::string actual = queryValue(step.name);
      if (actual == step.expected) {
        std::cout << "assert-eventually-virtual ok: " << step.name << " = " << actual << '\n';
        waiting = false;
        ++stepIndex;
        break;
      }
      if (clockDeadlineReached(now, waitUntil)) {
        std::cerr << "ASSERT-EVENTUALLY-VIRTUAL FAILED: " << step.name << " expected '"
                  << step.expected << "' got '" << actual << "' after " << step.timeoutMilliseconds
                  << " virtual ms\n";
        std::cout.flush();
        waiting = false;
        requestExit(1);
      }
      break;
    }

    case StepType::XASSERT:
    {
      // Expected-fail assertion: a known gap awaiting a separate product fix.
      // Asymmetric, like FURBLE_FUZZ_XFAIL_SEEDS. A mismatch is the documented
      // gap, so it prints and the run continues and CI stays green. A match
      // means the gap closed, and that has to be promoted back to a hard assert
      // deliberately rather than sitting as a silently passing xassert nobody
      // revisits, so it fails the run and says so.
      const std::string actual = queryValue(step.name);
      if (actual != step.expected) {
        std::cout << "XFAIL (WILL_FAIL): " << step.name << " expected '" << step.expected
                  << "' got '" << actual << "'\n";
      } else if (step.boardVaries) {
        std::cout << "XPASS (board-varies): " << step.name << " = " << actual
                  << ". This panel is already correct; the gap remains on another.\n";
      } else {
        std::cerr << "XPASS: " << step.name << " = " << actual
                  << ". The documented gap is closed; promote this xassert back to assert.\n";
        std::cout.flush();
        requestExit(1);
        return;
      }
      ++stepIndex;
      break;
    }

    case StepType::ASSERT_MAX:
    {
      const std::string actual = queryValue(step.name);
      long actualValue = 0;
      long maxValue = 0;
      try {
        actualValue = std::stol(actual);
        maxValue = std::stol(step.expected);
      } catch (const std::exception &) {
        std::cerr << "ASSERT_MAX FAILED: " << step.name << " non-numeric (got '" << actual
                  << "', max '" << step.expected << "')\n";
        std::cout.flush();
        requestExit(1);
        return;
      }
      if (actualValue > maxValue) {
        std::cerr << "ASSERT_MAX FAILED: " << step.name << " expected <= " << maxValue << " got "
                  << actualValue << '\n';
        std::cout.flush();
        requestExit(1);
        return;
      }
      std::cout << "assert ok: " << step.name << " = " << actualValue << " (<= " << maxValue
                << ")\n";
      ++stepIndex;
      break;
    }

    case StepType::ASSERT_MIN:
    {
      const std::string actual = queryValue(step.name);
      long actualValue = 0;
      long minValue = 0;
      try {
        actualValue = std::stol(actual);
        minValue = std::stol(step.expected);
      } catch (const std::exception &) {
        std::cerr << "ASSERT_MIN FAILED: " << step.name << " non-numeric (got '" << actual
                  << "', min '" << step.expected << "')\n";
        std::cout.flush();
        requestExit(1);
        return;
      }
      if (actualValue < minValue) {
        std::cerr << "ASSERT_MIN FAILED: " << step.name << " expected >= " << minValue << " got "
                  << actualValue << '\n';
        std::cout.flush();
        requestExit(1);
        return;
      }
      std::cout << "assert ok: " << step.name << " = " << actualValue << " (>= " << minValue
                << ")\n";
      ++stepIndex;
      break;
    }

    case StepType::PRINT:
      std::cout << "state " << step.name << " = " << queryValue(step.name) << '\n';
      ++stepIndex;
      break;

    case StepType::EXIT:
      std::cout.flush();
      requestExit(0);
      return;
  }
}

void requestExit(int result) {
  int unset = -1;
  requestedExit.compare_exchange_strong(unset, result);
}

void requestRestart(void) {
  // The active scripted step normally seeded restartStepIndex before invoking
  // its UI handler. Keep this fallback for a boot-time callback, but never
  // invent a script continuation for interactive or fuzz runs.
  if (!fuzzActive() && scriptProvided && restartStepIndex == 0 && stepIndex < steps.size()) {
    restartStepIndex = stepIndex + 1;
  }
  restartPending.store(true);
}

void requestFailureExit(void) {
  int result = requestedExit.load();
  while (result == -1 || result == 0) {
    if (requestedExit.compare_exchange_weak(result, 1)) {
      return;
    }
  }
}

bool exitRequested(void) {
  return requestedExit.load() >= 0 || restartPending.load();
}

bool interactiveRun(void) {
  // Scenario scripts and the fuzzer own the input stream. Only a run launched
  // without --script may expose the on-screen control window, even if the
  // script file happens to be named interactive.txt.
  return !fuzzActive() && !scriptProvided;
}

int exitResult(void) {
  const int result = requestedExit.load();
  return result < 0 ? 0 : result;
}

bool restartRequested(void) {
  return restartPending.load();
}

void restartProcess(void) {
  std::cout.flush();
  std::cerr.flush();
  const size_t next = restartStepIndex;
  const bool scripted = !fuzzActive() && scriptProvided;
  if (scripted && (next == 0 || next >= steps.size())) {
    std::cerr << "restart requested without a valid continuation step\n";
    std::_Exit(1);
  }
  if (fuzzActive() && !fuzzSaveRestart()) {
    std::cerr << "restart failed: could not save fuzz checkpoint\n";
    std::_Exit(1);
  }
  // This runs on the main thread after the simulator thread has joined and the
  // SDL panel has closed. Keep the process-wide environment mutation out of
  // the driver thread, where SDL can read it concurrently during its loop.
  if (setenv(RESTART_BOOT_ENV, "1", 1) != 0) {
    std::cerr << "restart failed: setenv: " << std::strerror(errno) << '\n';
    std::_Exit(1);
  }
  if (scripted) {
    const std::string nextValue = std::to_string(next);
    if (setenv(RESTART_STEP_ENV, nextValue.c_str(), 1) != 0) {
      std::cerr << "restart failed: setenv: " << std::strerror(errno) << '\n';
      std::_Exit(1);
    }
  }
  if (savedArguments.empty()) {
    std::cerr << "restart requested without a saved command line\n";
    std::_Exit(1);
  }
  std::vector<char *> arguments;
  arguments.reserve(savedArguments.size() + 1);
  for (auto &argument : savedArguments) {
    arguments.push_back(argument.data());
  }
  arguments.push_back(nullptr);
  // A real soft reset keeps the RTC chip running. Persist the modelled
  // calendar so the resumed process boots from the same register reading,
  // like the flash-backed NVS store beside it.
  hwRtcPersist();
  const char *program = savedArguments.front().c_str();
  // Carry the fixture clock across the re-exec. A receiver's clock does not
  // rewind because the ESP32 rebooted, and letting it reset made the positive
  // ephemeris leg pass on a one second margin.
  const std::string fixSecond = std::to_string(furble_sim_uart_fix_second());
  if (setenv("FURBLE_SIM_FIX_SECOND", fixSecond.c_str(), 1) != 0) {
    std::cerr << "restart failed: setenv: " << std::strerror(errno) << '\n';
    std::_Exit(1);
  }
  execvp(program, arguments.data());
  std::cerr << "restart failed: execvp: " << std::strerror(errno) << '\n';
  std::_Exit(1);
}

bool connectShouldFail(void) {
  return scenarioSettingIsTrue("connect_fail");
}

namespace {
std::atomic<uint32_t> gpsReaderHoldMs {0};
}  // namespace

void setGpsReaderHoldMs(uint32_t ms) {
  gpsReaderHoldMs.store(ms);
}

void gpsReaderHold(void) {
  // Host time on purpose: the race it models is between host threads.
  const uint32_t ms = gpsReaderHoldMs.load();
  if (ms != 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  }
}

}  // namespace Furble::Sim
