#include <M5GFX.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <freertos/FreeRTOS.h>
#include <unistd.h>

#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
#include <esp_event.h>
#include <esp_netif.h>
#endif

#include "CameraList.h"
#include "Device.h"
#include "FurbleBootScreen.h"
#include "FurbleControl.h"
#include "FurbleCrashLog.h"
#include "FurbleDisplay.h"
#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
#include "FurbleMQTT.h"
#endif
#include "FurbleMemoryPressure.h"
#include "FurbleOTABoot.h"
#include "FurblePlatform.h"
#include "FurbleSettings.h"
#include "FurbleTimezone.h"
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
#include "ui_buttons.h"
#include "watchdog.h"
#include "webui_memory_model.h"

extern "C" void furble_sim_check_step_detect_suppressed(void);
extern "C" void furble_sim_prefer_software_renderer(void);

namespace {

std::atomic<bool> panelReady {false};

[[noreturn]] void failFastSchedulerStopped(const char *message) {
  if (message == nullptr) {
    message = "SIM FAIL: SchedulerStopped escaped simulator; exiting without cleanup\n";
  }
  const ssize_t written = ::write(STDERR_FILENO, message, std::strlen(message));
  static_cast<void>(written);
  std::_Exit(1);
}

int runSimulator() {
  using namespace Furble;

  Sim::watchdogRegisterThread("simulator");
  // Firmware Platform consumes these settings while constructing the M5 config.
  // Load NVS and apply the scenario first so the simulator observes the same
  // boot-input boundary, even though its SDL M5 config remains host-specific.
  Sim::watchdogPhase("settings");
  Settings::init();
  // Print an unclean previous-boot record once, before any boot step can fail.
  CrashLog::init();
  Sim::watchdogPhase("scenario settings");
  if (!Sim::fuzzResumedBoot()) {
    Sim::applyScenarioSettings();
  }
  Timezone::apply(Timezone::clamp(Settings::load<Settings::TIMEZONE>()));
  Sim::watchdogPhase("panel bring-up");
  Platform::init();
  // The board's own panel. On the M5 models this is a no-op, because M5.begin()
  // already ran M5GFX's probe; on the 128x64 model it creates the panel the UI
  // draws into. It runs before panelReady so the render loop on the main thread
  // never traverses M5GFX's monitor list while this thread adds an entry.
  if (!Display::begin()) {
    std::fprintf(stderr, "simulator: the 128x64 panel did not answer\n");
    return 1;
  }
  // Panel_sdl::main starts its render loop concurrently with this callback.
  // M5GFX registers the panel from Platform::init without protecting its
  // global monitor list, so let our main thread observe that registration
  // before it asks Panel_sdl to traverse the list.
  panelReady.store(true, std::memory_order_release);
  // Boot runs before any simulator task exists and does not advance virtual
  // time, so the phase is the only progress the stall watchdog can see across
  // it. Record each step: a slow but progressing boot on a loaded host keeps
  // resetting the watchdog, and a wedged one names the step it stopped at.
  // Keep the profiler after platform bring-up. Its call placement is unchanged,
  // but the settings move changes the work outside the measured window.
  // FurblePlatformSim records the boot inputs separately from this profile.
  Sim::startProfiler();
#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
  Settings::save<bool>(Settings::MQTT, true);
  if (const char *uri = std::getenv("FURBLE_SIM_MQTT_URI"); uri != nullptr && uri[0] != '\0') {
    Settings::save<std::string>(Settings::MQTT_URI, uri);
  } else {
    Settings::save<std::string>(Settings::MQTT_URI, "mqtt://127.0.0.1:1883");
  }
  if (const char *base = std::getenv("FURBLE_SIM_MQTT_BASE"); base != nullptr && base[0] != '\0') {
    Settings::save<std::string>(Settings::MQTT_BASE, base);
  }
  if (const char *user = std::getenv("FURBLE_SIM_MQTT_USER"); user != nullptr) {
    Settings::save<std::string>(Settings::MQTT_USER, user);
  }
  if (const char *password = std::getenv("FURBLE_SIM_MQTT_PASS"); password != nullptr) {
    Settings::save<std::string>(Settings::MQTT_PASS, password);
  }
#endif
  Platform::getInstance().setCPUMaxFreq(Settings::load<Settings::CPU_FREQ>());
#if defined(FURBLE_M5STICKS3)
  Platform::getInstance().watchdogEnable(Settings::load<Settings::WATCHDOG>());
#endif

  // Mirror the firmware boot splash so scenarios exercise the same path. A
  // scenario can seed "boot_splash false" to cover the disabled boot too.
  BootScreen::begin(6);
  BootScreen::step("Infrared");
  BootScreen::step("Feedback");
  BootScreen::step("Storage");
  BootScreen::step("Power");

  // The boot splash draws straight to the panel before the LVGL UI exists, so
  // a script cannot reach it. Capturing here, mid progress bar, gives docs a
  // real splash frame. Set FURBLE_SIM_CAPTURE_SPLASH to the output PNG path.
  if (const char *splash = std::getenv("FURBLE_SIM_CAPTURE_SPLASH");
      splash != nullptr && splash[0] != '\0') {
    Sim::captureFrame(splash);
  }

  // The companion service mirrors the rig request so the rig transport can
  // attach. Scenarios drive every other setting through their seed lines.
  if (!Sim::fuzzResumedBoot()) {
    Settings::save<bool>(Settings::COMPANION, Sim::rigRequested());
  }

  if (Sim::scenarioSettingIsTrue("autoconnect")) {
    CameraList::addFauxNY();
    auto camera = CameraList::last();
    CameraList::save(camera);
    camera->setActive(true);
  } else if (const std::string savedCameras = Sim::scenarioSetting("saved_cameras", "");
             !savedCameras.empty()) {
    // Several saved FauxNY cameras with stable, distinct names, so a
    // multi-connect selection scenario can assert every row. The seed is
    // numeric and validated before boot; clamp to the selection capacity here
    // so a typo cannot build an unusable page.
    const unsigned long count = std::stoul(savedCameras);
    if (count > Settings::MULTISELECT_MAX) {
      std::fprintf(stderr, "Invalid saved_cameras: %s (max %u)\n", savedCameras.c_str(),
                   static_cast<unsigned>(Settings::MULTISELECT_MAX));
      std::exit(2);
    }
    for (unsigned long n = 0; n < count; n++) {
      CameraList::addFauxNY();
      auto camera = CameraList::last();
      camera->simSetName("Sim Camera " + std::to_string(n + 1));
      CameraList::save(camera);
    }
  } else if (Sim::scenarioSettingIsTrue("saved_camera")) {
    // Seed a saved but inactive camera so the Connect and Delete list pages
    // render entries and their main-menu buttons are enabled. Unlike
    // autoconnect this does not mark the camera active, so no connection is
    // attempted at boot.
    CameraList::addFauxNY();
    auto camera = CameraList::last();
    CameraList::save(camera);
  }

  // Let capture scripts pick a theme without navigating the roller. The theme
  // is applied once at UI construction, so seed it before the UI exists.
  if (const char *theme = std::getenv("FURBLE_SIM_THEME");
      !Sim::resumedDeviceBoot() && theme != nullptr && theme[0] != '\0') {
    Settings::save<Settings::THEME>(std::string(theme));
  }

  // Let capture scripts and the UI-collision sweep pick a text size without
  // navigating the roller and restarting. Like the theme, the font is chosen
  // once at UI construction from the TEXT_SIZE setting, so seed it here before
  // the UI exists. Accepts a name (small/normal/large, case insensitive) or the
  // numeric setting value (0/1/2).
  if (const char *size = std::getenv("FURBLE_SIM_TEXTSIZE");
      !Sim::resumedDeviceBoot() && size != nullptr && size[0] != '\0') {
    std::string value(size);
    for (char &c : value) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (value == "small" || value == "0") {
      Settings::save<Settings::TEXT_SIZE>(Settings::TEXT_SIZE_SMALL);
    } else if (value == "large" || value == "2") {
      Settings::save<Settings::TEXT_SIZE>(Settings::TEXT_SIZE_LARGE);
    } else {
      Settings::save<Settings::TEXT_SIZE>(Settings::TEXT_SIZE_NORMAL);
    }
  }

  Device::init(Control::savedTxPower());

  // Bring the virtual radio up right after the BLE stack, the same order the
  // firmware brings up NimBLE before any camera exists. The peers advertise to
  // the production Scan and answer the production Camera connect paths.
  std::string topology = Sim::scenarioSetting("ble_peers", "none");
  const bool connectFail = Sim::scenarioSettingIsTrue("connect_fail");
  if (connectFail && topology == "none") {
    // A camera that never establishes a link needs a radio to fail at. FauxNY
    // has none, so the connect-failure seed implies one real virtual peer.
    topology = "fuji";
  }
  Sim::watchdogPhase("virtual radio");
  Sim::bleStartPeers(topology);
  if (topology != "none" && (connectFail || Sim::scenarioSettingIsTrue("ble_saved"))) {
    Sim::bleSaveRegisteredPeers();
  }
  if (connectFail) {
    Sim::bleSetConnectFail(true);
  }
  // Model NimBLE freeing a self-deleting client on its disconnect. Off by
  // default so no existing scenario changes lifetimes underneath it.
  Sim::bleSetDeferredClientDelete(Sim::scenarioSettingIsTrue("ble_client_selfdelete"));

  // Cap the client pool the way the board does. Off by default so no existing
  // scenario changes, but a scenario that walks many connect cycles can hold
  // the production leak guard to the real CONFIG_BT_NIMBLE_MAX_CONNECTIONS.
  Sim::bleSetMaxClients(
      static_cast<size_t>(std::stoul(Sim::scenarioSetting("ble_max_clients", "0"))));

  // How long a Fujifilm peer holds the connecting task inside its security
  // handshake. Zero keeps the instant handshake every existing scenario is
  // timed against; a cancel sweep seeds the bench duration so a cancel can land
  // inside a live connect at all.
  if (topology != "none") {
    Sim::bleSetSecureStallMs(
        static_cast<uint32_t>(std::stoul(Sim::scenarioSetting("secure_stall_ms", "0"))));
  }

  // A GPS status reader that runs long, in host time, so a scenario can prove
  // the GPS task never drops a UART event for a reader.
  Sim::setGpsReaderHoldMs(
      static_cast<uint32_t>(std::stoul(Sim::scenarioSetting("gps_reader_hold_ms", "0"))));

  BootScreen::step("Bluetooth");
  BootScreen::step("Companion");

  // The seeded heap figure describes the device after WiFi, BLE, the companion
  // service and the display are already resident. Activate the model here so
  // only the optional services started below are charged to it.
  Sim::heapActivate();
  Sim::hwStart();
  Sim::webuiMemoryConfigure(Sim::scenarioSettingIsTrue("web_ui"),
                            Sim::scenarioSetting("webui_gate", "on") != "off",
                            Sim::scenarioSettingIsTrue("webui_password"),
                            !Sim::scenarioSettingIsTrue("webui_identity_absent"));
  Sim::webuiMemoryStart();

#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  MQTT::init();
#endif

  Sim::watchdogPhase("control task");
  auto &control = Control::getInstance();
  // As firmware app_main(): admit every new target to the governor.
  Control::setAdmitHook(&MemoryPressure::admit);
  xTaskCreate(control_task, "control", 8192, &control, 4, nullptr);

  Sim::startRig();

  BootScreen::finish();
  // As firmware app_main(): arm the OTA boot health check after every service.
  OTABoot::arm();

  const auto interval = Settings::load<Settings::INTERVAL>();
  // From here this thread is the firmware UI task. Its allocations are device
  // memory: baseline until counting starts, charged after.
  Sim::heapMarkDeviceThread("main");
  UI ui(interval);
  Sim::setBackTarget(&ui);
  Sim::registerUI(&ui);
  Sim::watchdogPhase("running");
  try {
    ui.task();
  } catch (const Sim::SchedulerStopped &) {
    failFastSchedulerStopped("SIM FAIL: SchedulerStopped in UI task; exiting without cleanup\n");
  }
  Sim::watchdogPhase("teardown");

  // Tear the control session down before anything else unwinds. The firmware
  // never leaves UI::task, so on device this teardown only runs on the restart
  // path; on the host, process exit would otherwise destroy the NimBLE client
  // pool and the control targets in an unspecified static order, and the
  // target destructor's Camera::disconnect() would dereference a freed client.
  //
  // A false return means the teardown force-completed on its timeout instead of
  // settling: a target task was still inside Camera::disconnect(), or a connect
  // was still in flight. On device that is survivable because esp_restart()
  // follows immediately, but in a simulator run it is a defect that used to be
  // reported only as a log line nothing read, so every seed passed while every
  // seed force-completed. Fail the run.
  if (!control.disconnect(Control::DISCONNECT_WAIT_MAX_MS, /*forRestart=*/true)) {
    std::fprintf(stderr, "Camera teardown force-completed on the %lu ms disconnect timeout.\n",
                 static_cast<unsigned long>(Control::DISCONNECT_WAIT_MAX_MS));
    Sim::requestFailureExit();
  }
  Scan::getInstance().stop();
  Scan::getInstance().joinStartProbes();
  // No rig worker may arm or touch a service timer after this point. The
  // esp_timer API deletes callbacks asynchronously on hardware, so keep the
  // callback argument alive until the simulator dispatcher has joined.
  Sim::quiesceRig();
#if defined(FURBLE_SIM_MQTT) && FURBLE_SIM_MQTT
  if (!MQTT::getInstance().shutdownForSimulator(1000)) {
    std::fprintf(stderr, "MQTT simulator shutdown did not acknowledge before its timeout.\n");
    Sim::requestFailureExit();
  }
#endif
  furble_sim_stop_all_tasks();
  UI::shutdown();
  // The virtual peers are released only after every task has joined. The
  // control task, its per-target tasks and the virtual radio all hold pointers
  // into a peer, so freeing them while any of those still runs is a
  // use-after-free at shutdown.
  Sim::bleStopPeers();
  Sim::stopRig();
  if (Sim::heapLeakCount() != 0) {
    std::fprintf(stderr, "SIM FAIL: heap leak(s) at scenario end: %s\n",
                 Sim::heapLeakReport().c_str());
    Sim::requestFailureExit();
  }
  if (!Sim::crashLogInjected()) {
    CrashLog::markCleanShutdown();
  }
  Sim::watchdogUnregisterThread();
  return Sim::exitResult();
}

#if defined(FURBLE_SIM_COVERAGE) && FURBLE_SIM_COVERAGE
extern "C" int __llvm_profile_write_file(void);
#endif

// build.sh defines this for the three LilyGO images; derive it from the board
// macro too so a direct compilation cannot lose the teardown workaround.
#if (defined(FURBLE_LILYGO_TDECK) || defined(FURBLE_LILYGO_TWATCH_ULTRA) \
     || defined(FURBLE_LILYGO_TBEAM_SUPREME))                            \
    && !defined(FURBLE_SIM_SKIP_STATIC_DTORS)
#define FURBLE_SIM_SKIP_STATIC_DTORS 1
#endif

#if defined(FURBLE_SIM_SKIP_STATIC_DTORS) && FURBLE_SIM_SKIP_STATIC_DTORS
[[noreturn]] void exitAfterOrderlyShutdown(int exitCode) {
  // On LilyGO images the global LGFX device's Panel_sdl destructor runs after
  // M5GFX's function-static monitor list has been destroyed on Linux, crashing
  // in std::list::remove at exit even after every scenario assertion passed.
  // The simulator has already stopped and joined all tasks, closed the panel,
  // removed generated preferences and marked the shutdown clean. Skip static
  // destructors with _Exit; flush stdio and any LLVM coverage profile first
  // because _Exit bypasses atexit handlers.
  std::fflush(nullptr);
#if defined(FURBLE_SIM_COVERAGE) && FURBLE_SIM_COVERAGE
  (void)__llvm_profile_write_file();
#endif
  std::_Exit(exitCode);
}
#endif

}  // namespace

int main(int argc, char **argv) {
  // Install fatal diagnostics before configure() parses a scenario. A parser
  // fault must name at least the phase, even though no scenario step exists.
  Furble::Sim::watchdogInstallCrashHandler();
  Furble::Sim::watchdogRegisterThread("main");
  Furble::Sim::configure(argc, argv);
  Furble::Sim::watchdogPhase("preferences");
  // Set the per-run preferences path before SDL setup and the simulator
  // thread start. SDL and the watchdog read process environment state while
  // they initialize and run, so this write must happen before either starts.
  Furble::Sim::preparePreferences();
  // Adding a variable makes glibc reallocate environ and free the array an
  // unlocked getenv walk may be reading, and the SDL loop on this thread calls
  // getenv thousands of times a second (issue 283). Production Timezone's boot
  // setenv("TZ") runs after SDL_Init but before panelReady releases that loop,
  // so it is ordered today. Creating TZ here makes every TZ write a replace, so
  // the env guard can enforce the stricter rule: no growth after SDL_Init. A
  // caller's TZ is kept; the firmware replaces it with the selected zone.
  if (setenv("TZ", "UTC0", 0) != 0) {
    std::perror("simulator failed to reserve TZ");
    return 1;
  }
  Furble::Sim::watchdogStart();
  furble_sim_prefer_software_renderer();
  if (lgfx::Panel_sdl::setup() != 0) {
    return 1;
  }
  // Panel_sdl::setup() is where M5GFX starts its debugger detector, so this is
  // the point at which the suppression either happened or the thread name
  // changed underneath us.
  furble_sim_check_step_detect_suppressed();

  int simulatorResult = 0;
  std::thread simulator([&simulatorResult]() {
    try {
      simulatorResult = runSimulator();
    } catch (const Furble::Sim::SchedulerStopped &) {
      failFastSchedulerStopped(nullptr);
    }
  });
  // Sleep rather than spin. This wait is unbounded on purpose: a panel that
  // never comes up is a defect, not a slow host, and the stall watchdog turns
  // it into a thread dump and a non zero exit within its host bound. A yield
  // loop instead burned a whole core while it waited, which made the very load
  // that provokes such a stall worse.
  while (!panelReady.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  int panelLoopResult = 0;
  while (!Furble::Sim::exitRequested() && (panelLoopResult = lgfx::Panel_sdl::loop()) == 0) {
    // The optional on-screen button window is created on this thread on the
    // first tick, after the panel window exists. It is interactive-only and
    // skipped under a headless SDL driver, so scripted runs are unchanged.
    Furble::Sim::uiButtonsTick();
  }
  Furble::Sim::uiButtonsShutdown();

  if (std::getenv("FURBLE_SIM_FUZZ_DIAGNOSTICS") != nullptr) {
    std::fprintf(stderr, "SIM SDL loop returned %d exit_requested=%d\n", panelLoopResult,
                 Furble::Sim::exitRequested() ? 1 : 0);
  }

  if (!Furble::Sim::exitRequested()) {
    Furble::Sim::requestExit(0);
  }
  simulator.join();
  const int closeResult = lgfx::Panel_sdl::close();

  // A scripted, UI-triggered, interactive, or fuzz restart reboots the
  // simulated device by re-executing this binary. The re-exec waits until here
  // so the reboot follows the same orderly shutdown a clean exit takes: every
  // task stopped and joined, the panel closed. Any failure raised between the
  // request and this point wins over the reboot, so a broken scenario reports
  // its result instead of booting again.
  // The enforced liveness invariant is one of those failures (it calls
  // requestExit(1)); a scenario that seeds `liveness_check false` has opted out
  // of failing, so its recorded violations deliberately do not cancel a reboot.
  if (Furble::Sim::restartRequested() && simulatorResult == 0 && closeResult == 0) {
    Furble::Sim::restartProcess();
  }

  Furble::Sim::removePreferences();
  Furble::Sim::watchdogStop();
  const int exitCode = simulatorResult == 0 ? closeResult : simulatorResult;
#if defined(FURBLE_SIM_SKIP_STATIC_DTORS) && FURBLE_SIM_SKIP_STATIC_DTORS
  exitAfterOrderlyShutdown(exitCode);
#else
  return exitCode;
#endif
}
