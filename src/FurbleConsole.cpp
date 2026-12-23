#include "FurbleConsole.h"
#include "FurbleBoardCaps.h"

#if defined(FURBLE_CONSOLE)

#include <time.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <esp_console.h>
#include <esp_heap_caps.h>
#if defined(CONFIG_HEAP_TRACING_STANDALONE)
#include <esp_heap_trace.h>
#endif
#include <esp_log.h>
#include <esp_pm.h>
#include <esp_system.h>
#include <esp_timer.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <driver/uart.h>
#if FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE
#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>
#endif

#include <M5Unified.h>
#include <TinyGPS++.h>

#include "CameraList.h"
#include "Scan.h"

#include "Camera.h"
#include "FurbleBootTimeline.h"
#include "FurbleBtDebug.h"
#include "FurbleCompanion.h"
#include "FurbleCompanionAuth.h"
#include "FurbleControl.h"
#include "FurbleCrashLog.h"
#include "FurbleFeedback.h"
#include "FurbleGPS.h"
#if defined(FURBLE_MQTT) && FURBLE_MQTT
#include "FurbleMQTT.h"
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
#include "FurbleWebUI.h"
#endif
#include "FurbleIMU.h"
#include "FurbleIR.h"
#include "FurbleMemoryPressure.h"
#include "FurbleOTAStatus.h"
#include "FurblePlatform.h"
#include "FurblePower.h"
#include "FurbleProvision.h"
#include "FurbleSD.h"
#include "FurbleSettings.h"
#if !defined(FURBLE_NO_DISPLAY)
#include "FurbleUIGesture.h"
#endif
#include "FurbleTimeKeeper.h"
#include "FurbleTimezone.h"
#include "FurbleTypes.h"
#include "FurbleUI.h"
#include "FurbleWiFi.h"

namespace Furble {

namespace {

constexpr const char *PROMPT = "furble> ";
// esp_console allocates this many bytes for its own copy of the command line
// and esp_console_run() copies the line in with strlcpy(), so the longest line
// that survives that copy is MAX_LINE - 1 characters.
constexpr size_t MAX_LINE = 256;
constexpr size_t MAX_COMMAND = MAX_LINE - 1;
// The deepest console command is `perf tasks`, which used to hold two
// 24-entry TaskStatus_t snapshots (about 2 KiB) on this stack. The snapshots
// now come from the heap. The pre-change image left 5,504 of 8,192 bytes free,
// about 2,688 used with the snapshots, so 6 KiB has room to spare.
constexpr uint32_t TASK_STACK = 6144;

// Below the control task (4) and the per camera target tasks (3).
constexpr UBaseType_t TASK_PRIORITY = 2;

/** GPS receiver UART, mirrors Furble::GPS::m_UART. */
constexpr uart_port_t GPS_UART = UART_NUM_2;

/** UART carrying the ESP-IDF log, and the console on the ESP32 boards. */
constexpr uart_port_t LOG_UART = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);

/** Mirror incoming NMEA to the console. */
std::atomic<bool> g_GPSRaw {false};
/** Mirror every received UART chunk as hex, including binary frames. */
std::atomic<bool> g_GPSRawHex {false};

struct power_log_t {
  bool active = false;
  uint64_t intervalUs = 0;
  uint64_t nextUs = 0;
  uint64_t startUs = 0;
  float startLevel = 0;
};

power_log_t g_PowerLog;

bool g_CommandReported = false;

/** Report a command result the same way every command does. */
int fail(const char *message) {
  printf("error: %s\n", message);
  g_CommandReported = true;
  return 1;
}

const char *boolStr(bool value) {
  return value ? "true" : "false";
}

/** Parse 'on', 'off', 'true', 'false', '1' and '0'. */
bool parseBool(const char *text, bool &value) {
  if (!strcasecmp(text, "on") || !strcasecmp(text, "true") || !strcmp(text, "1")) {
    value = true;
    return true;
  }
  if (!strcasecmp(text, "off") || !strcasecmp(text, "false") || !strcmp(text, "0")) {
    value = false;
    return true;
  }
  return false;
}

const char *stateStr(Control::state_t state) {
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

/**
 * Send a camera command.
 *
 * Control::sendCommand() is a single queue send with a zero timeout, so it is
 * safe from this task. The control task only forwards commands in the active
 * state, so report the state rather than silently doing nothing.
 */
int sendCommand(Control::cmd_t cmd) {
  auto &control = Control::getInstance();
  auto state = control.getState();

  if (state != Control::STATE_ACTIVE) {
    printf("state: %s\n", stateStr(state));
    return fail("no camera connected");
  }

  if (control.sendCommand(cmd) != pdTRUE) {
    return fail("control queue full");
  }

  printf("sent: ok\n");
  return 0;
}

/** Queue an operation for the UI task, LVGL is not thread safe. */
int sendRequest(UI::Request request, int32_t arg, const char *what) {
  if (!UI::sendRequest(request, arg)) {
    return fail("ui request queue unavailable");
  }

  printf("queued: %s\n", what);
  return 0;
}

int sendWorkflowRequest(UI::Request request, int32_t arg, const char *what) {
  UI::RequestResult completion;
  if (completion.state == nullptr) {
    return fail("workflow request state unavailable");
  }
  if (!UI::sendRequest(request, arg, &completion)) {
    return fail("ui request queue unavailable");
  }
  constexpr TickType_t WORKFLOW_TIMEOUT = pdMS_TO_TICKS(1000);
  if (xSemaphoreTake(completion.state->done, WORKFLOW_TIMEOUT) != pdTRUE) {
    printf("pending: %s\n", what);
    g_CommandReported = true;
    return 1;
  }
  if (completion.state->token == nullptr) {
    return fail("ui request failed");
  }
  if (strcmp(completion.state->token, "ok") != 0) {
    printf("failed: %s: %s\n", what, completion.state->token);
    g_CommandReported = true;
    return 1;
  }
  printf("completed: %s\n", what);
  g_CommandReported = true;
  return 0;
}

/**
 * Queue a request that prints from the UI task and wait for the output.
 *
 * The UI loop drains the queue every 5ms, so this is generous. It keeps the
 * output ahead of the next prompt without a second synchronisation primitive.
 */
int sendPrintingRequest(UI::Request request, int32_t arg) {
  if (!UI::sendRequest(request, arg)) {
    return fail("ui request queue unavailable");
  }

  vTaskDelay(pdMS_TO_TICKS(100));
  return 0;
}

/*
 * Settings.
 *
 * The console names a setting by its NVS key, which is already lower case and
 * free of spaces. Load and save are specialised per storage type, so the
 * switches below are the one place that has to change when a setting is added.
 * The compiler will not warn about a missing case, hence the default.
 */

const Settings::setting_t *findSetting(const char *key) {
  for (const auto &entry : Settings::getAll()) {
    if (!strcasecmp(entry.second.key, key)) {
      return &entry.second;
    }
  }
  return nullptr;
}

const char *settingType(Settings::type_t type) {
  switch (type) {
    case Settings::BRIGHTNESS:
    case Settings::INACTIVITY:
    case Settings::DISPLAY_OFF:
    case Settings::TX_POWER:
    case Settings::CPU_FREQ:
    case Settings::BATT_STYLE:
    case Settings::TEXT_SIZE:
    case Settings::LEGEND:
    case Settings::SCAN_MODE:
    case Settings::GPS_RATE:
    case Settings::GPS_CONSTEL:
    case Settings::GPS_POWER:
    case Settings::GPS_DUTY:
    case Settings::GPS_ASSIST:
    case Settings::GPS_HOLD:
    case Settings::GPS_PLATFORM:
    case Settings::GPS_GNSS:
    case Settings::GPS_PSM:
    case Settings::IR_PROTO:
    case Settings::FB_OUTPUT:
    case Settings::FB_EVENTS:
    case Settings::FB_VOLUME:
    case Settings::AUTO_OFF:
    case Settings::LOW_BATT:
    case Settings::HW_MOTION:
    case Settings::IMU_WAKE:
    case Settings::TIMEZONE:
      return "uint8";
    case Settings::GPX_PERIOD:
      return "uint16";
#if !defined(FURBLE_NO_DISPLAY)
    case Settings::DISPLAY_MODE:
      return "enum";
#endif
    case Settings::GPS_BAUD:
    case Settings::SCAN_TIMEOUT:
    case Settings::IVL_SLEEP_THR:
      return "uint32";
    case Settings::THEME:
    case Settings::BUTTON_MODE:
    case Settings::COMPANION_PASSWORD:
    case Settings::WIFI_SSID:
    case Settings::NTP_SERVER:
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT_URI:
    case Settings::MQTT_USER:
    case Settings::MQTT_PASS:
    case Settings::MQTT_BASE:
#endif
    case Settings::WIFI_PSK:
      return "string";
    case Settings::TX_ADAPTIVE:
    case Settings::GPS:
    case Settings::CONN_SAVER:
    case Settings::IR:
    case Settings::IMU:
    case Settings::IMU_TRIG:
    case Settings::MULTICONNECT:
    case Settings::RECONNECT:
    case Settings::RECON_BACKOFF:
    case Settings::COMPANION:
    case Settings::FAUXNY:
    case Settings::AUTOCONNECT:
    case Settings::SHOW_TITLE:
    case Settings::SLEEP_CONN:
    case Settings::GPS_NMEA:
    case Settings::GPS_EXTRAP:
    case Settings::GPS_ANA:
    case Settings::PRESET_PICKER:
    case Settings::SD_GPX:
    case Settings::GPS_MOTION:
    case Settings::BOOT_SPLASH:
    case Settings::BATTERY_SAVER:
    case Settings::AUTO_OFF_CHARGING:
    case Settings::IVL_SLEEP:
#if defined(FURBLE_M5STICKS3)
    case Settings::WATCHDOG:
#endif
    case Settings::WIFI:
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT:
    case Settings::MQTT_HA:
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
    case Settings::WEB_UI:
#endif
    case Settings::NTP:
      return "bool";
    case Settings::INTERVAL:
    case Settings::TOUCH_CALIBRATION:
    case Settings::BULB:
    case Settings::MULTISELECT:
      return "struct";
  }
  return "unknown";
}

/**
 * When does a setting actually take effect after a save?
 *
 * Some settings are read on every use, others are cached by the UI when it is
 * constructed. Saving is not applying, so say which is which.
 */
const char *appliesWhen(Settings::type_t type) {
  switch (type) {
    case Settings::GPS:
    case Settings::IR:
    case Settings::GPS_BAUD:
    case Settings::MULTICONNECT:
    case Settings::RECONNECT:
    case Settings::RECON_BACKOFF:
    case Settings::FAUXNY:
    case Settings::AUTOCONNECT:
    case Settings::CPU_FREQ:
    case Settings::BATT_STYLE:
    case Settings::SCAN_MODE:
    case Settings::SCAN_TIMEOUT:
    case Settings::GPS_RATE:
    case Settings::GPS_NMEA:
    case Settings::GPS_CONSTEL:
    case Settings::GPS_POWER:
    case Settings::GPS_DUTY:
    case Settings::GPS_ASSIST:
    case Settings::GPS_HOLD:
    case Settings::GPS_EXTRAP:
    case Settings::GPS_ANA:
    case Settings::GPS_PLATFORM:
    case Settings::GPS_GNSS:
    case Settings::GPS_PSM:
    case Settings::IR_PROTO:
    case Settings::SLEEP_CONN:
    case Settings::TX_ADAPTIVE:
    case Settings::FB_EVENTS:
    case Settings::FB_VOLUME:
    case Settings::BUTTON_MODE:
    case Settings::AUTO_OFF:
    case Settings::LOW_BATT:
    case Settings::AUTO_OFF_CHARGING:
    case Settings::SD_GPX:
    case Settings::GPX_PERIOD:
#if !defined(FURBLE_NO_DISPLAY)
    case Settings::DISPLAY_MODE:
#endif
    case Settings::IMU_WAKE:
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT:
    case Settings::MQTT_URI:
    case Settings::MQTT_USER:
    case Settings::MQTT_PASS:
    case Settings::MQTT_BASE:
    case Settings::MQTT_HA:
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
    case Settings::WEB_UI:
#endif
    case Settings::IMU_TRIG:
    case Settings::IVL_SLEEP:
    case Settings::IVL_SLEEP_THR:
    case Settings::GPS_MOTION:
    case Settings::TIMEZONE:
      return "immediately";
    case Settings::CONN_SAVER:
      // Only the UI toggle applies this live. A console or companion write is
      // picked up when the next connection attempt starts.
      return "on next connect";
    default:
      return "on reboot";
  }
}

/** Print the value of a setting as a single line. */
void printValue(const char *prefix, Settings::type_t type) {
  switch (type) {
    case Settings::BRIGHTNESS:
    case Settings::INACTIVITY:
    case Settings::DISPLAY_OFF:
    case Settings::TX_POWER:
    case Settings::CPU_FREQ:
    case Settings::BATT_STYLE:
    case Settings::TEXT_SIZE:
    case Settings::LEGEND:
    case Settings::SCAN_MODE:
    case Settings::GPS_RATE:
    case Settings::GPS_CONSTEL:
    case Settings::GPS_POWER:
    case Settings::GPS_DUTY:
    case Settings::GPS_ASSIST:
    case Settings::GPS_HOLD:
    case Settings::GPS_PLATFORM:
    case Settings::GPS_GNSS:
    case Settings::GPS_PSM:
    case Settings::IR_PROTO:
    case Settings::FB_OUTPUT:
    case Settings::FB_EVENTS:
    case Settings::FB_VOLUME:
    case Settings::AUTO_OFF:
    case Settings::HW_MOTION:
    case Settings::LOW_BATT:
    case Settings::IMU_WAKE:
      printf("%s%u\n", prefix, Settings::load<uint8_t>(type));
      break;
    case Settings::TIMEZONE:
    {
      const uint8_t raw = Settings::load<uint8_t>(type);
      const Timezone::Id id = Timezone::clamp(raw);
      if (id == Timezone::Id::AUTO) {
        printf("%sAuto (GPS) -> %s (%s)\n", prefix, Timezone::name(Timezone::current()),
               Timezone::source() == Timezone::Source::GPS ? "gps" : "utc");
      } else {
        printf("%s%s (%u)\n", prefix, Timezone::name(id), static_cast<unsigned>(id));
      }
    } break;
    case Settings::GPX_PERIOD:
      printf("%s%u\n", prefix, Settings::load<uint16_t>(type));
      break;
#if !defined(FURBLE_NO_DISPLAY)
    case Settings::DISPLAY_MODE:
    {
      const uint8_t mode = Settings::load<uint8_t>(type);
      const char *name = "unknown";
      if (mode == Settings::GUI) {
        name = "gui";
      } else if (mode == Settings::CONSOLE) {
        name = "console";
      }
      printf("%s%s\n", prefix, name);
    } break;
#endif
    case Settings::GPS_BAUD:
    case Settings::SCAN_TIMEOUT:
    case Settings::IVL_SLEEP_THR:
      printf("%s%lu\n", prefix, Settings::load<uint32_t>(type));
      break;
    case Settings::THEME:
    case Settings::BUTTON_MODE:
    case Settings::WIFI_SSID:
    case Settings::NTP_SERVER:
      printf("%s%s\n", prefix, Settings::load<std::string>(type).c_str());
      break;
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT_URI:
    case Settings::MQTT_USER:
    case Settings::MQTT_BASE:
      printf("%s%s\n", prefix, Settings::load<std::string>(type).c_str());
      break;
    case Settings::MQTT_PASS:
      printf("%s%s\n", prefix, Settings::load<std::string>(type).empty() ? "unset" : "set");
      break;
#endif
    case Settings::WIFI_PSK:
      printf("%s%s\n", prefix, Settings::load<std::string>(type).empty() ? "unset" : "set");
      break;
    case Settings::COMPANION_PASSWORD:
    {
      std::string password;
      const bool loaded = Settings::loadPassword(password);
      printf("%s%s\n", prefix, loaded ? (password.empty() ? "unset" : "set") : "unavailable");
    } break;
    case Settings::GPS:
    case Settings::CONN_SAVER:
    case Settings::IR:
    case Settings::IMU:
    case Settings::IMU_TRIG:
    case Settings::MULTICONNECT:
    case Settings::RECONNECT:
    case Settings::RECON_BACKOFF:
    case Settings::COMPANION:
    case Settings::FAUXNY:
    case Settings::AUTOCONNECT:
    case Settings::SHOW_TITLE:
    case Settings::SLEEP_CONN:
    case Settings::GPS_NMEA:
    case Settings::TX_ADAPTIVE:
    case Settings::GPS_EXTRAP:
    case Settings::GPS_ANA:
    case Settings::PRESET_PICKER:
    case Settings::SD_GPX:
    case Settings::GPS_MOTION:
    case Settings::BOOT_SPLASH:
    case Settings::BATTERY_SAVER:
    case Settings::AUTO_OFF_CHARGING:
    case Settings::IVL_SLEEP:
#if defined(FURBLE_M5STICKS3)
    case Settings::WATCHDOG:
#endif
    case Settings::WIFI:
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT:
    case Settings::MQTT_HA:
      printf("%s%s\n", prefix, boolStr(Settings::load<bool>(type)));
      break;
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
    case Settings::WEB_UI:
      printf("%s%s\n", prefix, boolStr(Settings::load<bool>(type)));
      break;
#endif
    case Settings::NTP:
      printf("%s%s\n", prefix, boolStr(Settings::load<bool>(type)));
      break;
    default:
      printf("%s<unsupported type>\n", prefix);
      break;
  }
}

int setValue(const Settings::setting_t &setting, const char *text) {
  switch (setting.type) {
    case Settings::TIMEZONE:
    {
      Timezone::Id id = Timezone::Id::UTC;
      if (!Timezone::find(text, id)) {
        return fail("expected a zone name, label, or table index");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(id));
      printf("timezone: %s\n", Timezone::name(id));
    } break;

    case Settings::BRIGHTNESS:
    case Settings::INACTIVITY:
    case Settings::DISPLAY_OFF:
    case Settings::TX_POWER:
    case Settings::CPU_FREQ:
    case Settings::BATT_STYLE:
    case Settings::TEXT_SIZE:
    case Settings::LEGEND:
    case Settings::SCAN_MODE:
    case Settings::GPS_RATE:
    case Settings::GPS_CONSTEL:
    case Settings::GPS_POWER:
    case Settings::GPS_ASSIST:
    case Settings::GPS_PLATFORM:
    case Settings::GPS_GNSS:
    case Settings::GPS_PSM:
    case Settings::IR_PROTO:
    case Settings::FB_EVENTS:
    case Settings::FB_VOLUME:
    case Settings::AUTO_OFF:
    case Settings::LOW_BATT:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (value > UINT8_MAX)) {
        return fail("expected 0-255");
      }
      if ((setting.type == Settings::TEXT_SIZE) && (value > Settings::TEXT_SIZE_LARGE)) {
        return fail("expected 0 (small), 1 (normal) or 2 (large)");
      }
      if ((setting.type == Settings::LEGEND) && (value > Settings::LEGEND_OFF)) {
        return fail("expected 0 (buttons), 1 (bottom) or 2 (off)");
      }
      if ((setting.type == Settings::GPS_ASSIST) && (value > 2)) {
        return fail("expected 0, 1 or 2");
      }
      if ((setting.type == Settings::GPS_PLATFORM) && (value > 4)) {
        return fail("expected 0 (off), 1 portable, 2 stationary, 3 pedestrian, 4 vehicle");
      }
      if ((setting.type == Settings::GPS_GNSS) && (value > Settings::GPS_GNSS_MAX)) {
        return fail(
            "expected 0 (follow constellation) or a mask: 1 GPS, 2 BeiDou, 4 GLONASS, "
            "8 Galileo, 16 QZSS, 32 SBAS");
      }
      if ((setting.type == Settings::GPS_PSM) && (value > Settings::GPS_PSM_MAX)) {
        return fail("expected 0 (off), 1 cyclic tracking or 2 on/off");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::FB_OUTPUT:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (value > Feedback::OUTPUT_SOUND_LIGHT)) {
        return fail("expected 0-4");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::GPS_HOLD:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (value > GPS::HOLD_MAX)) {
        return fail("expected 0-4");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::GPS_DUTY:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      bool supported = false;
      if (end != text) {
        for (const uint8_t seconds : GPS::DUTY_SECONDS) {
          if (seconds == value) {
            supported = true;
            break;
          }
        }
      }
      if (!supported) {
        return fail("expected 0, 5, 10 or 15");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::GPX_PERIOD:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (value < 1) || (value > 60)) {
        return fail("expected 1-60 seconds");
      }
      Settings::save<uint16_t>(setting.type, static_cast<uint16_t>(value));
    } break;
#if !defined(FURBLE_NO_DISPLAY)
    case Settings::DISPLAY_MODE:
    {
      uint8_t value;
      if (!strcasecmp(text, "gui")) {
        value = Settings::GUI;
      } else if (!strcasecmp(text, "console")) {
        value = Settings::CONSOLE;
      } else {
        return fail("expected gui or console");
      }
      Settings::save<uint8_t>(setting.type, value);
      if (!UI::sendRequest(UI::Request::DISPLAY_MODE, value)) {
        return fail("ui request queue unavailable");
      }
    } break;
#endif
    case Settings::HW_MOTION:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (*end != '\0') || (value > Settings::HW_MOTION_HARDWARE)) {
        return fail("expected 0-2 (auto, software, hardware)");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::IMU_WAKE:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (*end != '\0') || (value > 3)) {
        return fail("expected 0-3");
      }
      Settings::save<uint8_t>(setting.type, static_cast<uint8_t>(value));
    } break;

    case Settings::SCAN_TIMEOUT:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if (end == text) {
        return fail("expected seconds");
      }
      Settings::save<uint32_t>(setting.type, static_cast<uint32_t>(value));
    } break;

    case Settings::IVL_SLEEP_THR:
    {
      char *end = nullptr;
      unsigned long value = strtoul(text, &end, 0);
      if ((end == text) || (*end != '\0') || (value > 999)) {
        return fail("expected 0-999 seconds");
      }
      Settings::save<uint32_t>(setting.type, static_cast<uint32_t>(value));
    } break;

    case Settings::GPS_BAUD:
    {
      unsigned long value = 0;
      if (!strcasecmp(text, "auto")) {
        value = Settings::BAUD_AUTO;
      } else {
        char *end = nullptr;
        value = strtoul(text, &end, 0);
        // BAUD_AUTO is zero, so a non-numeric value would otherwise be stored
        // as Auto instead of being rejected
        if ((end == text) || (*end != '\0')
            || ((value != Settings::BAUD_AUTO) && (value != Settings::BAUD_9600)
                && (value != Settings::BAUD_115200))) {
          return fail("expected auto, 0, 9600 or 115200");
        }
      }
      Settings::save<uint32_t>(setting.type, static_cast<uint32_t>(value));
    } break;

    case Settings::THEME:
      if (!Settings::validTheme(std::string(text))) {
        return fail("theme must be Dark, Default or Mono Furble");
      }
      Settings::save<std::string>(setting.type, std::string(text));
      break;

    case Settings::BUTTON_MODE:
      if ((strcasecmp(text, Settings::BUTTON_MODE_TWO_BUTTON_VALUE) != 0)
          && (strcasecmp(text, Settings::BUTTON_MODE_ONE_BUTTON_VALUE) != 0)) {
        return fail("expected two-button or one-button");
      }
      Settings::save<std::string>(setting.type,
                                  (strcasecmp(text, Settings::BUTTON_MODE_ONE_BUTTON_VALUE) != 0)
                                      ? Settings::BUTTON_MODE_TWO_BUTTON_VALUE
                                      : Settings::BUTTON_MODE_ONE_BUTTON_VALUE);
      break;

    case Settings::WIFI_SSID:
      if (!Settings::validNetworkString(setting.type, std::string(text))) {
        return fail("SSID must be 32 characters or fewer");
      }
      Settings::save<std::string>(setting.type, std::string(text));
      WiFi::clearRememberedAccessPoint();
      break;

    case Settings::WIFI_PSK:
      if (!Settings::validNetworkString(setting.type, std::string(text))) {
        return fail("passphrase must be empty or 8 to 63 characters");
      }
      Settings::save<std::string>(setting.type, std::string(text));
      break;

    case Settings::NTP_SERVER:
      if (!Settings::validNetworkString(setting.type, std::string(text))) {
        return fail("NTP server must be 1 to 63 characters");
      }
      Settings::save<std::string>(setting.type, std::string(text));
      if (!WiFi::reloadNtp()) {
        return fail("NTP server could not be applied");
      }
      break;

#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT_URI:
    case Settings::MQTT_USER:
    case Settings::MQTT_PASS:
    case Settings::MQTT_BASE:
      if (!Settings::validMQTTString(setting.type, std::string(text))) {
        return fail("invalid MQTT value");
      }
      Settings::save<std::string>(setting.type, std::string(text));
      break;
#endif
    case Settings::GPS:
    case Settings::CONN_SAVER:
    case Settings::IR:
    case Settings::IMU:
    case Settings::IMU_TRIG:
    case Settings::MULTICONNECT:
    case Settings::RECONNECT:
    case Settings::RECON_BACKOFF:
    case Settings::COMPANION:
    case Settings::FAUXNY:
    case Settings::AUTOCONNECT:
    case Settings::SHOW_TITLE:
    case Settings::SLEEP_CONN:
    case Settings::GPS_NMEA:
    case Settings::TX_ADAPTIVE:
    case Settings::GPS_EXTRAP:
    case Settings::GPS_ANA:
    case Settings::PRESET_PICKER:
    case Settings::SD_GPX:
    case Settings::GPS_MOTION:
    case Settings::BOOT_SPLASH:
    case Settings::BATTERY_SAVER:
    case Settings::AUTO_OFF_CHARGING:
    case Settings::IVL_SLEEP:
#if defined(FURBLE_M5STICKS3)
    case Settings::WATCHDOG:
#endif
    {
      if ((setting.type == Settings::SD_GPX) && !SD::getInstance().isSupported()) {
        return fail("no SD card slot on this board");
      }

      bool value = false;
      if (!parseBool(text, value)) {
        return fail("expected on or off");
      }
      Settings::save<bool>(setting.type, value);
    } break;

    case Settings::WIFI:
    {
      bool value = false;
      if (!parseBool(text, value)) {
        return fail("expected on or off");
      }
      if (value && Settings::load<Settings::WIFI_SSID>().empty()) {
        return fail("set wifi_ssid before enabling WiFi");
      }
      Settings::save<bool>(setting.type, value);
      if (!WiFi::setEnabled(value)) {
        return fail("WiFi needs an enabled setting and a non-empty SSID");
      }
#if !defined(FURBLE_NO_DISPLAY)
      if (value) {
        printf("warning: WiFi reduces battery runtime\n");
      }
#endif
    } break;

    case Settings::NTP:
    {
      bool value = false;
      if (!parseBool(text, value)) {
        return fail("expected on or off");
      }
      Settings::save<bool>(setting.type, value);
      if (!WiFi::setNtpEnabled(value)) {
        return fail("NTP could not be started");
      }
    } break;

#if defined(FURBLE_MQTT) && FURBLE_MQTT
    case Settings::MQTT:
    case Settings::MQTT_HA:
    {
      bool value = false;
      if (!parseBool(text, value)) {
        return fail("expected on or off");
      }
      Settings::save<bool>(setting.type, value);
    } break;
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
    case Settings::WEB_UI:
    {
      bool value = false;
      if (!parseBool(text, value)) {
        return fail("expected on or off");
      }
      Settings::save<bool>(setting.type, value);
    } break;
#endif
    default:
      return fail("unsupported type");
  }

  // The GPS receiver has to be told about its own settings.
  if ((setting.type == Settings::GPS) || (setting.type == Settings::GPS_BAUD)
      || (setting.type == Settings::GPS_POWER) || (setting.type == Settings::GPS_DUTY)
      || (setting.type == Settings::GPS_RATE) || (setting.type == Settings::GPS_NMEA)
      || (setting.type == Settings::GPS_CONSTEL) || (setting.type == Settings::GPS_ASSIST)
      || (setting.type == Settings::GPS_HOLD) || (setting.type == Settings::GPS_EXTRAP)
      || (setting.type == Settings::GPS_PLATFORM) || (setting.type == Settings::GPS_GNSS)
      || (setting.type == Settings::GPS_PSM) || (setting.type == Settings::GPS_ANA)) {
    UI::sendRequest(UI::Request::GPS_RELOAD, 0);
  }
  if ((setting.type == Settings::SD_GPX) || (setting.type == Settings::GPX_PERIOD)) {
#if defined(FURBLE_NO_DISPLAY)
    // No UI task headless, reload the GPX log settings in place.
    GPS::getInstance().reloadLogSettings();
#else
    UI::sendRequest(UI::Request::SD_RELOAD, 0);
#endif
  }

  // The UI caches the IR menu visibility, so it has to be told as well.
  if (setting.type == Settings::IR) {
    UI::sendRequest(UI::Request::IR_RELOAD, 0);
  }

  // The feedback cache reloads on the UI task. FB_OUTPUT is deliberately
  // excluded, output changes apply on restart only.
  if ((setting.type == Settings::FB_EVENTS) || (setting.type == Settings::FB_VOLUME)) {
    UI::sendRequest(UI::Request::FEEDBACK_RELOAD, 0);
  }

  // The UI caches the power policies, tell it to re-read them. The headless
  // build runs no auto off or low battery policy loop, so there is nothing to
  // reload there.
#if !defined(FURBLE_NO_DISPLAY)
  if ((setting.type == Settings::AUTO_OFF) || (setting.type == Settings::LOW_BATT)
      || (setting.type == Settings::AUTO_OFF_CHARGING)) {
    UI::sendRequest(UI::Request::POWER_RELOAD, 0);
  }
#endif
  if ((setting.type == Settings::IMU) || (setting.type == Settings::IMU_WAKE)
      || (setting.type == Settings::IMU_TRIG)) {
    UI::notifyGestureSettingsChanged();
  }
  if (setting.type == Settings::GPS_MOTION) {
    GPS::getInstance().reloadMotionSetting();
  }
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  if ((setting.type == Settings::MQTT) || (setting.type == Settings::MQTT_URI)
      || (setting.type == Settings::MQTT_USER) || (setting.type == Settings::MQTT_PASS)
      || (setting.type == Settings::MQTT_BASE) || (setting.type == Settings::MQTT_HA)) {
    MQTT::getInstance().reloadSetting();
  }
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
  if (setting.type == Settings::WEB_UI) {
    WebUI::getInstance().reloadSetting();
  }
#endif

  printf("saved: %s\n", setting.key);
  printf("applies: %s\n", appliesWhen(setting.type));
  return 0;
}

/** Print every setting as 'key: value', shared by 'settings list' and 'debug settings'. */
void printAllSettings(void) {
  for (const auto &entry : Settings::getAll()) {
    if (entry.second.type == Settings::COMPANION_PASSWORD) {
      continue;
    }
    std::string prefix = std::string(entry.second.key) + ": ";
    printValue(prefix.c_str(), entry.second.type);
  }
}

int cmdSettings(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: settings list | get <name> | set <name> <value>");
  }

  if (!strcmp(argv[1], "list")) {
    printAllSettings();
    return 0;
  }

  if (argc < 3) {
    return fail("missing setting name");
  }

#if defined(FURBLE_NO_DISPLAY)
  if (!strcasecmp(argv[2], "display_mode")) {
    return fail("not supported in this build");
  }
#endif

  const auto *setting = findSetting(argv[2]);
  if (setting == nullptr) {
    return fail("no such setting");
  }

  if (setting->type == Settings::COMPANION_PASSWORD) {
    return fail("use companion password set, clear or status");
  }

  if (!strcmp(argv[1], "get")) {
    printf("key: %s\n", setting->key);
    printf("name: %s\n", setting->name);
    printf("type: %s\n", settingType(setting->type));
    printf("applies: %s\n", appliesWhen(setting->type));
    printValue("value: ", setting->type);
    return 0;
  }

  if (!strcmp(argv[1], "set")) {
    if (argc < 4) {
      return fail("missing value");
    }
    return setValue(*setting, argv[3]);
  }

  return fail("expected list, get or set");
}

int cmdCompanion(int argc, char **argv) {
  if ((argc == 2) && !strcasecmp(argv[1], "start")) {
    if (!Settings::load<Settings::COMPANION>()) {
      Settings::save<bool>(Settings::COMPANION, true);
      if (!Settings::load<Settings::COMPANION>()) {
        return fail("companion setting storage failed");
      }
    }
    CompanionGatt::getInstance().reloadSetting(true);
    if (!CompanionGatt::getInstance().isEnabled()) {
      // Do not leave a persisted "on" that failed to bring the live service up.
      // Settings::save is void, so verify the rollback instead of trusting it.
      Settings::save<bool>(Settings::COMPANION, false);
      if (Settings::load<bool>(Settings::COMPANION)) {
        return fail("companion failed to start and the setting rollback failed");
      }
      return fail("companion failed to start");
    }
    printf("companion: pairing window open for 60 s\n");
    return 0;
  }
  if ((argc == 2) && !strcasecmp(argv[1], "stop")) {
    if (Settings::load<Settings::COMPANION>()) {
      Settings::save<bool>(Settings::COMPANION, false);
      if (Settings::load<Settings::COMPANION>()) {
        return fail("companion setting storage failed");
      }
    }
    // The console is not in a BLE callback, so stop synchronously and make an
    // immediate status report agree with the disabled setting.
    CompanionGatt::getInstance().disableNow();
    if (CompanionGatt::getInstance().isEnabled()) {
      return fail("companion failed to stop");
    }
    printf("companion: disabled\n");
    return 0;
  }
  if ((argc == 2) && !strcasecmp(argv[1], "reidentify")) {
    if (!CompanionGatt::getInstance().reidentify()) {
      return fail("companion reidentify failed");
    }
    printf("companion: address rotated, pairing window open for 60 s\n");
    return 0;
  }
  if ((argc == 2) && !strcasecmp(argv[1], "status")) {
    printf("companion.setting: %s\n", boolStr(Settings::load<Settings::COMPANION>()));
    printf("companion.enabled: %s\n", boolStr(CompanionGatt::getInstance().isEnabled()));
    printf("companion.bond: %s\n", boolStr(CompanionGatt::getInstance().hasBond()));
    printf("companion.window: %s\n", boolStr(CompanionGatt::getInstance().isPairingWindow()));
    printf("companion.advertising: %s\n", boolStr(CompanionGatt::getInstance().isAdvertising()));
    return 0;
  }
  if ((argc < 2) || (strcasecmp(argv[1], "password") != 0)) {
    return fail(
        "usage: companion start | stop | status | reidentify | password set <pw> | clear | status");
  }
  if ((argc == 3) && !strcasecmp(argv[2], "status")) {
    std::string password;
    const bool loaded = Settings::loadPassword(password);
    printf("companion.password: %s\n",
           loaded ? (password.empty() ? "unset" : "set") : "unavailable");
    return loaded ? 0 : 1;
  }
  if ((argc == 3) && !strcasecmp(argv[2], "clear")) {
    const bool saved = Settings::savePassword(std::string {});
    CompanionGatt::getInstance().reloadPassword();
    std::string password;
    if (!saved || !Settings::loadPassword(password) || !password.empty()) {
      return fail("companion password storage failed");
    }
    printf("companion.password: unset\n");
    return 0;
  }
  if ((argc == 4) && !strcasecmp(argv[2], "set")) {
    const size_t length = strlen(argv[3]);
    if ((length == 0) || (length > CompanionAuth::PASSWORD_MAX)) {
      return fail("password must be 1-63 bytes; use clear to unset");
    }
    const bool saved = Settings::savePassword(argv[3]);
    CompanionGatt::getInstance().reloadPassword();
    std::string password;
    if (!saved || !Settings::loadPassword(password) || password != argv[3]) {
      return fail("companion password storage failed");
    }
    printf("companion.password: set\n");
    return 0;
  }
  return fail("usage: companion password set <pw> | clear | status");
}

void printProvisionMqttField(const char *name) {
  // An MQTT image applies the four MQTT fields as settings 57 to 60
  // (Provision::apply()); an image without the backend parses them and
  // applies nothing. Never print their values: this includes the password.
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  printf("provision: %s applied\n", name);
#else
  printf("provision: %s parsed (not applied; backend pending #53)\n", name);
#endif
}

void reloadProvisionSetting(uint8_t wireId) {
  const auto *setting = Settings::getByWireId(wireId);
  if (setting == nullptr) {
    return;
  }

  switch (setting->type) {
    case Settings::GPS:
    case Settings::GPS_BAUD:
    case Settings::GPS_RATE:
    case Settings::GPS_NMEA:
    case Settings::GPS_CONSTEL:
    case Settings::GPS_POWER:
    case Settings::GPS_DUTY:
    case Settings::GPS_ASSIST:
    case Settings::GPS_HOLD:
    case Settings::GPS_EXTRAP:
    case Settings::GPS_ANA:
    case Settings::GPS_PLATFORM:
    case Settings::GPS_GNSS:
    case Settings::GPS_PSM:
      GPS::getInstance().reloadSetting();
      break;
    case Settings::FB_EVENTS:
    case Settings::FB_VOLUME:
      Feedback::getInstance().reload();
      break;
    case Settings::TX_POWER:
      Control::getInstance().setPower(Settings::load<esp_power_level_t>(Settings::TX_POWER));
      break;
    case Settings::COMPANION:
      CompanionGatt::getInstance().reloadSetting();
      break;
    case Settings::IMU:
    case Settings::IMU_WAKE:
    case Settings::IMU_TRIG:
      UI::notifyGestureSettingsChanged();
      break;
    case Settings::COMPANION_PASSWORD:
      CompanionGatt::getInstance().reloadPassword();
      break;
    case Settings::WIFI_SSID:
      WiFi::clearRememberedAccessPoint();
      break;
    case Settings::NTP:
      WiFi::setNtpEnabled(Settings::load<bool>(Settings::NTP));
      break;
    case Settings::NTP_SERVER:
      WiFi::reloadNtp();
      break;
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    // The provisioning path writes the same settings the `settings set` path
    // does, so it owes the same live reload: a running enabled client keeps the
    // old URI and credentials in its cache until this runs.
    case Settings::MQTT:
    case Settings::MQTT_URI:
    case Settings::MQTT_USER:
    case Settings::MQTT_PASS:
    case Settings::MQTT_BASE:
    case Settings::MQTT_HA:
      MQTT::getInstance().reloadSetting();
      break;
#endif
#if defined(FURBLE_WEBUI) && FURBLE_WEBUI
    case Settings::WEB_UI:
      WebUI::getInstance().reloadSetting();
      break;
#endif
    default:
      break;
  }
}

int cmdProvision(int argc, char **argv) {
  if ((argc != 2) || (argv[1] == nullptr) || (argv[1][0] == '\0')) {
    return fail("usage: provision <hex|base64 TLV blob>");
  }

  std::vector<uint8_t> bytes;
  ProvisionTLV::Error error;
  ProvisionTLV::TextEncoding encoding;
  if (!ProvisionTLV::decodeText(argv[1], bytes, &encoding, &error)) {
    printf("error: provision: %s at offset %u\n", ProvisionTLV::errorString(error.code),
           static_cast<unsigned>(error.offset));
    return 1;
  }

  ProvisionTLV::ProvisionBundle bundle;
  if (!ProvisionTLV::decode(bytes.data(), bytes.size(), bundle, &error)) {
    printf("error: provision: %s at byte %u\n", ProvisionTLV::errorString(error.code),
           static_cast<unsigned>(error.offset));
    return 1;
  }

  Provision::ApplyReport report;
  Provision::ApplyOptions options;
  options.onSettingApplied = reloadProvisionSetting;
  if (!Provision::apply(bundle, report, options)) {
    printf("error: provision: %s", Provision::applyErrorString(report.error));
    if (report.failedSettingId != 0) {
      printf(" (wire id %u)", static_cast<unsigned>(report.failedSettingId));
    }
    if (!report.message.empty()) {
      printf(": %s", report.message.c_str());
    }
    printf("\n");
    if (report.error == Provision::ApplyError::STORAGE_FAILURE) {
      // The batch stopped at a refused write, so the counts are partial. Print
      // the summary anyway with an explicit failure count: no field is claimed
      // as applied unless it landed.
      printf("provision: %u field(s) applied, %u field(s) deferred, 1 field(s) failed\n",
             static_cast<unsigned>(report.fieldsApplied),
             static_cast<unsigned>(report.deferredFields));
    }
    return 1;
  }

  printf("provision: decoded %u bytes as %s\n", static_cast<unsigned>(bytes.size()),
         (encoding == ProvisionTLV::TextEncoding::HEX) ? "hex" : "base64");
  if (bundle.wifiSsid.has_value()) {
    printf("provision: wifi_ssid applied\n");
  }
  if (bundle.wifiPsk.has_value()) {
    printf("provision: wifi_psk applied\n");
  }
  if (bundle.companionPassword.has_value()) {
    CompanionGatt::getInstance().reloadPassword();
    printf("provision: companion_password applied\n");
  }
  if (bundle.mqttUri.has_value()) {
    printProvisionMqttField("mqtt_uri");
  }
  if (bundle.mqttUsername.has_value()) {
    printProvisionMqttField("mqtt_username");
  }
  if (bundle.mqttPassword.has_value()) {
    printProvisionMqttField("mqtt_password");
  }
  if (bundle.mqttBaseTopic.has_value()) {
    printProvisionMqttField("mqtt_base_topic");
  }
  for (const auto &field : bundle.settings) {
    const auto *setting = Settings::getByWireId(field.wireId);
    printf("provision: setting %u (%s) applied\n", static_cast<unsigned>(field.wireId),
           (setting != nullptr) ? setting->key : "unknown");
  }
  if ((report.fieldsApplied == 0) && (report.deferredFields == 0)) {
    printf("provision: no fields\n");
  } else {
    printf("provision: %u field(s) applied, %u field(s) deferred\n",
           static_cast<unsigned>(report.fieldsApplied),
           static_cast<unsigned>(report.deferredFields));
  }
  return 0;
}

int cmdUI(int argc, char **argv) {
  if (argc != 2) {
    return fail("usage: ui audit | page | back");
  }

  const bool audit = !strcmp(argv[1], "audit");
  const bool page = !strcmp(argv[1], "page");
  const bool back = !strcmp(argv[1], "back");
  if (!audit && !page && !back) {
    return fail("expected audit, page or back");
  }

#if defined(FURBLE_NO_DISPLAY)
  // All three read or drive the LVGL widget tree, which the headless build
  // does not have.
  return fail("not supported in this build");
#else
  if (back) {
    return sendWorkflowRequest(UI::Request::BACK, 0, "ui back");
  }

  return sendPrintingRequest(audit ? UI::Request::AUDIT : UI::Request::PAGE, 0);
#endif
}

/*
 * GPS.
 *
 * These are the reason the console exists right now, so they carry a little
 * more than the rest.
 */

/**
 * Send a raw NMEA command to the GPS receiver.
 *
 * The body is everything between the leading '$' and the '*' checksum, for
 * example 'PCAS12,10'. This is a deliberately self contained transmit path so
 * it does not collide with the receiver configuration work happening inside
 * Furble::GPS.
 */
int gpsSend(const char *body) {
  char sentence[MAX_LINE];
  uint8_t checksum = 0;

  for (const char *c = body; *c != '\0'; c++) {
    checksum ^= static_cast<uint8_t>(*c);
  }

  int length = snprintf(sentence, sizeof(sentence), "$%s*%02X\r\n", body, checksum);
  if ((length < 4) || (static_cast<size_t>(length) >= sizeof(sentence))) {
    return fail("command too long");
  }

  int written = uart_write_bytes(GPS_UART, sentence, length);
  if (written != length) {
    return fail("uart write failed");
  }

  // Strip the line ending so the echo is one line.
  sentence[static_cast<size_t>(length) - 2] = '\0';
  printf("sent: %s\n", sentence);
  printf("bytes: %d\n", written);
  return 0;
}

bool parseHexByte(const char *text, uint8_t &value) {
  char *end = nullptr;
  const unsigned long parsed = strtoul(text, &end, 16);
  if ((end == text) || (*end != '\0') || (parsed > UINT8_MAX)) {
    return false;
  }
  value = static_cast<uint8_t>(parsed);
  return true;
}

int gpsBinarySend(int argc, char **argv) {
  if (argc < 3) {
    return fail("usage: gps binary <class hex> <id hex> [payload bytes]");
  }

  uint8_t class_id;
  uint8_t message_id;
  if (!parseHexByte(argv[1], class_id) || !parseHexByte(argv[2], message_id)) {
    return fail("class and id must be hex bytes");
  }

  std::vector<uint8_t> payload;
  for (int i = 3; i < argc; i++) {
    uint8_t byte;
    if (!parseHexByte(argv[i], byte)) {
      return fail("payload must contain hex bytes");
    }
    payload.push_back(byte);
  }
  if ((payload.size() % 4) != 0) {
    return fail("payload length must be a multiple of four");
  }

  if (!GPS::getInstance().sendBinary(class_id, message_id, payload)) {
    return fail("binary uart write failed");
  }
  printf("sent: binary %02X %02X, payload %u\n", class_id, message_id,
         static_cast<unsigned>(payload.size()));
  return 0;
}

int gpsAid(void) {
  if (!GPS::getInstance().sendAidIni()) {
    return fail("no valid cached fix or assistance is off");
  }
  printf("sent: AID-INI\n");
  return 0;
}

int gpsConfig(void) {
  const auto status = GPS::getInstance().getConfigStatus();
  if (status.empty()) {
    printf("config: empty\n");
    return 0;
  }
  for (const auto &entry : status) {
    printf("config: class=%02X id=%02X state=%s attempts=%u\n", entry.class_id, entry.message_id,
           GPS::configStateName(entry.state), entry.attempts);
  }
  return 0;
}

/** Printable name of a receiver power policy. */
const char *gpsPowerPolicyName(uint8_t policy) {
  switch (policy) {
    case GPS::POWER_ALWAYS_ON:
      return "always_on";
    case GPS::POWER_STANDBY:
      return "standby";
    case GPS::POWER_RAIL_CYCLE:
      return "rail_cycle";
    default:
      return "unknown";
  }
  return "unknown";
}

const char *gpsFixStateName(GPS::Fix fix) {
  switch (fix) {
    case GPS::Fix::LIVE:
      return "live";
    case GPS::Fix::HELD:
      return "held";
    case GPS::Fix::NONE:
      return "none";
  }
  return "none";
}

int gpsStatus(void) {
  auto &gps = GPS::getInstance();
  const auto status = gps.getStatusSnapshot();
  // one snapshot carries the cycle state and its retry count together, so the
  // two can never be reported torn across separate snapshot loads
  const auto receiver = gps.getReceiverStatus();

  printf("enabled: %s\n", boolStr(gps.isEnabled()));
  printf("receiver: %s\n", GPS::receiverStateName(gps.getReceiverState()));
  // The identification result, on the command every backend shares, so a text
  // part reports where the u-blox one already did.
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  printf("backend: %s\n", GPS::backendName(gps.getBackend()));
#endif
  printf("detected_baud: %lu\n", static_cast<unsigned long>(gps.getDetectedBaud()));
  printf("fix: %s\n", boolStr(status.fix));
  printf("satellites: %lu\n", static_cast<unsigned long>(status.satellites));
  printf("lat: %.5f\n", status.latitude);
  printf("lon: %.5f\n", status.longitude);
  printf("alt: %.2f\n", status.altitude);
  printf("age: %lu\n", static_cast<unsigned long>(status.location_age));
  printf("date: %04u-%02u-%02u\n", status.year, status.month, status.day);
  printf("time: %02u:%02u:%02u\n", status.hour, status.minute, status.second);
  printf("chars: %lu\n", static_cast<unsigned long>(status.chars_processed));
  printf("sentences: %lu\n", static_cast<unsigned long>(status.sentences_passed));
  printf("degraded: %s\n", boolStr(receiver.degraded));
  printf("retries: %lu\n", static_cast<unsigned long>(receiver.retries));

  // Receiver state, the half of the picture the fix snapshot does not carry.
  // The GPS Data page shows a two row summary of this; the console is where the
  // whole struct is readable, and where a bench check can script it.
  printf("source: %s\n", GPS::sourceName(gps.getSource()));
  printf("cycle: %s\n", receiver.cycle_state);
  printf("policy: %s\n", gpsPowerPolicyName(receiver.power_policy));
  printf("duty: %u\n", static_cast<unsigned>(receiver.duty_seconds));
  printf("rate: %u\n", static_cast<unsigned>(receiver.rate_ms));
  if (receiver.have_sentence) {
    printf("sentence_age: %lu\n", static_cast<unsigned long>(receiver.last_sentence_age_ms));
  } else {
    printf("sentence_age: none\n");
  }
  printf("assist: %u\n", static_cast<unsigned>(receiver.aid_mode));
  printf("assist_cache: %s\n", boolStr(receiver.aid_cache_valid));

  printf("fix_state: %s\n", gpsFixStateName(gps.getFix()));
  printf("hold: %lu\n", static_cast<unsigned long>(gps.getHoldLimitMs()));
  printf("hold_remaining: %lu\n", static_cast<unsigned long>(gps.getHoldRemainingMs()));

  printf("raw: %s\n", boolStr(g_GPSRaw.load()));
  printf("raw_hex: %s\n", boolStr(g_GPSRawHex.load()));
  return 0;
}

const char *timeSourceName(TimeSource source) {
  switch (source) {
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

const char *timezoneSourceName(Timezone::Source source) {
  switch (source) {
    case Timezone::Source::MANUAL:
      return "manual";
    case Timezone::Source::GPS:
      return "gps";
    default:
      return "utc";
  }
}

int cmdTime(int argc, char **argv) {
  auto &keeper = TimeKeeper::getInstance();
  if ((argc >= 2) && (strcmp(argv[1], "flush") == 0)) {
    if (argc != 2) {
      return fail("usage: time flush");
    }
    keeper.flush();
    printf("time: flushed\n");
    return 0;
  }
  if ((argc >= 2) && (strcmp(argv[1], "status") != 0)) {
    return fail("usage: time status | flush");
  }
  (void)Timezone::service(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL));
  const auto status = keeper.status();
  printf("valid: %s\n", boolStr(status.valid));
  printf("epoch_us: %llu\n", static_cast<unsigned long long>(status.epoch_us));
  printf("uncertainty_ms: %lu\n", static_cast<unsigned long>(status.uncertainty_ms));
  printf("source: %s\n", timeSourceName(status.source));
  printf("rtc: %s\n", boolStr(status.rtc_available));
  printf("rtc_battery_backed: %s\n", boolStr(status.rtc_battery_backed));
  printf("nvs_writes: %lu\n", static_cast<unsigned long>(status.nvs_write_count));

  const Timezone::Id zone = Timezone::current();
  const Timezone::Id selection = Timezone::selection();
  printf("timezone: %s\n", Timezone::name(zone));
  printf("timezone_selection: %s\n", Timezone::name(selection));
  printf("timezone_source: %s\n", timezoneSourceName(Timezone::source()));
  printf("timezone_derived: %s\n", Timezone::name(Timezone::derived()));
  printf("tzdata: %s\n", Timezone::tzdataVersion());
  if (status.valid) {
    const time_t seconds = static_cast<time_t>(status.epoch_us / 1000000ULL);
    struct tm utc = {};
    if (gmtime_r(&seconds, &utc) != nullptr) {
      printf("utc: %04u-%02u-%02u %02u:%02u:%02u\n", static_cast<unsigned>(utc.tm_year + 1900),
             static_cast<unsigned>(utc.tm_mon + 1), static_cast<unsigned>(utc.tm_mday),
             static_cast<unsigned>(utc.tm_hour), static_cast<unsigned>(utc.tm_min),
             static_cast<unsigned>(utc.tm_sec));
    } else {
      printf("utc: unavailable\n");
    }

    Timezone::local_t local = {};
    if (Timezone::toLocal(status.epoch_us, local)) {
      const int offset = local.offset_minutes;
      const char sign = offset < 0 ? '-' : '+';
      const int magnitude = offset < 0 ? -offset : offset;
      printf("local: %04u-%02u-%02u %02u:%02u:%02u %c%02d:%02d %s\n",
             static_cast<unsigned>(local.year), static_cast<unsigned>(local.month),
             static_cast<unsigned>(local.day), static_cast<unsigned>(local.hour),
             static_cast<unsigned>(local.minute), static_cast<unsigned>(local.second), sign,
             magnitude / 60, magnitude % 60, Timezone::name(zone));
      printf("tz_offset_minutes: %d\n", static_cast<int>(local.offset_minutes));
      printf("tz_standard_offset_minutes: %d\n", static_cast<int>(local.standard_offset_minutes));
      printf("dst: %s\n", boolStr(local.dst));
    } else {
      printf("local: unavailable\n");
    }
  } else {
    printf("utc: unavailable\n");
    printf("local: unavailable\n");
  }
  return 0;
}

int gpsSats(int argc, char **argv) {
  auto &gps = GPS::getInstance();

  if (argc >= 2) {
    bool value = false;
    if (!parseBool(argv[1], value)) {
      return fail("usage: gps sats [on | off]");
    }
    gps.setSatelliteCapture(value);
    printf("sats capture: %s\n", boolStr(value));
    return 0;
  }

  const auto report = gps.getSatelliteReport();
  printf("sats in view: %u\n", static_cast<unsigned>(report.in_view));
  printf("sats used: %u\n", static_cast<unsigned>(report.used));
  if (report.dop.valid) {
    printf("fix type: %u\n", report.dop.fix_type);
    printf("dop: pdop %.1f hdop %.1f vdop %.1f\n", report.dop.pdop, report.dop.hdop,
           report.dop.vdop);
  }
  for (const auto &sat : report.satellites) {
    printf("sat: sys=%u prn=%u elev=%u az=%u cn0=%u used=%s\n", sat.constellation, sat.prn,
           sat.elevation, sat.azimuth, sat.snr, boolStr(sat.used));
  }
  if (report.satellites.empty()) {
    printf("sats: none (enable with 'gps sats on')\n");
  }
  return 0;
}

int gpsPlatform(const char *text) {
  char *end = nullptr;
  const unsigned long value = strtoul(text, &end, 0);
  if ((end == text) || (*end != '\0') || (value > 4)) {
    return fail("usage: gps platform 0 (off), 1 portable, 2 stationary, 3 pedestrian, 4 vehicle");
  }
  Settings::save<Settings::GPS_PLATFORM>(static_cast<uint8_t>(value));
  UI::sendRequest(UI::Request::GPS_RELOAD, 0);
  printf("saved: gps_plat %lu\n", value);
  printf("note: dyModel effect is unverified on this receiver, hardware-tuning-pending\n");
  return 0;
}

int gpsMonHw(void) {
  auto &gps = GPS::getInstance();
  gps.pollMonHw();

  // The GPS task parses the reply on its own pass, so an immediate read races
  // the first response. Wait up to 1.5 s for it instead of telling the user to
  // retry a command that would clear the next reply too.
  auto report = gps.getMonHw();
  for (int attempt = 0; (attempt < 150) && !report.have; attempt++) {
    vTaskDelay(pdMS_TO_TICKS(10));
    report = gps.getMonHw();
  }
  if (!report.have) {
    printf("monhw: polled, no response within 1.5 s\n");
    return 0;
  }
  if (!report.hw.valid) {
    printf("monhw: response shorter than 56 bytes; decoded fields are unavailable\n");
  } else {
    printf("monhw: noise=%lu agc=%u antenna=%u jam=%lu\n",
           static_cast<unsigned long>(report.hw.noise), report.hw.agc, report.hw.antenna_status,
           static_cast<unsigned long>(report.hw.jam_indicator));
  }
  printf("monhw raw:");
  for (size_t i = 0; i < report.raw_length; i++) {
    printf(" %02X", report.raw[i]);
  }
  printf("\n");
  printf(
      "note: MON-HW offsets follow CASIC 2.14.2 and the layout is live-confirmed on the "
      "AT6668; antenna and jam bit meanings still need a qualified antenna test\n");
  return 0;
}

const char *gpsSosRestoreName(uint8_t value) {
  switch (value) {
    case Ubx::SOS_RESTORE_UNKNOWN:
      return "unknown";
    case Ubx::SOS_RESTORE_FAILED:
      return "failed";
    case Ubx::SOS_RESTORE_OK:
      return "restored";
    case Ubx::SOS_RESTORE_NONE:
      return "none";
    default:
      return "not reported";
  }
}

/** Signal bands a UBX receiver implements, for the receiver report. */
const char *gpsBandName(uint8_t bands) {
#if FURBLE_GPS_L5
  if ((bands & Ubx::BAND_L5) != 0) {
    return "L1 and L5";
  }
#endif
  return (bands & Ubx::BAND_L1) != 0 ? "L1" : "unknown";
}

/** Firmware family furble named from MON-VER. */
const char *gpsFamilyName(uint8_t family) {
  switch (family) {
    case Ubx::FAMILY_M10:
      return "M10 (SPG 5.10, L1 only)";
#if FURBLE_GPS_L5
    case Ubx::FAMILY_F10:
      return "F10 (SPG 6.00, L1 and L5)";
#endif
    default:
      return "unidentified";
  }
}

const char *gpsPsmName(uint8_t psm) {
  switch (psm) {
    case Ubx::PSM_CYCLIC:
      return "cyclic";
    case Ubx::PSM_ON_OFF:
      return "on/off";
    default:
      return "off";
  }
}

/**
 * The u-blox receiver: identity from MON-VER, the NAV-PVT fix and accuracy,
 * the configuration that was sent and read back, power save, the backup
 * state and the constellations of one NAV-SAT poll.
 */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
/** Printable name of a vendor text dialect. */
const char *gpsTextDialectName(GpsText::Dialect dialect) {
  switch (dialect) {
    case GpsText::Dialect::QUECTEL:
      return "quectel";
    case GpsText::Dialect::UNICORE:
      return "unicore";
    case GpsText::Dialect::NONE:
      break;
  }
  return "none";
}

/**
 * The vendor text receiver: identity from $PQTMVERNO or $PDTINFO, what the last
 * configuration sent, and how every command ended. The text twin of gpsUbx().
 */
int gpsText(void) {
  auto &gps = GPS::getInstance();
  const auto backend = gps.getBackend();
  printf("backend: %s\n", GPS::backendName(backend));
  const auto text = gps.getTextStatus();
  const GpsText::Dialect dialect = (backend == GPS::backend_t::QUECTEL) ? GpsText::Dialect::QUECTEL
                                   : (backend == GPS::backend_t::UNICORE)
                                       ? GpsText::Dialect::UNICORE
                                       : GpsText::Dialect::NONE;
  printf("dialect: %s\n", gpsTextDialectName(dialect));
  printf("model: %s\n", text.model.empty() ? "unknown" : text.model.c_str());
  printf("firmware: %s\n", text.firmware.empty() ? "unknown" : text.firmware.c_str());
  if (text.configured) {
    printf("gnss: 0x%02x%s\n", text.gnss, text.gnss_refused ? " (refused, receiver default)" : "");
    printf("rate_ms: %u%s\n", static_cast<unsigned>(text.rate_ms),
           text.rate_refused ? " (refused, out of range)" : "");
    printf("sbas: %s%s\n", boolStr(text.sbas),
           text.sbas_refused ? " (refused in this navigation mode)" : "");
    printf("sentences: %u%s\n", static_cast<unsigned>(text.sentences),
           text.sentences_set ? "" : " (left alone)");
    // Three states each, because "sent" is wrong when the setting asked for
    // nothing: a value of 0 means no command carried it.
    const char *platform = "not requested";
    if (text.platform_refused) {
      platform = "refused";
    } else if (text.platform != 0) {
      platform = "sent";
    }
    const char *standby =
        text.psm_refused ? "refused" : ((text.standby == 1) ? "sent" : "not requested");
    printf("platform: %s\n", platform);
    printf("standby: %s\n", standby);
  } else {
    printf("configured: no\n");
  }
  printf("save: %s\n", (text.save == 1) ? "saved" : (text.save == 2) ? "refused" : "not tried");
  // The two session bounds on the read-back (plan 388, fourth follow-up).
  printf("readback: %s\n", text.readback_off ? "off" : "on");
  printf("flash: %s\n", text.flash_off ? "stopped" : "allowed");
  printf("standby_state: %s\n", (text.standby == 1)   ? "sent"
                                : (text.standby == 2) ? "refused"
                                                      : "not tried");
  printf("acks: %lu\n", static_cast<unsigned long>(text.acks));
  printf("naks: %lu\n", static_cast<unsigned long>(text.naks));
  printf("timeouts: %lu\n", static_cast<unsigned long>(text.timeouts));
  printf("last: %s %s\n", GpsText::opName(static_cast<GpsText::Op>(text.last_op)),
         GpsText::verdictName(static_cast<GpsText::Verdict>(text.last_verdict)));
  return 0;
}
#endif  // FURBLE_GPS_TEXT

int gpsUbx(void) {
  auto &gps = GPS::getInstance();
  printf("backend: %s\n", GPS::backendName(gps.getBackend()));
  if (gps.getBackend() != GPS::backend_t::UBX) {
    printf("ubx: no u-blox receiver identified\n");
    return 0;
  }
  gps.pollUbxSatellites();
  // The GPS task parses the answer on its own pass, as for MON-HW.
  auto ubx = gps.getUbxStatus();
  for (int attempt = 0; (attempt < 150) && !ubx.have_sat; attempt++) {
    vTaskDelay(pdMS_TO_TICKS(10));
    ubx = gps.getUbxStatus();
  }
  printf("module: %s\n", ubx.module.empty() ? "unknown" : ubx.module.c_str());
  printf("firmware: %s\n", ubx.firmware.empty() ? ubx.software.c_str() : ubx.firmware.c_str());
  printf("protocol: %s\n", ubx.protocol.empty() ? "unknown" : ubx.protocol.c_str());
  printf("hardware: %s\n", ubx.hardware.c_str());
#if FURBLE_GPS_L5
  // The bands are a receiver capability, so they are reported before the
  // configuration that follows from them.
  printf("family: %s\n", gpsFamilyName(ubx.family));
  printf("bands: %s (%s)\n", gpsBandName(ubx.bands),
         ubx.bands_probed ? "asked the receiver" : "MON-VER only, no L5 key written");
  printf("power_save_supported: %s\n", boolStr(ubx.psm_supported));
#endif
  if (ubx.have_pvt) {
    printf("pvt_fix: %u\n", static_cast<unsigned>(ubx.pvt.fixType));
    printf("pvt_sats: %u\n", static_cast<unsigned>(ubx.pvt.numSV));
    printf("pvt_age: %lu\n", static_cast<unsigned long>(ubx.pvt_age_ms));
    printf("hacc_m: %.2f\n", ubx.pvt.hAcc / 1000.0);
    printf("vacc_m: %.2f\n", ubx.pvt.vAcc / 1000.0);
    printf("tacc_ns: %lu\n", static_cast<unsigned long>(ubx.pvt.tAcc));
    printf("psm_state: %u\n", static_cast<unsigned>(ubx.pvt.psmState()));
  } else {
    printf("pvt_fix: none\n");
  }
  printf("config_verified: %s\n", (ubx.config_verified == 1)   ? "yes"
                                  : (ubx.config_verified == 2) ? "no"
                                                               : "pending");
  printf("naks: %lu\n", static_cast<unsigned long>(ubx.naks));
  if (ubx.configured) {
    printf("gnss: 0x%02x%s\n", ubx.gnss, ubx.gnss_refused ? " (refused, receiver default)" : "");
    printf("rate_ms: %u%s\n", static_cast<unsigned>(ubx.rate_ms),
           ubx.rate_clamped ? " (clamped to the receiver limit)" : "");
    printf("power_save: %s%s%s\n", gpsPsmName(ubx.psm),
           ubx.psm_refused ? " (refused with BeiDou B1C)" : "",
           ubx.psm_unsupported ? " (not implemented on this receiver)" : "");
    printf("assistnow_autonomous: %s\n", boolStr(ubx.ana));
#if FURBLE_GPS_L5
    printf("l5_signals: %s%s\n", ubx.l5_written ? "written" : "not written",
           ubx.l5_refused ? " (refused by the receiver, stayed on L1)" : "");
    if (ubx.b1i_refused) {
      printf("beidou_b1i: not written, a dual-band receiver has B1C and B2a only\n");
    }
#endif
  }
  printf("backup_supply: %s\n", boolStr(ubx.backup_supply));
  printf("sos_restore: %s\n", gpsSosRestoreName(ubx.sos_restore));
  printf("sos_backup: %s\n", (ubx.sos_backup == 1)   ? "saved"
                             : (ubx.sos_backup == 2) ? "refused"
                                                     : "not tried");
  if (ubx.have_sat) {
    // gnssId per the interface description: GPS, SBAS, Galileo, BeiDou, IMES,
    // QZSS, GLONASS.
    static constexpr const char *NAMES[] = {"gps",  "sbas", "galileo", "beidou",
                                            "imes", "qzss", "glonass"};
    for (size_t id = 0; id < ubx.sat_view.size(); id++) {
      if (ubx.sat_view[id] != 0) {
        printf("sats.%s: %u used of %u\n", NAMES[id], static_cast<unsigned>(ubx.sat_used[id]),
               static_cast<unsigned>(ubx.sat_view[id]));
      }
    }
  } else {
    printf("sats: no NAV-SAT answer within 1.5 s\n");
  }
  return 0;
}

int cmdGPS(int argc, char **argv) {
  if (argc < 2) {
    return gpsStatus();
  }

  bool value = false;

  if (parseBool(argv[1], value)) {
    Settings::save<Settings::GPS>(value);
    return sendRequest(UI::Request::GPS_RELOAD, 0, value ? "gps on" : "gps off");
  }

  if (!strcmp(argv[1], "raw")) {
    if (argc == 2) {
      printf("raw: %s\n", boolStr(g_GPSRaw.load()));
      printf("raw_hex: %s\n", boolStr(g_GPSRawHex.load()));
      return 0;
    }
    if (!strcmp(argv[2], "send")) {
      if (argc < 4) {
        return fail("usage: gps raw send <hex bytes>");
      }
      std::vector<uint8_t> bytes;
      for (int i = 3; i < argc; i++) {
        uint8_t byte;
        if (!parseHexByte(argv[i], byte)) {
          return fail("raw payload must contain hex bytes");
        }
        bytes.push_back(byte);
      }
      if (bytes.size() > 256) {
        return fail("raw payload is limited to 256 bytes");
      }
      if (!GPS::getInstance().sendRaw(bytes.data(), bytes.size())) {
        return fail("raw uart write failed");
      }
      printf("sent: raw %u bytes\n", static_cast<unsigned>(bytes.size()));
      return 0;
    }
    if (!strcmp(argv[2], "hex")) {
      if ((argc < 4) || !parseBool(argv[3], value)) {
        return fail("usage: gps raw hex on | off");
      }
      g_GPSRawHex.store(value);
      printf("raw_hex: %s\n", boolStr(g_GPSRawHex.load()));
      return 0;
    }
    if (!parseBool(argv[2], value)) {
      return fail("usage: gps raw on | off | hex on | off | send <hex bytes>");
    }
    g_GPSRaw.store(value);
    printf("raw: %s\n", boolStr(g_GPSRaw.load()));
    return 0;
  }

  if (!strcmp(argv[1], "send")) {
    if (argc < 3) {
      return fail("usage: gps send <body>, for example gps send PCAS12,10");
    }
    return gpsSend(argv[2]);
  }

  if (!strcmp(argv[1], "binary")) {
    return gpsBinarySend(argc - 1, argv + 1);
  }

  if (!strcmp(argv[1], "config")) {
    return gpsConfig();
  }

  if (!strcmp(argv[1], "aid")) {
    return gpsAid();
  }

  if (!strcmp(argv[1], "sats")) {
    return gpsSats(argc - 1, argv + 1);
  }

  if (!strcmp(argv[1], "platform")) {
    if (argc < 3) {
      return fail("usage: gps platform 0..4");
    }
    return gpsPlatform(argv[2]);
  }

  if (!strcmp(argv[1], "monhw")) {
    return gpsMonHw();
  }

  if (!strcmp(argv[1], "ubx")) {
    return gpsUbx();
  }

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (!strcmp(argv[1], "text")) {
    return gpsText();
  }
#endif

  if (!strcmp(argv[1], "power")) {
    if ((argc < 3) || !parseBool(argv[2], value)) {
      return fail("usage: gps power on | off");
    }
    return sendRequest(UI::Request::GPS_POWER, value, value ? "gps power on" : "gps power off");
  }

  return fail(
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
      "expected on, off, raw, send, binary, config, aid, sats, platform, monhw, ubx, text or "
      "power");
#else
      "expected on, off, raw, send, binary, config, aid, sats, platform, monhw, ubx or power");
#endif
}

void cmdPowerStats(void) {
  auto &power = Power::getInstance();

  for (size_t n = 0; n < Power::LOCK_COUNT; n++) {
    const auto type = static_cast<Power::LockType>(n);
    const auto stats = power.getStats(type);
    const char *name = power.getName(type);

    printf("lock.%s.held: %lu\n", name, static_cast<unsigned long>(stats.count));
    printf("lock.%s.acquires: %lu\n", name, static_cast<unsigned long>(stats.totalAcquires));
    printf("lock.%s.held_ms: %llu\n", name,
           static_cast<unsigned long long>(stats.totalHeldUs / 1000));

    for (const auto &owner : stats.owners) {
      if ((owner.owner != nullptr) && (owner.acquires > 0)) {
        printf("lock.%s.owner.%s: %lu\n", name, owner.owner,
               static_cast<unsigned long>(owner.acquires));
      }
    }
  }

  Platform::getInstance().dumpPMLocks();
}

float powerLogDrainPercentPerHour(const Platform::battery_sample_t &sample, uint64_t nowUs) {
  const uint64_t elapsedUs = nowUs - g_PowerLog.startUs;
  if (elapsedUs == 0) {
    return 0;
  }

  const float elapsedHours = static_cast<float>(elapsedUs) / 3600000000.0f;
  return (g_PowerLog.startLevel - sample.meanLevel) / elapsedHours;
}

void printPowerLogLine(uint64_t nowUs) {
  auto &platform = Platform::getInstance();
  const auto &caps = platform.getBatteryCaps();
  const auto sample = platform.getBatterySample();
  const auto pm = platform.getPMConfig();

  printf("powerlog: %llu,", static_cast<unsigned long long>(nowUs / 1000000ULL));
  if (caps.voltage) {
    printf("%u,", static_cast<unsigned>(sample.battery.voltage));
  } else {
    printf("na,");
  }
  printf("%u,", static_cast<unsigned>(sample.displayLevel));

  bool runtimeKnown = false;
  float runtimeMinutes = 0;
  if (caps.current) {
    const float drainMa = sample.meanCurrent;
    printf("%ld,%.1f,%.1f,", static_cast<long>(sample.battery.current), sample.meanCurrent,
           drainMa);
    if (!sample.battery.charging && (drainMa < -1.0f)) {
      const float remainingMah = platform.getBatteryCapacity() * (sample.meanLevel / 100.0f);
      runtimeMinutes = (remainingMah / -drainMa) * 60.0f;
      runtimeKnown = true;
    }
  } else {
    const float drainPercent = powerLogDrainPercentPerHour(sample, nowUs);
    printf("na,na,%.2f,", drainPercent);
    if (drainPercent > 0) {
      runtimeMinutes = (sample.meanLevel / drainPercent) * 60.0f;
      runtimeKnown = true;
    }
  }

  if (runtimeKnown) {
    printf("%.1f,", runtimeMinutes);
  } else {
    printf("na,");
  }
  printf("%u\n", static_cast<unsigned>(pm.max_freq_mhz));
}

void powerLogTick(void) {
  if (!g_PowerLog.active) {
    return;
  }

  const uint64_t nowUs = static_cast<uint64_t>(esp_timer_get_time());
  if (nowUs < g_PowerLog.nextUs) {
    return;
  }

  g_PowerLog.nextUs = nowUs + g_PowerLog.intervalUs;
  printPowerLogLine(nowUs);
  fflush(stdout);
}

int cmdPower(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: power stats | log <seconds> | log off | off");
  }

  if (!strcmp(argv[1], "off")) {
    if (argc != 2) {
      return fail("usage: power off");
    }
#if defined(FURBLE_NO_DISPLAY)
    // doPowerOff() releases the shutter, stops the intervalometer and tears
    // the link down before the PMIC call, and all of that lives on the UI task.
    return fail("not supported in this build");
#else
    // The rail goes with the request, so flush the acknowledgement immediately
    // after queueing it. Printing first would claim success even when the
    // queue refused.
    if (!UI::sendRequest(UI::Request::POWER_OFF, 0)) {
      return fail("ui request queue unavailable");
    }
    printf("queued: power off\n");
    fflush(stdout);
    return 0;
#endif
  }

  if (!strcmp(argv[1], "stats")) {
    if (argc != 2) {
      return fail("usage: power stats");
    }
    cmdPowerStats();
    return 0;
  }

  if (!strcmp(argv[1], "log")) {
    if (argc < 3) {
      return fail("usage: power log <seconds> | off");
    }

    if (!strcmp(argv[2], "off")) {
      if (argc != 3) {
        return fail("usage: power log <seconds> | off");
      }
      g_PowerLog.active = false;
      printf("powerlog: off\n");
      return 0;
    }

    if (argc != 3) {
      return fail("usage: power log <seconds> | off");
    }

    char *end = nullptr;
    unsigned long seconds = strtoul(argv[2], &end, 10);
    if ((end == argv[2]) || (*end != '\0') || (seconds == 0) || (seconds > 86400)) {
      return fail("expected an interval from 1 to 86400 seconds or off");
    }

    const auto sample = Platform::getInstance().getBatterySample();
    const uint64_t nowUs = static_cast<uint64_t>(esp_timer_get_time());
    g_PowerLog.active = true;
    g_PowerLog.intervalUs = static_cast<uint64_t>(seconds) * 1000000ULL;
    g_PowerLog.nextUs = nowUs + g_PowerLog.intervalUs;
    g_PowerLog.startUs = nowUs;
    g_PowerLog.startLevel = sample.meanLevel;

    const auto &caps = Platform::getInstance().getBatteryCaps();
    if (caps.current) {
      printf(
          "powerlog: timestamp_s,voltage_mv,level_pct,current_ma,current_ewma_ma,"
          "drain_ma,runtime_min,cpu_freq_mhz\n");
    } else {
      printf(
          "powerlog: timestamp_s,voltage_mv,level_pct,current_ma,current_ewma_ma,"
          "drain_pct_per_h,runtime_min,cpu_freq_mhz\n");
    }
    printf("powerlog: interval_s: %lu\n", seconds);
    return 0;
  }

  return fail("expected stats, log or off");
}

#if !defined(FURBLE_NO_DISPLAY)
constexpr size_t MAX_TASK_SNAPSHOT = 24;

/**
 * Heap-backed TaskStatus_t snapshot.
 *
 * Two 24-entry arrays cost about 2 KiB on the console stack, which was the
 * deepest command on the 8 KiB console task. The command is diagnostic and
 * runs rarely, so the arrays live in PSRAM where the board has it and fall
 * back to internal heap otherwise. That keeps the console stack at 6 KiB.
 */
struct TaskSnapshot {
  TaskStatus_t *entries = nullptr;

  TaskSnapshot(void) {
#if defined(CONFIG_SPIRAM)
    entries = static_cast<TaskStatus_t *>(heap_caps_malloc(MAX_TASK_SNAPSHOT * sizeof(TaskStatus_t),
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#endif
    if (entries == nullptr) {
      entries = static_cast<TaskStatus_t *>(heap_caps_malloc(
          MAX_TASK_SNAPSHOT * sizeof(TaskStatus_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
  }

  ~TaskSnapshot(void) { heap_caps_free(entries); }

  TaskSnapshot(const TaskSnapshot &) = delete;
  TaskSnapshot &operator=(const TaskSnapshot &) = delete;
};

int cmdPerfTasks(void) {
  TaskSnapshot beforeSnapshot;
  TaskSnapshot afterSnapshot;
  if ((beforeSnapshot.entries == nullptr) || (afterSnapshot.entries == nullptr)) {
    return fail("not enough heap for the task snapshot");
  }
  TaskStatus_t *before = beforeSnapshot.entries;
  TaskStatus_t *after = afterSnapshot.entries;
  uint32_t beforeTotal = 0;
  uint32_t afterTotal = 0;

  // uxTaskGetSystemState() returns 0 when the array is too small to hold every
  // task, so a zero count while tasks exist means the snapshot overflowed. The
  // old count >= MAX_TASK_SNAPSHOT guard never fired in that case and the
  // command silently reported a count of 0 instead of an error.
  const UBaseType_t beforeCount = uxTaskGetSystemState(before, MAX_TASK_SNAPSHOT, &beforeTotal);
  if (beforeCount == 0 && uxTaskGetNumberOfTasks() > 0) {
    return fail("more than 24 tasks, increase the perf snapshot size");
  }

  vTaskDelay(pdMS_TO_TICKS(1000));

  const UBaseType_t afterCount = uxTaskGetSystemState(after, MAX_TASK_SNAPSHOT, &afterTotal);
  if (afterCount == 0 && uxTaskGetNumberOfTasks() > 0) {
    return fail("more than 24 tasks, increase the perf snapshot size");
  }

  const uint32_t totalDelta = afterTotal - beforeTotal;
  printf("perf.tasks.window_ms: 1000\n");
  printf("perf.tasks.count: %u\n", static_cast<unsigned>(afterCount));

  for (UBaseType_t n = 0; n < afterCount; n++) {
    const TaskStatus_t *old = nullptr;
    for (UBaseType_t previous = 0; previous < beforeCount; previous++) {
      if (before[previous].xTaskNumber == after[n].xTaskNumber) {
        old = &before[previous];
        break;
      }
    }
    if (old == nullptr) {
      continue;
    }

    const uint32_t runtimeDelta = after[n].ulRunTimeCounter - old->ulRunTimeCounter;
    const double cpu = (totalDelta == 0) ? 0.0 : (runtimeDelta * 100.0) / totalDelta;
    const char *name = (after[n].pcTaskName != nullptr) ? after[n].pcTaskName : "unknown";
    const uint32_t stackBytes =
        static_cast<uint32_t>(after[n].usStackHighWaterMark * sizeof(StackType_t));

    printf("task.%s.priority: %u\n", name, static_cast<unsigned>(after[n].uxCurrentPriority));
    printf("task.%s.cpu_pct: %.1f\n", name, cpu);
    printf("task.%s.stack_high_watermark: %lu\n", name, static_cast<unsigned long>(stackBytes));
  }

  return 0;
}

void printHeapCapability(const char *name, uint32_t capabilities) {
  multi_heap_info_t info = {};
  heap_caps_get_info(&info, capabilities);

  printf("heap.%s.free: %lu\n", name, static_cast<unsigned long>(info.total_free_bytes));
  printf("heap.%s.largest_block: %lu\n", name, static_cast<unsigned long>(info.largest_free_block));
  printf("heap.%s.minimum_free: %lu\n", name, static_cast<unsigned long>(info.minimum_free_bytes));
}

int cmdPerfHeap(void) {
  printHeapCapability("internal", MALLOC_CAP_INTERNAL);
  printHeapCapability("dma", MALLOC_CAP_DMA);
#if defined(CONFIG_SPIRAM)
  printHeapCapability("spiram", MALLOC_CAP_SPIRAM);
#endif
  return 0;
}

int cmdPerfLVGL(int argc, char **argv) {
#if defined(FURBLE_NO_DISPLAY)
  // LVGL stats and the overlay only exist in the display build.
  (void)argc;
  (void)argv;
  return fail("not supported in this build");
#else
  if (argc == 2) {
    return sendPrintingRequest(UI::Request::PERF, -1);
  }

  if ((argc == 4) && !strcmp(argv[2], "overlay")) {
    bool value = false;
    if (!parseBool(argv[3], value)) {
      return fail("usage: perf lvgl overlay on | off");
    }
    return sendRequest(UI::Request::PERF, value ? 1 : 0,
                       value ? "perf lvgl overlay on" : "perf lvgl overlay off");
  }

  return fail("usage: perf lvgl | perf lvgl overlay on | off");
#endif
}

int cmdPerf(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: perf tasks | heap | lvgl [overlay on | off]");
  }

  if (!strcmp(argv[1], "tasks")) {
    return (argc == 2) ? cmdPerfTasks() : fail("usage: perf tasks");
  }
  if (!strcmp(argv[1], "heap")) {
    return (argc == 2) ? cmdPerfHeap() : fail("usage: perf heap");
  }
  if (!strcmp(argv[1], "lvgl")) {
#if !defined(CONFIG_LV_USE_PERF_MONITOR)
    return fail("LVGL performance monitor is not enabled");
#else
    return cmdPerfLVGL(argc, argv);
#endif
  }

  return fail("expected tasks, heap or lvgl");
}
#else
int cmdPerfTasks(void) {
  return fail("not supported in headless build");
}

int cmdPerfHeap(void) {
  return fail("not supported in headless build");
}

int cmdPerf(int argc, char **argv) {
  (void)argc;
  (void)argv;
  return fail("not supported in headless build");
}
#endif

#if defined(CONFIG_HEAP_TRACING_STANDALONE)
constexpr unsigned long HEAP_TRACE_DEFAULT_RECORDS = 100;
constexpr unsigned long HEAP_TRACE_MAX_RECORDS = 1000;
// The record buffer stays allocated after 'stop' so 'dump' can read it, and is
// replaced on the next 'start'. It lives in internal RAM, where the heap
// tracer keeps its records.
heap_trace_record_t *g_HeapTraceRecords = nullptr;
bool g_HeapTraceRunning = false;

int heapTraceStart(unsigned long records) {
  if (g_HeapTraceRunning) {
    return fail("heap trace is already running; stop it first");
  }
  const size_t bytes = records * sizeof(heap_trace_record_t);
  heap_caps_free(g_HeapTraceRecords);
  g_HeapTraceRecords = nullptr;
  // Every sdkconfig aborts on a failed allocation, so admit the buffer only
  // when the largest internal block holds it with room to spare.
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (largest < (bytes * 2)) {
    printf("error: %lu records need %lu bytes; largest internal block is %lu\n", records,
           static_cast<unsigned long>(bytes), static_cast<unsigned long>(largest));
    g_CommandReported = true;
    return 1;
  }
  g_HeapTraceRecords = static_cast<heap_trace_record_t *>(
      heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  esp_err_t err = heap_trace_init_standalone(g_HeapTraceRecords, records);
  if (err == ESP_OK) {
    err = heap_trace_start(HEAP_TRACE_LEAKS);
  }
  if (err != ESP_OK) {
    heap_caps_free(g_HeapTraceRecords);
    g_HeapTraceRecords = nullptr;
    printf("error: heap trace start failed: %s (0x%x)\n", esp_err_to_name(err),
           static_cast<unsigned>(err));
    g_CommandReported = true;
    return 1;
  }
  g_HeapTraceRunning = true;
  printf("heap_trace: started, %lu records, %lu bytes\n", records,
         static_cast<unsigned long>(bytes));
  return 0;
}

int cmdHeap(int argc, char **argv) {
  static constexpr char USAGE[] = "usage: heap trace start [records] | stop | dump";
  if ((argc < 3) || (strcmp(argv[1], "trace") != 0)) {
    return fail(USAGE);
  }
  if (!strcmp(argv[2], "start")) {
    unsigned long records = HEAP_TRACE_DEFAULT_RECORDS;
    if (argc == 4) {
      char *end = nullptr;
      records = strtoul(argv[3], &end, 10);
      if ((end == argv[3]) || (*end != '\0') || (records == 0)
          || (records > HEAP_TRACE_MAX_RECORDS)) {
        return fail("records must be 1 to 1000");
      }
    } else if (argc != 3) {
      return fail(USAGE);
    }
    return heapTraceStart(records);
  }
  if ((argc == 3) && !strcmp(argv[2], "stop")) {
    if (!g_HeapTraceRunning) {
      return fail("heap trace is not running");
    }
    (void)heap_trace_stop();
    g_HeapTraceRunning = false;
    printf("heap_trace: stopped, %lu records held\n",
           static_cast<unsigned long>(heap_trace_get_count()));
    return 0;
  }
  if ((argc == 3) && !strcmp(argv[2], "dump")) {
    if (g_HeapTraceRecords == nullptr) {
      return fail("no heap trace recorded; run 'heap trace start' first");
    }
    heap_trace_dump();
    return 0;
  }
  return fail(USAGE);
}
#else
int cmdHeap(int argc, char **argv) {
  (void)argc;
  (void)argv;
  return fail("heap tracing is not enabled in this build; it is in the debug images");
}
#endif

const char *wifiStateStr(WiFi::state_t state) {
  switch (state) {
    case WiFi::STATE_DISABLED:
      return "disabled";
    case WiFi::STATE_IDLE:
      return "idle";
    case WiFi::STATE_CONNECTING:
      return "connecting";
    case WiFi::STATE_CONNECTED:
      return "connected";
  }
  return "unknown";
}

void printBssid(const WiFi::status_t &status) {
  if (!status.bssid_set) {
    printf("bssid: none\n");
    return;
  }

  printf("bssid: %02x:%02x:%02x:%02x:%02x:%02x\n", static_cast<unsigned>(status.bssid[0]),
         static_cast<unsigned>(status.bssid[1]), static_cast<unsigned>(status.bssid[2]),
         static_cast<unsigned>(status.bssid[3]), static_cast<unsigned>(status.bssid[4]),
         static_cast<unsigned>(status.bssid[5]));
}

void printTimestamp(const char *prefix, time_t timestamp) {
  if (timestamp == 0) {
    printf("%snever\n", prefix);
    return;
  }

  tm utc = {};
  if (gmtime_r(&timestamp, &utc) == nullptr) {
    printf("%sunknown\n", prefix);
    return;
  }

  printf("%s%04d-%02d-%02dT%02d:%02d:%02dZ\n", prefix, utc.tm_year + 1900, utc.tm_mon + 1,
         utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
}

void printWifiStatus(void) {
  const auto status = WiFi::getStatus();
  printf("enabled: %s\n", boolStr(status.enabled));
  printf("state: %s\n", wifiStateStr(status.state));
  printf("ssid: %s\n", status.ssid.empty() ? "unset" : status.ssid.c_str());
  printf("psk: %s\n", Settings::load<Settings::WIFI_PSK>().empty() ? "unset" : "set");
  printBssid(status);
  printf("channel: %u\n", static_cast<unsigned>(status.channel));
  if (status.connected) {
    printf("rssi: %d\n", status.rssi);
  } else {
    printf("rssi: unavailable\n");
  }
  printf("ip: %s\n", status.ip.empty() ? "none" : status.ip.c_str());
  printf("attempts: %lu\n", static_cast<unsigned long>(status.attempts));
  printf("retry_ms: %lu\n", static_cast<unsigned long>(status.retry_ms));
  printf("disconnect_reason: %u\n", static_cast<unsigned>(status.disconnect_reason));
  printf("stopped: %s\n", boolStr(status.stopped));

  auto &platform = Platform::getInstance();
  const auto &caps = platform.getBatteryCaps();
  const auto battery = platform.readBattery();
  if (caps.current) {
    printf("current: %ld mA\n", static_cast<long>(battery.current));
  } else {
    printf("current: unavailable\n");
  }

  if (battery.charging) {
    printf("estimated_runtime: charging\n");
  } else if (caps.current && caps.level && (platform.getBatteryCapacity() > 0)
             && (battery.current < -1)) {
    const float remaining = platform.getBatteryCapacity() * (battery.level / 100.0f);
    const uint32_t minutes = static_cast<uint32_t>((remaining / -battery.current) * 60.0f);
    printf("estimated_runtime: ~%luh%02lum\n", static_cast<unsigned long>(minutes / 60),
           static_cast<unsigned long>(minutes % 60));
  } else {
    printf("estimated_runtime: unknown\n");
  }
}

int cmdWiFi(int argc, char **argv) {
  if (argc < 2 || !strcasecmp(argv[1], "status")) {
    printWifiStatus();
    return 0;
  }

  if (!strcasecmp(argv[1], "set")) {
    if (argc < 4) {
      return fail("usage: wifi set ssid <ssid> | wifi set psk <psk>");
    }
    if (!strcasecmp(argv[2], "ssid")) {
      return setValue(Settings::get(Settings::WIFI_SSID), argv[3]);
    }
    if (!strcasecmp(argv[2], "psk")) {
      return setValue(Settings::get(Settings::WIFI_PSK), argv[3]);
    }
    return fail("expected ssid or psk");
  }

  if (!strcasecmp(argv[1], "enable") || !strcasecmp(argv[1], "disable")) {
    const char *value = !strcasecmp(argv[1], "enable") ? "on" : "off";
    return setValue(Settings::get(Settings::WIFI), value);
  }

  if (!strcasecmp(argv[1], "connect")) {
    if (!WiFi::connect()) {
      return fail("WiFi is disabled or the SSID is empty");
    }
    printf("queued: wifi connect\n");
    return 0;
  }

  if (!strcasecmp(argv[1], "disconnect")) {
    WiFi::disconnect();
    printf("wifi: disconnected\n");
    return 0;
  }

  if (!strcasecmp(argv[1], "forget")) {
    WiFi::forget();
    printf("wifi: credentials forgotten\n");
    return 0;
  }

  return fail("expected status, set, enable, disable, connect, disconnect or forget");
}

void printNtpStatus(void) {
  const auto status = WiFi::getStatus();
  printf("enabled: %s\n", boolStr(status.ntp_enabled));
  printf("server: %s\n", Settings::load<Settings::NTP_SERVER>().c_str());
  printf("running: %s\n", boolStr(status.ntp_running));
  printf("synced: %s\n", boolStr(status.ntp_synced));
  printTimestamp("last_sync: ", status.ntp_last_sync);
  printf("offset_us: %lld\n", static_cast<long long>(status.ntp_offset_us));
}

int cmdNtp(int argc, char **argv) {
  if (argc < 2 || !strcasecmp(argv[1], "status")) {
    printNtpStatus();
    return 0;
  }

  if (!strcasecmp(argv[1], "set")) {
    if ((argc < 4) || (strcasecmp(argv[2], "server") != 0)) {
      return fail("usage: ntp set server <host>");
    }
    return setValue(Settings::get(Settings::NTP_SERVER), argv[3]);
  }

  if (!strcasecmp(argv[1], "enable") || !strcasecmp(argv[1], "disable")) {
    const char *value = !strcasecmp(argv[1], "enable") ? "on" : "off";
    return setValue(Settings::get(Settings::NTP), value);
  }

  if (!strcasecmp(argv[1], "sync")) {
    if (!WiFi::syncNtp()) {
      return fail("NTP needs WiFi, an IP address and an enabled setting");
    }
    printf("queued: ntp sync\n");
    return 0;
  }

  return fail("expected status, set, enable, disable or sync");
}

/*
 * Status, cameras and camera control.
 */

/** Human readable last reset cause, for boot loop and crash diagnosis. */
const char *resetReasonName(int reason) {
  // Use the names pinned by this repository's ESP-IDF 5.5.3 headers. A future
  // IDF that removes them should fail the target build instead of silently
  // keeping a dead compatibility branch.
  switch (reason) {
    case ESP_RST_UNKNOWN:
      return "unknown";
    case ESP_RST_POWERON:
      return "poweron";
    case ESP_RST_EXT:
      return "external";
    case ESP_RST_SW:
      return "software";
    case ESP_RST_PANIC:
      return "panic";
    case ESP_RST_INT_WDT:
      return "int_wdt";
    case ESP_RST_TASK_WDT:
      return "task_wdt";
    case ESP_RST_WDT:
      return "other_wdt";
    case ESP_RST_DEEPSLEEP:
      return "deepsleep";
    case ESP_RST_BROWNOUT:
      return "brownout";
    case ESP_RST_SDIO:
      return "sdio";
    case ESP_RST_USB:
      return "usb_uart_chip_reset";
    case ESP_RST_JTAG:
      return "jtag";
    case ESP_RST_EFUSE:
      return "efuse";
    case ESP_RST_PWR_GLITCH:
      return "power_glitch";
    case ESP_RST_CPU_LOCKUP:
      return "cpu_lockup";
    default:
      return "other";
  }
}

int cmdMotion(int argc, char **argv) {
  auto &motion = IMU::MotionSource::getInstance();

  if ((argc == 1) || (strcmp(argv[1], "status") == 0)) {
    printf("backend: %s\n", motion.backendName());
    printf("armed: %s\n", motion.isArmed() ? "yes" : "no");
    printf("state: %s\n",
           !motion.isArmed()
               ? "inactive"
               : (motion.state() == IMU::MotionState::STATIONARY ? "stationary" : "moving"));
    printf("wake: %s\n", motion.usesInterrupt() ? "interrupt" : "polling");
    // The hardware gate's readout. "pin" is the IMU interrupt line itself, which
    // on the M5StickS3 is an internal PMIC net rather than an SoC pin, so it is
    // read from the PMIC. "edges" counts polls at which the line was found
    // asserted, from a latched flag: nothing here configures a GPIO interrupt,
    // because an interrupt on the wake pin cancels the wake source.
    auto &platform = Platform::getInstance();
    printf("pin: %s\n", platform.motionWakeAsserted() ? "asserted" : "idle");
    printf("edges: %lu\n", static_cast<unsigned long>(platform.motionWakeEdges()));
    printf("interrupts: %lu\n", static_cast<unsigned long>(motion.interruptCount()));
    printf("bus_retries: %lu\n", static_cast<unsigned long>(IMU::MotionSource::busRetries()));
    printf("pmic_retries: %lu\n", static_cast<unsigned long>(platform.getM5PM1RetryCount()));
    printf("scale: %.2f\n", static_cast<double>(IMU::MotionSource::getScale()));
    printf("threshold: %.3f\n", static_cast<double>(IMU::MotionSource::threshold()));
    return 0;
  }

  if ((strcmp(argv[1], "scale") == 0) && (argc <= 3)) {
    if (argc == 3) {
      char *end = nullptr;
      const float value = strtof(argv[2], &end);
      if ((end == argv[2]) || (*end != '\0') || !std::isfinite(value) || (value < 0.25f)
          || (value > 4.0f)) {
        return fail("expected 0.25-4.0");
      }
      IMU::MotionSource::setScale(value);
    }
    printf("scale: %.2f\n", static_cast<double>(IMU::MotionSource::getScale()));
    return 0;
  }

  return fail("usage: motion status | scale [0.25-4.0]");
}

int cmdStatus(int argc, char **argv) {
  (void)argc;
  (void)argv;

  auto &control = Control::getInstance();

  printf("version: %s\n", FURBLE_VERSION);
  printf("state: %s\n", stateStr(control.getState()));
  printf("targets: %u\n", static_cast<unsigned>(control.getTargetCameras().size()));
  printf("reset: %s\n", resetReasonName(esp_reset_reason()));
  printf("uptime: %llu\n", esp_timer_get_time() / 1000000ULL);
  printf("heap: %lu\n", static_cast<unsigned long>(esp_get_free_heap_size()));
  printf("heap_min: %lu\n", static_cast<unsigned long>(esp_get_minimum_free_heap_size()));
  printf("memory_pressure: %s\n", MemoryPressure::levelName(MemoryPressure::current()));
  auto &platform = Platform::getInstance();
  const auto &caps = platform.getBatteryCaps();
  const auto battery = platform.readBattery();
  printf("battery: %ld\n", caps.level ? static_cast<long>(battery.level) : -1L);
  printf("voltage: %ld\n", caps.voltage ? static_cast<long>(battery.voltage) : -1L);
  printf("current: %ld\n", caps.current ? static_cast<long>(battery.current) : 0L);
  return 0;
}

/**
 * Previous-boot crash record. The record is retained in RTC memory and printed
 * once at boot; this command re-prints it for a console session that opened
 * after the boot banner scrolled past.
 */
int cmdCrash(int argc, char **argv) {
  if ((argc > 2) || ((argc == 2) && (strcmp(argv[1], "last") != 0))) {
    return fail("usage: crash [last]");
  }
  const auto *record = CrashLog::lastRecord();
  if (record == nullptr) {
    printf("crash.none: true\n");
    return 0;
  }
  char summary[CrashRecord::SUMMARY_BYTES] = {};
  CrashRecord::formatSummary(*record, summary, sizeof(summary));
  printf("crash.summary: %s\n", summary);
  printf("crash.reset: %s\n", CrashRecord::resetReasonName(record->reset_reason));
  printf("crash.task: %s\n", record->task);
  printf("crash.uptime: %lu\n", static_cast<unsigned long>(record->uptime_s));
  printf("crash.heap_free: %lu\n", static_cast<unsigned long>(record->heap_free));
  printf("crash.heap_largest: %lu\n", static_cast<unsigned long>(record->heap_largest));
  printf("crash.last_log: %s\n", CrashRecord::lastLogLine(*record));
  if (record->alloc_size != 0) {
    printf("crash.alloc_size: %lu\n", static_cast<unsigned long>(record->alloc_size));
    printf("crash.alloc_caps: 0x%08lx\n", static_cast<unsigned long>(record->alloc_caps));
    printf("crash.alloc_task: %s\n", record->alloc_task);
    printf("crash.alloc_function: %s\n", record->alloc_function);
  }
  CrashLog::printLastRecord();
  return 0;
}

int cmdIMU(int argc, char **argv) {
#if !defined(FURBLE_NO_DISPLAY)
  // Gesture amplitude calibration. A real sensor in a real case never matches
  // the paper thresholds, so this is the knob that tunes a board without a
  // reflash. Runtime only: a tuning session is one USB session.
  if ((argc == 2 || argc == 3) && strcmp(argv[1], "scale") == 0) {
    if (argc == 3) {
      char *end = nullptr;
      const float value = strtof(argv[2], &end);
      if ((end == argv[2]) || (*end != '\0') || !std::isfinite(value) || (value < 0.25f)
          || (value > 4.0f)) {
        return fail("expected 0.25-4.0");
      }
      GestureDetector::setScale(value);
    }
    printf("scale: %.2f\n", static_cast<double>(GestureDetector::getScale()));
    return 0;
  }
#endif

  if (argc != 2 || strcmp(argv[1], "status") != 0) {
#if defined(FURBLE_NO_DISPLAY)
    return fail("usage: imu status");
#else
    return fail("usage: imu status | scale [0.25-4.0]");
#endif
  }

  const bool setting = Settings::load<bool>(Settings::IMU);
  std::lock_guard<std::mutex> imuLock(g_IMUMutex);
  const bool enabled = M5.Imu.isEnabled();
  const auto type = M5.Imu.getType();
  const char *typeName = "unknown";
  switch (type) {
    case m5::imu_none:
      typeName = "none";
      break;
    case m5::imu_sh200q:
      typeName = "sh200q";
      break;
    case m5::imu_mpu6050:
      typeName = "mpu6050";
      break;
    case m5::imu_mpu6886:
      typeName = "mpu6886";
      break;
    case m5::imu_mpu9250:
      typeName = "mpu9250";
      break;
    case m5::imu_bmi270:
      typeName = "bmi270";
      break;
    default:
      break;
  }
  printf("setting: %s\n", boolStr(setting));
  printf("enabled: %s\n", boolStr(enabled));
  printf("type: %s (%u)\n", typeName, static_cast<unsigned>(type));
  if (!enabled) {
    printf("updated: false\naccel: false\ngyro: false\n");
    return 0;
  }

  const auto updated = M5.Imu.update();
  float accel[3] = {};
  float gyro[3] = {};
  const bool accelRead = M5.Imu.getAccel(&accel[0], &accel[1], &accel[2]);
  const bool gyroRead = M5.Imu.getGyro(&gyro[0], &gyro[1], &gyro[2]);
  printf("updated: %s\n", boolStr(updated != m5::IMU_Class::sensor_mask_none));
  printf("accel: %s %.3f %.3f %.3f\n", boolStr(accelRead), accel[0], accel[1], accel[2]);
  printf("gyro: %s %.3f %.3f %.3f\n", boolStr(gyroRead), gyro[0], gyro[1], gyro[2]);
  return 0;
}

int cmdVersion(int argc, char **argv) {
  (void)argc;
  (void)argv;

  printf("version: %s\n", FURBLE_VERSION);
  printf("idf: %s\n", esp_get_idf_version());
  return 0;
}

int cmdBoot(int argc, char **argv) {
  if ((argc == 2) && (strcmp(argv[1], "timing") == 0)) {
    BootTimeline::print();
    return 0;
  }
  return fail("usage: boot timing");
}

int cmdCameras(int argc, char **argv) {
  if ((argc >= 2) && (strcmp(argv[1], "status") == 0)) {
    const auto cameras = Control::getInstance().getTargetCameras();
    printf("targets: %u\n", static_cast<unsigned>(cameras.size()));
    for (size_t n = 0; n < cameras.size(); n++) {
      const auto &camera = cameras[n];
      printf("target%u.name: %s\n", static_cast<unsigned>(n), camera->getName().c_str());
      printf("target%u.connected: %s\n", static_cast<unsigned>(n), boolStr(camera->isConnected()));
      // Connection parameter and supervision timeout telemetry. The supervision
      // timeout bounds dead-link detection, so it is the value to watch during a
      // connection-stability soak. Units are the raw BLE ones: interval and
      // timeout in 1.25 ms and 10 ms steps respectively.
      uint16_t interval = 0;
      uint16_t latency = 0;
      uint16_t timeout = 0;
      int rssi = 0;
      if (camera->getConnParams(interval, latency, timeout, rssi)) {
        printf("target%u.conn: profile: %s interval: %u latency: %u timeout: %u rssi: %d\n",
               static_cast<unsigned>(n), Camera::connProfileName(camera->getConnProfile()),
               interval, latency, timeout, rssi);
      }
    }
    return 0;
  }

  if ((argc >= 2) && (strcmp(argv[1], "list") != 0)) {
    return fail("expected list or status");
  }

  // The saved camera list is owned by the UI task, which prints it.
  return sendPrintingRequest(UI::Request::CAMERAS, 1);
}

/**
 * Parse a list index argument.
 *
 * Every index the console takes names a row of a list the UI task owns, so
 * only the shape is checked here. The resolution, and its error, belong on
 * the task which owns the list.
 */
bool parseIndex(const char *text, int32_t &index) {
  char *end = nullptr;
  long value = strtol(text, &end, 0);
  if ((end == text) || (*end != '\0') || (value < 0) || (value > INT16_MAX)) {
    return false;
  }
  index = static_cast<int32_t>(value);
  return true;
}

int cmdConnect(int argc, char **argv) {
  // No index connects the multi-connect selection.
  int32_t index = -1;

  if ((argc >= 2) && !parseIndex(argv[1], index)) {
    return fail("expected a camera index from 'cameras list'");
  }

  return sendRequest(UI::Request::CONNECT, index, "connect");
}

int cmdPair(int argc, char **argv) {
  if (argc != 2) {
    return fail("usage: pair <scan index>");
  }

  int32_t index = 0;
  if (!parseIndex(argv[1], index)) {
    return fail("expected a scan result index from 'scan list'");
  }

#if defined(FURBLE_NO_DISPLAY)
  // Pairing saves the camera when its registration succeeds, and that gate
  // lives on the UI task. The headless build has no equivalent, so it would
  // connect and then forget the camera.
  return fail("not supported in this build");
#else
  // Only the UI task knows whether the connectable list currently holds scan
  // results, so the refusal for an index that names nothing is printed from
  // there. Wait for it, so a script reads the answer before the next prompt.
  return sendWorkflowRequest(UI::Request::PAIR, index, "pair");
#endif
}

int cmdDelete(int argc, char **argv) {
  if (argc != 2) {
    return fail("usage: delete <saved index> | delete all");
  }

  if (!strcmp(argv[1], "all")) {
    return sendWorkflowRequest(UI::Request::DELETE, -1, "delete all");
  }

  int32_t index = 0;
  if (!parseIndex(argv[1], index)) {
    return fail("expected a camera index from 'cameras list', or all");
  }

  return sendWorkflowRequest(UI::Request::DELETE, index, "delete");
}

int cmdMultiConnect(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: multiconnect list | select <index> | deselect <index> | clear");
  }

  if (!strcmp(argv[1], "list")) {
    const auto selection = Settings::load<Settings::MULTISELECT>();
    const size_t count = std::min<size_t>(selection.count, Settings::MULTISELECT_MAX);

    printf("enabled: %s\n", boolStr(Settings::load<Settings::MULTICONNECT>()));
    printf("count: %u\n", static_cast<unsigned>(count));
    for (size_t n = 0; n < count; n++) {
      // A full-size NVS record need not terminate its slots; bound the print
      // exactly as multiselectContains() bounds its comparison.
      printf("selected%u.name: %.*s\n", static_cast<unsigned>(n),
             static_cast<int>(Settings::MULTISELECT_NAME_MAX), selection.name[n]);
    }
    return 0;
  }

  if (!strcmp(argv[1], "clear")) {
#if defined(FURBLE_NO_DISPLAY)
    return fail("not supported in this build");
#else
    // Writing the empty set from here would leave the loaded active flags and
    // the drawn checkboxes set, and the next Connect press would serialise the
    // whole set straight back.
    return sendWorkflowRequest(UI::Request::MULTI_CLEAR, 0, "multiconnect clear");
#endif
  }

  const bool select = !strcmp(argv[1], "select");
  if (!select && (strcmp(argv[1], "deselect") != 0)) {
    return fail("expected list, select, deselect or clear");
  }

  if (argc != 3) {
    return fail("usage: multiconnect select | deselect <index>");
  }

  int32_t index = 0;
  if (!parseIndex(argv[2], index)) {
    return fail("expected a camera index from 'cameras list'");
  }

#if defined(FURBLE_NO_DISPLAY)
  // The remembered set is keyed by camera name and only the UI task may walk
  // the camera list to resolve an index onto one.
  return fail("not supported in this build");
#else
  return sendWorkflowRequest(select ? UI::Request::MULTI_SELECT : UI::Request::MULTI_DESELECT,
                             index, select ? "multiconnect select" : "multiconnect deselect");
#endif
}

int cmdDisconnect(int argc, char **argv) {
  (void)argc;
  (void)argv;

  return sendRequest(UI::Request::DISCONNECT, 0, "disconnect");
}

#if defined(FURBLE_MQTT) && FURBLE_MQTT
int cmdMQTT(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: mqtt status | connect | disconnect | discovery clear");
  }
  auto &mqtt = MQTT::getInstance();
  if (!strcmp(argv[1], "status")) {
    printf("configured: %s\n", boolStr(mqtt.isConfigured()));
    printf("connected: %s\n", boolStr(mqtt.isConnected()));
    return 0;
  }
  if (!strcmp(argv[1], "connect")) {
    if (!mqtt.isConfigured()) {
      return fail("set mqtt on first");
    }
    mqtt.reloadSetting();
    printf("queued: mqtt connect\n");
    return 0;
  }
  if (!strcmp(argv[1], "disconnect")) {
    mqtt.disconnect();
    printf("queued: mqtt disconnect\n");
    return 0;
  }
  if (!strcmp(argv[1], "discovery") && (argc >= 3) && !strcmp(argv[2], "clear")) {
    mqtt.clearDiscovery();
    printf("queued: mqtt discovery clear\n");
    return 0;
  }
  return fail("expected status, connect, disconnect or discovery clear");
}
#endif

int cmdShutter(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: shutter press | release | hold <ms>");
  }

  if (!strcmp(argv[1], "press")) {
    return sendCommand(Control::CMD_SHUTTER_PRESS);
  }

  if (!strcmp(argv[1], "release")) {
    return sendCommand(Control::CMD_SHUTTER_RELEASE);
  }

  if (!strcmp(argv[1], "hold")) {
    if (argc < 3) {
      return fail("usage: shutter hold <ms>");
    }
    char *end = nullptr;
    long ms = strtol(argv[2], &end, 0);
    if ((end == argv[2]) || (ms < 0) || (ms > 60000)) {
      return fail("expected 0-60000 ms");
    }
    // Pairing press with release here means a script that dies mid sequence
    // cannot leave the shutter held.
    int ret = sendCommand(Control::CMD_SHUTTER_PRESS);
    if (ret != 0) {
      return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
    return sendCommand(Control::CMD_SHUTTER_RELEASE);
  }

  return fail("expected press, release or hold");
}

/**
 * The EXT_5V rail accounting, as the console reports it.
 *
 * The refusals are counted separately from the writes, so a bench run can tell
 * a cut refused for another holder and an output-mode enable refused by the
 * supply interlock from a PMIC write that did not take. Read only: it takes no
 * rail action, so it never changes what a firmware client owns.
 */
int railStatus(void) {
  auto &platform = Platform::getInstance();
  const uint8_t holders = platform.railHolders(PowerBackend::Rail::EXT_5V);

  printf("holders: 0x%02x\n", static_cast<unsigned>(holders));
  static constexpr RailHolder HOLDERS[] = {RailHolder::GPS, RailHolder::IR, RailHolder::GROVE};
  static constexpr const char *HOLDER_NAMES[] = {"gps", "ir", "grove"};
  for (size_t i = 0; i < sizeof(HOLDERS) / sizeof(HOLDERS[0]); i++) {
    if ((holders & railHolderBit(HOLDERS[i])) != 0) {
      printf("holder: %s\n", HOLDER_NAMES[i]);
    }
  }
  printf("last_verdict: %s\n", PlatformPolicy::railEnableVerdictName(platform.railLastVerdict()));
  printf("cuts_refused: %lu\n", static_cast<unsigned long>(platform.railCutRefusals()));
  printf("enables_refused: %lu\n", static_cast<unsigned long>(platform.railEnableRefusals()));
  return 0;
}

int cmdRail(int argc, char **argv) {
  if ((argc != 2) || (strcmp(argv[1], "status") != 0)) {
    return fail("usage: rail status");
  }
  return railStatus();
}

int cmdIR(int argc, char **argv) {
  if ((argc < 2) || (strcmp(argv[1], "fire") != 0)) {
    return fail("usage: ir fire [protocol]");
  }

  auto &ir = IR::getInstance();
  if (!ir.isSupported()) {
    return fail("no ir emitter on this board");
  }
  if (!Settings::load<Settings::IR>()) {
    return fail("ir is disabled, try 'settings set ir on'");
  }

  if (argc >= 3) {
    char *end = nullptr;
    unsigned long value = strtoul(argv[2], &end, 0);
    if ((end == argv[2]) || (value > static_cast<uint8_t>(IR::protocol_t::CANON_DELAYED))) {
      return fail("expected a protocol from 0-3");
    }
    ir.fire(static_cast<IR::protocol_t>(value));
  } else {
    ir.fire();
  }

  printf("queued: ir fire\n");
  return 0;
}

int cmdFocus(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: focus press | release");
  }

  if (!strcmp(argv[1], "press")) {
    return sendCommand(Control::CMD_FOCUS_PRESS);
  }

  if (!strcmp(argv[1], "release")) {
    return sendCommand(Control::CMD_FOCUS_RELEASE);
  }

  return fail("expected press or release");
}

int cmdInterval(int argc, char **argv) {
  if (argc != 2) {
    return fail("usage: interval start | stop | status");
  }

#if defined(FURBLE_NO_DISPLAY)
  // The intervalometer is an LVGL page with its own timers, which the headless
  // build does not have.
  (void)argv;
  return fail("not supported in this build");
#else
  if (!strcmp(argv[1], "status")) {
    return sendPrintingRequest(UI::Request::INTERVAL, -1);
  }

  const bool start = !strcmp(argv[1], "start");
  if (start || !strcmp(argv[1], "stop")) {
    // Same precondition as any shutter command: a frame goes nowhere without a
    // live link. The run-state refusals are printed by the UI task, which owns
    // the state, so wait for them rather than reporting a queue depth.
    if (start && (Control::getInstance().getState() != Control::STATE_ACTIVE)) {
      return fail("no active connection");
    }
    return sendWorkflowRequest(UI::Request::INTERVAL, start ? 1 : 0,
                               start ? "interval start" : "interval stop");
  }

  return fail("expected start, stop or status");
#endif
}

int cmdBulb(int argc, char **argv) {
  if (argc != 2) {
    return fail("usage: bulb start | stop | status");
  }

#if defined(FURBLE_NO_DISPLAY)
  // The bulb exposure is an LVGL page with its own timers.
  (void)argv;
  return fail("not supported in this build");
#else
  if (!strcmp(argv[1], "status")) {
    return sendPrintingRequest(UI::Request::BULB, -1);
  }

  const bool start = !strcmp(argv[1], "start");
  if (start || !strcmp(argv[1], "stop")) {
    // Same precondition as any shutter command: an exposure goes nowhere without a
    // live link. The run-state refusals are printed by the UI task, which owns
    // the state, so wait for them rather than reporting a queue depth.
    if (start && (Control::getInstance().getState() != Control::STATE_ACTIVE)) {
      return fail("no active connection");
    }
    return sendWorkflowRequest(UI::Request::BULB, start ? 1 : 0,
                               start ? "bulb start" : "bulb stop");
  }

  return fail("expected start, stop or status");
#endif
}

int cmdDisplay(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: display status | mode gui | console | brightness <value>");
  }

#if defined(FURBLE_NO_DISPLAY)
  (void)argv;
  return fail("not supported in this build");
#else
  if (!strcmp(argv[1], "status")) {
    // Printed from the UI task, because the usable brightness range is a board
    // fact held there and a script needs it to pick a value this board accepts.
    return sendPrintingRequest(UI::Request::DISPLAY_BRIGHTNESS, -1);
  }

  if (!strcmp(argv[1], "mode")) {
    if (argc != 3) {
      return fail("usage: display mode gui | console");
    }
    // One implementation only: this is the same path 'settings set
    // display_mode' takes, including the live UI request.
    const auto *setting = findSetting("display_mode");
    if (setting == nullptr) {
      return fail("no display_mode setting");
    }
    return setValue(*setting, argv[2]);
  }

  if (!strcmp(argv[1], "brightness")) {
    if (argc != 3) {
      return fail("usage: display brightness <value>");
    }
    char *end = nullptr;
    unsigned long value = strtoul(argv[2], &end, 0);
    if ((end == argv[2]) || (*end != '\0') || (value > UINT8_MAX)) {
      return fail("expected 0-255");
    }
    // The Display page slider applies the brightness and then persists it.
    // 'settings set brightness' only persists, so it needs a reboot. The
    // board's usable range is narrower than 0-255 and only the UI task knows
    // it, so wait for the answer rather than reporting a queue depth.
    return sendWorkflowRequest(UI::Request::DISPLAY_BRIGHTNESS, static_cast<int32_t>(value),
                               "display brightness");
  }

  return fail("expected status, mode or brightness");
#endif
}

int cmdScan(int argc, char **argv) {
  if (argc < 2) {
    return fail("usage: scan start | stop | list");
  }

  if (!strcmp(argv[1], "start")) {
    return sendRequest(UI::Request::SCAN, 1, "scan start");
  }

  if (!strcmp(argv[1], "stop")) {
    return sendRequest(UI::Request::SCAN, 0, "scan stop");
  }

  if (!strcmp(argv[1], "list")) {
    printf("active: %s\n", boolStr(Scan::getInstance().isActive()));
    // Scan results land in the same list, printed by the same owner.
    return sendPrintingRequest(UI::Request::CAMERAS, 0);
  }

  return fail("expected start, stop or list");
}

bool parseBtAddress(const char *text) {
  if ((text == nullptr) || (strlen(text) != 17)) {
    return false;
  }
  for (size_t index = 0; index < 17; index++) {
    if (((index % 3) == 2) && (text[index] != ':')) {
      return false;
    }
    if (((index % 3) != 2) && !isxdigit(static_cast<unsigned char>(text[index]))) {
      return false;
    }
  }
  return true;
}

bool parseBtPairMode(const char *text, BtDebug::PairMode &mode) {
  if (!strcasecmp(text, "none")) {
    mode = BtDebug::PairMode::NONE;
    return true;
  }
  if (!strcasecmp(text, "just-works") || !strcasecmp(text, "justworks")
      || !strcasecmp(text, "bond")) {
    mode = BtDebug::PairMode::JUST_WORKS;
    return true;
  }
  if (!strcasecmp(text, "numeric-display") || !strcasecmp(text, "numeric-display-passthrough")
      || !strcasecmp(text, "numeric") || !strcasecmp(text, "passkey")) {
    mode = BtDebug::PairMode::NUMERIC_DISPLAY;
    return true;
  }
  return false;
}

bool parseBtSeconds(const char *text, uint32_t &seconds) {
  char *end = nullptr;
  unsigned long value = strtoul(text, &end, 0);
  if ((end == text) || (*end != '\0') || (value < 1) || (value > 3600)) {
    return false;
  }
  seconds = static_cast<uint32_t>(value);
  return true;
}

bool parseBtKey(const char *text, uint32_t &key) {
  if ((text == nullptr) || (strlen(text) != 6)) {
    return false;
  }
  key = 0;
  for (size_t index = 0; index < 6; index++) {
    if ((text[index] < '0') || (text[index] > '9')) {
      return false;
    }
    key = (key * 10) + static_cast<uint32_t>(text[index] - '0');
  }
  return true;
}

int cmdBt(int argc, char **argv) {
  if (argc < 2) {
    return fail(
        "usage: bt scan [seconds|all [seconds]] | explore <addr> | pair yes|no|key <digits> | "
        "journal on|off|dump [n]|clear");
  }

  if (!strcmp(argv[1], "scan")) {
    if ((argc >= 3) && !strcmp(argv[2], "stop")) {
      if (argc != 3) {
        return fail("usage: bt scan stop");
      }
      return BtDebug::stopScan() ? 0 : fail("no bt scan active");
    }

    bool duplicates = false;
    int argument = 2;
    if ((argc >= 3) && !strcmp(argv[2], "all")) {
      duplicates = true;
      argument++;
    }

    uint32_t seconds = 10;
    if (argument < argc) {
      if ((argument + 1 != argc) || !parseBtSeconds(argv[argument], seconds)) {
        return fail("expected 1-3600 seconds");
      }
    }
    return BtDebug::startScan(seconds, duplicates) ? 0 : fail("bt scan unavailable");
  }

  if (!strcmp(argv[1], "explore")) {
    if ((argc >= 3) && !strcmp(argv[2], "read")) {
      if (argc != 3) {
        return fail("usage: bt explore read");
      }
      return BtDebug::readExplore() ? 0 : fail("no connected bt explorer");
    }

    if ((argc >= 3) && !strcmp(argv[2], "stop")) {
      bool keep = false;
      if (argc == 4) {
        keep = !strcasecmp(argv[3], "keep");
        if (!keep) {
          return fail("usage: bt explore stop [keep]");
        }
      } else if (argc != 3) {
        return fail("usage: bt explore stop [keep]");
      }
      return BtDebug::stopExplore(keep) ? 0 : fail("no bt explorer active");
    }

    if ((argc < 3) || !parseBtAddress(argv[2])) {
      return fail("usage: bt explore <aa:bb:cc:dd:ee:ff> [pair mode] [keep]");
    }

    BtDebug::PairMode mode = BtDebug::PairMode::NONE;
    bool keep = false;
    for (int argument = 3; argument < argc; argument++) {
      if (!strcasecmp(argv[argument], "keep")) {
        if (keep) {
          return fail("duplicate keep");
        }
        keep = true;
        continue;
      }
      if (!strcasecmp(argv[argument], "pair")) {
        if (argument + 1 >= argc) {
          return fail("expected pair none, just-works or numeric-display-passthrough");
        }
        ++argument;
        if (!parseBtPairMode(argv[argument], mode)) {
          return fail("expected pair none, just-works or numeric-display-passthrough");
        }
        continue;
      }
      if (!parseBtPairMode(argv[argument], mode)) {
        return fail("expected pair none, just-works or numeric-display-passthrough");
      }
    }

    return BtDebug::startExplore(argv[2], mode, keep) ? 0 : fail("bt explorer unavailable");
  }

  if (!strcmp(argv[1], "pair")) {
    if ((argc < 3) || !strcasecmp(argv[2], "yes")) {
      if (argc != 3) {
        return fail("usage: bt pair yes | no | key <6 digits>");
      }
      return BtDebug::pairConfirm(true) ? 0 : fail("no pairing confirmation pending");
    }
    if (!strcasecmp(argv[2], "no")) {
      if (argc != 3) {
        return fail("usage: bt pair yes | no | key <6 digits>");
      }
      return BtDebug::pairConfirm(false) ? 0 : fail("no pairing confirmation pending");
    }
    if (!strcasecmp(argv[2], "key")) {
      uint32_t key = 0;
      if ((argc != 4) || !parseBtKey(argv[3], key)) {
        return fail("usage: bt pair key <6 digits>");
      }
      return BtDebug::pairKey(key) ? 0 : fail("no passkey entry pending");
    }
    return fail("usage: bt pair yes | no | key <6 digits>");
  }

  if (!strcmp(argv[1], "journal")) {
    if ((argc < 3) || !strcasecmp(argv[2], "on")) {
      if (argc != 3) {
        return fail("usage: bt journal on|off|dump [n]|clear");
      }
      if (!Camera::gattJournalSetEnabled(true)) {
        return fail("journal allocation failed");
      }
      printf("journal: on\n");
      return 0;
    }
    if (!strcasecmp(argv[2], "off")) {
      if (argc != 3) {
        return fail("usage: bt journal on|off|dump [n]|clear");
      }
      Camera::gattJournalSetEnabled(false);
      printf("journal: off\n");
      return 0;
    }
    if (!strcasecmp(argv[2], "clear")) {
      if (argc != 3) {
        return fail("usage: bt journal on|off|dump [n]|clear");
      }
      Camera::gattJournalClear();
      printf("journal: clear\n");
      return 0;
    }
    if (!strcasecmp(argv[2], "dump")) {
      size_t count = 0;
      if (argc == 4) {
        char *end = nullptr;
        unsigned long value = strtoul(argv[3], &end, 0);
        if ((end == argv[3]) || (*end != '\0')) {
          return fail("usage: bt journal dump [n]");
        }
        count = static_cast<size_t>(value);
      } else if (argc != 3) {
        return fail("usage: bt journal dump [n]");
      }
      Camera::gattJournalDump(count);
      return 0;
    }
    return fail("usage: bt journal on|off|dump [n]|clear");
  }

  return fail("expected scan, explore, pair or journal");
}

int cmdLog(int argc, char **argv) {
  if (argc < 3) {
    return fail("usage: log <tag> <none|error|warn|info|debug|verbose>");
  }

  static const struct {
    const char *name;
    esp_log_level_t level;
  } levels[] = {
      {"none",    ESP_LOG_NONE   },
      {"error",   ESP_LOG_ERROR  },
      {"warn",    ESP_LOG_WARN   },
      {"info",    ESP_LOG_INFO   },
      {"debug",   ESP_LOG_DEBUG  },
      {"verbose", ESP_LOG_VERBOSE},
  };

  const size_t length = strlen(argv[2]);
  if (length == 0) {
    return fail("expected a level");
  }

  // The first level the argument is a prefix of wins, so 'v' means verbose.
  for (const auto &level : levels) {
    if (!strncasecmp(argv[2], level.name, length)) {
      esp_log_level_set(argv[1], level.level);
      printf("log: %s %s\n", argv[1], level.name);
      return 0;
    }
  }

  return fail("expected none, error, warn, info, debug or verbose");
}

int cmdFeedback(int argc, char **argv) {
  if ((argc < 3) || (strcmp(argv[1], "test") != 0)) {
    return fail("usage: feedback test shutter|countdown|connect|disconnect|battery");
  }

  static const struct {
    const char *name;
    Feedback::event_t event;
  } events[] = {
      {"shutter",    Feedback::SHUTTER_FIRED},
      {"countdown",  Feedback::COUNTDOWN    },
      {"connect",    Feedback::CONNECTED    },
      {"disconnect", Feedback::DISCONNECTED },
      {"battery",    Feedback::LOW_BATTERY  },
  };

  for (const auto &entry : events) {
    if (!strcasecmp(argv[2], entry.name)) {
      // Bypasses the event mask but honors the output selection, so a host
      // script can drive every pattern during hardware verification.
      return sendRequest(UI::Request::FEEDBACK_TEST, entry.event, "feedback test");
    }
  }

  return fail("expected shutter, countdown, connect, disconnect or battery");
}

/*
 * Debug dump family.
 *
 * A single 'debug' command that dumps structured state a developer otherwise
 * cannot see from the console: the full Control state machine, per-camera BLE
 * detail, and the NimBLE client pool. The heap, tasks, power, gps and settings
 * subcommands are thin aliases onto the existing dumps so 'debug all' collects
 * every diagnostic in one paste. Everything here is behind FURBLE_CONSOLE, so
 * release builds never see it.
 */

const char *cameraTypeName(Camera::Type type) {
  switch (type) {
    case Camera::Type::FUJIFILM_BASIC:
      return "fujifilm-basic";
    case Camera::Type::CANON_EOS_SMART:
      return "canon-eos-smart";
    case Camera::Type::CANON_EOS_REMOTE:
      return "canon-eos-remote";
    case Camera::Type::MOBILE_DEVICE:
      return "mobile-device";
    case Camera::Type::FAUXNY:
      return "fauxny";
    case Camera::Type::NIKON:
      return "nikon";
    case Camera::Type::SONY:
      return "sony";
    case Camera::Type::FUJIFILM_SECURE:
      return "fujifilm-secure";
    case Camera::Type::RICOH:
      return "ricoh";
    case Camera::Type::PANASONIC_LUMIX:
      return "panasonic-lumix";
    case Camera::Type::DJI_OSMO:
      return "dji-osmo";
  }
  return "unknown";
}

int debugControl(void) {
  const auto s = Control::getInstance().getDebugState();

  printf("control.state: %s\n", stateStr(s.state));
  printf("control.targets: %u\n", static_cast<unsigned>(s.targetCount));
  printf("control.connected: %u\n", static_cast<unsigned>(s.connectedCount));
  printf("control.zombies: %u\n", static_cast<unsigned>(s.zombieCount));
  printf("control.connect_in_progress: %s\n", boolStr(s.connectInProgress));
  printf("control.connect_abort: %s\n", boolStr(s.connectAbort));
  printf("control.sleep_lock_held: %s\n", boolStr(s.sleepLockHeld));
  printf("control.infinite_reconnect: %s\n", boolStr(s.infiniteReconnect));
  printf("control.reconnect_backoff: %s\n", boolStr(s.reconnectBackoff));
  printf("control.reconnect_attempt: %lu\n", static_cast<unsigned long>(s.reconnectAttempt));
  printf("control.connect_fail_reason: %s\n",
         s.connectFailReason.empty() ? "none" : s.connectFailReason.c_str());
  printf("control.adaptive_active: %s\n", boolStr(s.adaptiveActive));
  printf("control.power_level: %d\n", s.userPowerLevel);
  printf("control.adaptive_power_level: %d\n", s.adaptivePowerLevel);
  printf("control.rssi_strong_samples: %u\n", static_cast<unsigned>(s.rssiStrongSamples));
  printf("control.rssi_weak_samples: %u\n", static_cast<unsigned>(s.rssiWeakSamples));
  printf("control.connecting: %s\n",
         s.connectingCamera.empty() ? "none" : s.connectingCamera.c_str());
  return 0;
}

/** Print the deep BLE detail for one live target. */
void debugCameraDetail(unsigned index, Camera *camera) {
  printf("camera%u.name: %s\n", index, camera->getName().c_str());
  printf("camera%u.address: %s\n", index, camera->getAddress().toString().c_str());
  printf("camera%u.type: %s\n", index, cameraTypeName(camera->getType()));
  printf("camera%u.connected: %s\n", index, boolStr(camera->isConnected()));
  printf("camera%u.active: %s\n", index, boolStr(camera->isActive()));
  printf("camera%u.progress: %u\n", index, static_cast<unsigned>(camera->getConnectProgress()));
  printf("camera%u.profile: %s\n", index, Camera::connProfileName(camera->getConnProfile()));

  // Cached snapshot only, so this never blocks on the HCI transport from the
  // console task, matching 'cameras status'.
  uint16_t interval = 0;
  uint16_t latency = 0;
  uint16_t timeout = 0;
  int rssi = 0;
  if (camera->getConnParams(interval, latency, timeout, rssi)) {
    printf("camera%u.interval: %u\n", index, interval);
    printf("camera%u.latency: %u\n", index, latency);
    printf("camera%u.timeout: %u\n", index, timeout);
    printf("camera%u.rssi: %d\n", index, rssi);
  } else {
    printf("camera%u.conn: no cached parameters\n", index);
  }
}

int debugCamera(int argc, char **argv) {
  const auto cameras = Control::getInstance().getTargetCameras();
  printf("cameras.targets: %u\n", static_cast<unsigned>(cameras.size()));

  // No index dumps every target.
  if (argc < 3) {
    for (size_t n = 0; n < cameras.size(); n++) {
      debugCameraDetail(static_cast<unsigned>(n), cameras[n].get());
    }
    return 0;
  }

  char *end = nullptr;
  long index = strtol(argv[2], &end, 0);
  if ((end == argv[2]) || (*end != '\0') || (index < 0)
      || (static_cast<size_t>(index) >= cameras.size())) {
    return fail("expected a target index from 'debug camera'");
  }

  debugCameraDetail(static_cast<unsigned>(index), cameras[static_cast<size_t>(index)].get());
  return 0;
}

int debugBle(void) {
  const bool initialised = NimBLEDevice::isInitialized();
  printf("ble.initialized: %s\n", boolStr(initialised));
  if (initialised) {
    printf("ble.address: %s\n", NimBLEDevice::getAddress().toString().c_str());
    printf("ble.tx_power_dbm: %d\n", NimBLEDevice::getPower());
  }

  // The pool is fixed size. A created count that climbs across failed connects
  // and never falls is the client leak that exhausts the pool and breaks every
  // later connect until reboot.
  printf("ble.clients_created: %u\n", static_cast<unsigned>(NimBLEDevice::getCreatedClientCount()));
#if defined(CONFIG_BT_NIMBLE_MAX_CONNECTIONS)
  printf("ble.clients_max: %d\n", CONFIG_BT_NIMBLE_MAX_CONNECTIONS);
#endif

  // Cross-reference each control target against the live NimBLE client list.
  const auto cameras = Control::getInstance().getTargetCameras();
  for (size_t n = 0; n < cameras.size(); n++) {
    const auto &camera = cameras[n];
    const bool live = NimBLEDevice::getClientByPeerAddress(camera->getAddress()) != nullptr;
    printf("ble.target%u: %s client=%s\n", static_cast<unsigned>(n),
           camera->getAddress().toString().c_str(), boolStr(live));
  }
  return 0;
}

int cmdDebug(int argc, char **argv) {
  if (argc < 2) {
    return fail(
        "usage: debug control | camera [idx] | ble | heap | tasks | power | gps | "
        "settings | all");
  }

  if (!strcmp(argv[1], "control")) {
    return debugControl();
  }
  if (!strcmp(argv[1], "camera")) {
    return debugCamera(argc, argv);
  }
  if (!strcmp(argv[1], "ble")) {
    return debugBle();
  }
  if (!strcmp(argv[1], "heap")) {
    return cmdPerfHeap();
  }
  if (!strcmp(argv[1], "tasks")) {
    return cmdPerfTasks();
  }
  if (!strcmp(argv[1], "power")) {
    cmdPowerStats();
    return 0;
  }
  if (!strcmp(argv[1], "gps")) {
    return gpsStatus();
  }
  if (!strcmp(argv[1], "settings")) {
    printAllSettings();
    return 0;
  }
  if (!strcmp(argv[1], "all")) {
    printf("== status ==\n");
    cmdStatus(0, nullptr);
    printf("== control ==\n");
    debugControl();
    printf("== cameras ==\n");
    debugCamera(2, argv);
    printf("== ble ==\n");
    debugBle();
    printf("== power ==\n");
    cmdPowerStats();
    printf("== heap ==\n");
    cmdPerfHeap();
    printf("== gps ==\n");
    gpsStatus();
    printf("== settings ==\n");
    printAllSettings();
    return 0;
  }

  return fail("expected control, camera, ble, heap, tasks, power, gps, settings or all");
}

int cmdReboot(int argc, char **argv) {
  (void)argc;
  (void)argv;

  printf("reboot: now\n");
  fflush(stdout);
  vTaskDelay(pdMS_TO_TICKS(100));
  Platform::getInstance().restart();
  return 0;
}

/**
 * Make a deliberate serial upload safe against the external PMIC watchdog.
 *
 * This command is intentionally available only in developer-console builds.
 * A release image has no unattended serial control surface. Its physical
 * long-press recovery path remains available and is the documented fallback
 * when the application cannot answer.
 */
int cmdFlash(int argc, char **argv) {
#if !FURBLE_HAS_M5PM1
  (void)argc;
  (void)argv;
  return fail("flash preparation is only supported on the StickS3");
#else
  if ((argc == 2) && !strcasecmp(argv[1], "prepare")) {
    if (!Platform::getInstance().prepareFlash()) {
      return fail("PMIC flash preparation failed; use the physical long-press recovery path");
    }
    printf("flash.ready: true\n");
    printf("flash.watchdog: disabled\n");
    printf("flash.download_recovery: unlocked\n");
    fflush(stdout);
    return 0;
  }

  if ((argc == 2) && !strcasecmp(argv[1], "cancel")) {
    if (!Platform::getInstance().cancelFlashPreparation()) {
      return fail("PMIC watchdog restore failed; keep the device powered and use manual recovery");
    }
    printf("flash.ready: false\n");
    printf("flash.watchdog: armed\n");
    return 0;
  }

  return fail("usage: flash prepare | cancel");
#endif
}

#if defined(FURBLE_MQTT) && FURBLE_MQTT
/**
 * Report the last OTA attempt and the boot rollback verdict.
 *
 * The record is produced by the MQTT handler, so this read-only command is
 * built with the hub. A console-only image has no transport that can start an
 * update and the record stays idle, while the status module plus this command
 * costs 2.4 KB of flash on the 4 MB Core debug lane, which has 1.3 KB of
 * program-size headroom and 784 bytes at its slot.
 */
int cmdOTA(int argc, char **argv) {
  if ((argc != 2) || strcmp(argv[1], "status") != 0) {
    return fail("usage: ota status");
  }

  const OTA::Status status = OTA::StatusStore::getInstance().get();
  const std::string report = OTA::formatStatus(status);
  fputs(report.c_str(), stdout);
  return 0;
}
#endif

/** Build a command table entry, argtable is unused, every command parses argv. */
constexpr esp_console_cmd_t command(const char *name,
                                    const char *help,
                                    esp_console_cmd_func_t func) {
  return {
      .command = name,
      .help = help,
      .hint = NULL,
      .func = func,
      .argtable = NULL,
      .func_w_context = NULL,
      .context = NULL,
  };
}

const esp_console_cmd_t COMMANDS[] = {
    command("version", "Firmware and IDF version", cmdVersion),
    command("boot", "boot timing, last boot timeline and mark deltas", cmdBoot),
    command("status", "State, targets, uptime, heap and battery", cmdStatus),
    command("crash", "crash [last], previous-boot crash record", cmdCrash),
#if defined(FURBLE_NO_DISPLAY)
    command("imu", "imu status (diagnostic sensor probe)", cmdIMU),
#else
    command("imu", "imu status | scale [value] (sensor probe, gesture calibration)", cmdIMU),
#endif
    command("power", "power stats | log <seconds> | log off | off", cmdPower),
    command("perf", "perf tasks | heap | lvgl [overlay on | off]", cmdPerf),
    command("heap", "heap trace start [records] | stop | dump (debug images)", cmdHeap),
    command("gps", "gps [on|off|raw|send|binary|config|aid|sats|platform|monhw|ubx|power]", cmdGPS),
    command("time", "time status | flush", cmdTime),
    command("wifi",
            "wifi status | set | enable | disable | connect | disconnect | forget",
            cmdWiFi),
    command("ntp", "ntp status | set server | enable | disable | sync", cmdNtp),
    command("settings", "settings list | get <name> | set <name> <value>", cmdSettings),
    command("provision", "provision <hex|base64 TLV blob>", cmdProvision),
    command("ui", "ui audit | page | back", cmdUI),
    command("cameras", "cameras list | status", cmdCameras),
    command("companion",
            "companion start | stop | status | reidentify | password set | clear | status",
            cmdCompanion),
    command("connect", "connect [index], no index uses the multi-connect selection", cmdConnect),
    command("pair", "pair <scan index>, onboard a camera from 'scan list'", cmdPair),
    command("delete",
            "delete <saved index> | delete all, forgets the camera and its bond",
            cmdDelete),
    command("multiconnect",
            "multiconnect list | select <index> | deselect <index> | clear",
            cmdMultiConnect),
    command("disconnect", "Disconnect all cameras", cmdDisconnect),
#if defined(FURBLE_MQTT) && FURBLE_MQTT
    command("mqtt", "mqtt status | connect | disconnect | discovery clear", cmdMQTT),
    command("ota", "ota status, last update and boot rollback state", cmdOTA),
#endif
    command("motion", "motion status | scale [0.25-4.0] (IMU motion source)", cmdMotion),
    command("shutter", "shutter press | release | hold <ms>", cmdShutter),
    command("interval", "interval start | stop | status, the Timer page", cmdInterval),
    command("bulb", "bulb start | stop | status, the Bulb page", cmdBulb),
    command("display", "display status | mode gui | console | brightness <value>", cmdDisplay),
    command("ir", "ir fire [protocol], 0 Nikon, 1 Sony, 2 Canon, 3 Canon 2s", cmdIR),
    command("rail", "rail status, EXT_5V holders, last verdict and refusals", cmdRail),
    command("focus", "focus press | release", cmdFocus),
    command("scan", "scan start | stop | list", cmdScan),
    command("bt",
            "bt scan|explore|pair|journal; passive sniffing of third-party links is impossible "
            "with NimBLE, this covers the active onboarding workflow",
            cmdBt),
    command("feedback",
            "feedback test <shutter|countdown|connect|disconnect|battery>",
            cmdFeedback),
    command("log", "log <tag> <level>, '*' sets all tags", cmdLog),
    command("debug",
            "debug control | camera [idx] | ble | heap | tasks | power | gps | settings | all",
            cmdDebug),
    command("flash", "flash prepare | cancel", cmdFlash),
    command("reboot", "Restart the device", cmdReboot),
};

/*
 * Transport.
 *
 * The board sdkconfig decides how the console reaches the host.
 *
 * On the StickS3 the USB-C port is the USB-Serial/JTAG peripheral, but
 * sdkconfig.m5stick-s3 selects UART0 as the primary console and mirrors output
 * to USB-Serial/JTAG as a secondary. A secondary console is output only, and
 * esp_console_new_repl_usb_serial_jtag() is compiled only when
 * CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG makes it primary. So read the peripheral
 * through its own driver and let printf() reach the host on the mirror.
 *
 * On the LilyGO images CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG is the primary
 * console, so UART0 stays free of its GPIO43/44 pins, which the T-Deck Plus
 * and the T-Watch Ultra use for GNSS. The same USB-Serial/JTAG path works
 * either way.
 *
 * On the ESP32 boards the host is on the far side of a USB-UART bridge and the
 * console is already UART0, so read UART0 through the same driver ESP-IDF's own
 * REPL installs.
 *
 * Both paths feed whole lines to esp_console_run(). Dropping linenoise costs
 * line editing and history and gains a stream a host script can parse.
 */

void startTransport(void) {
#if FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE
  usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&config));
  // Move the secondary console output onto the driver we just installed.
  usb_serial_jtag_vfs_use_driver();
#else
  // Same call ESP-IDF's UART REPL makes. The log keeps its existing transmit
  // path, only receive moves to the driver.
  ESP_ERROR_CHECK(uart_driver_install(LOG_UART, 256, 0, 0, NULL, 0));

  /*
   * Automatic light sleep gates the APB clock and UART0 receive drops
   * characters while it is gated. Hold an APB lock for as long as the console
   * exists.
   *
   * This defeats light sleep entirely. That is only acceptable because the
   * console is never in a release build. Do not copy this pattern into one, and
   * do not trust any power measurement taken with the console compiled in.
   */
  static esp_pm_lock_handle_t lock;
  ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "furble-console", &lock));
  ESP_ERROR_CHECK(esp_pm_lock_acquire(lock));
#endif
}

int readByte(uint8_t *byte) {
#if FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE
  return usb_serial_jtag_read_bytes(byte, 1, pdMS_TO_TICKS(Console::READ_TIMEOUT_MS));
#else
  return uart_read_bytes(LOG_UART, byte, 1, pdMS_TO_TICKS(Console::READ_TIMEOUT_MS));
#endif
}

void run(const std::string &line) {
  int ret = 0;
  g_CommandReported = false;
  esp_err_t err = esp_console_run(line.c_str(), &ret);

  if (err == ESP_ERR_NOT_FOUND) {
    printf("error: unknown command, try 'help'\n");
  } else if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG)) {
    printf("error: %s (0x%x)\n", esp_err_to_name(err), static_cast<unsigned>(err));
  } else if ((ret != 0) && !g_CommandReported) {
    // The handler printed no specific outcome. Keep the non-zero return
    // visible rather than discarding the only script-visible result. Do not
    // add a second line when a workflow already printed pending/failed.
    printf("failed: command returned %d\n", ret);
  }
}

void task(void) {
  std::string line;
  // Set when a printable byte arrives after MAX_COMMAND characters. The line
  // editor keeps the accepted prefix for the echo but refuses to run it.
  bool overflow = false;

  printf("\nfurble console ready, type 'help'\n%s", PROMPT);
  fflush(stdout);
  BootTimeline::mark(BootTimeline::CONSOLE_READY);

  while (true) {
    powerLogTick();
    uint8_t byte = 0;

    if (readByte(&byte) != 1) {
      Camera::gattJournalDrain();
      powerLogTick();
      continue;
    }

    if ((byte == '\r') || (byte == '\n')) {
      printf("\n");
      if (overflow) {
        // Never hand a clipped line to a command. The provisioning blob is one
        // base64 line, so a silent clip could apply a shorter bundle than the
        // host sent and still report success.
        printf("error: line longer than %u bytes, command not run\n",
               static_cast<unsigned>(MAX_COMMAND));
      } else if (!line.empty()) {
        run(line);
      }
      line.clear();
      overflow = false;
      printf("%s", PROMPT);
    } else if ((byte == '\b') || (byte == 0x7f)) {
      if (!line.empty()) {
        line.pop_back();
        printf("\b \b");
      }
    } else if ((byte >= ' ') && (byte < 0x7f)) {
      if (line.size() < MAX_COMMAND) {
        line.push_back(static_cast<char>(byte));
        // No linenoise, so echo what was typed.
        printf("%c", byte);
      } else {
        overflow = true;
      }
    }

    Camera::gattJournalDrain();
    fflush(stdout);
  }
}

}  // namespace

void Console::init(void) {
  // Allocate the OTA status record at console start in hub builds, not on the
  // first `ota status`, so the command path never allocates. The record lives
  // in the heap because console builds count every byte of .bss against their
  // static DRAM budget. A console-only image has no OTA command, so it does
  // not create the record at all.
#if defined(FURBLE_MQTT) && FURBLE_MQTT
  (void)OTA::StatusStore::getInstance();
#endif

  startTransport();

  esp_console_config_t config = ESP_CONSOLE_CONFIG_DEFAULT();
  config.max_cmdline_length = MAX_LINE;
  // A 56-byte binary frame needs 56 payload arguments plus class and id.
  config.max_cmdline_args = 64;
  ESP_ERROR_CHECK(esp_console_init(&config));
  ESP_ERROR_CHECK(esp_console_register_help_command());

  for (const auto &entry : COMMANDS) {
    ESP_ERROR_CHECK(esp_console_cmd_register(&entry));
  }

  BaseType_t err =
      xTaskCreate([](void *) { task(); }, "console", TASK_STACK, NULL, TASK_PRIORITY, NULL);
  if (err != pdPASS) {
    ESP_LOGE(LOG_TAG, "Failed to create console task.");
    abort();
  }
}

void Console::gpsHex(const uint8_t *data, size_t length) {
  if (!g_GPSRawHex.load() || (data == nullptr)) {
    return;
  }
  constexpr size_t BYTES_PER_LINE = 32;
  for (size_t offset = 0; offset < length; offset += BYTES_PER_LINE) {
    printf("rx:");
    const size_t lineEnd = std::min(offset + BYTES_PER_LINE, length);
    for (size_t i = offset; i < lineEnd; i++) {
      printf(" %02X", static_cast<unsigned>(data[i]));
    }
    printf("\n");
  }
}

void Console::gpsRaw(const char *data, size_t length) {
  static std::string line;

  if (!g_GPSRaw.load()) {
    line.clear();
    return;
  }

  for (size_t i = 0; i < length; i++) {
    char c = data[i];
    if (c == '\n') {
      printf("nmea: %s\n", line.c_str());
      line.clear();
    } else if ((c != '\r') && (line.size() < MAX_LINE)) {
      line.push_back(c);
    }
  }
}

void Console::gpsBinary(const uint8_t *data, size_t length) {
  printf("binary:");
  for (size_t i = 0; i < length; i++) {
    printf(" %02X", data[i]);
  }
  printf("\n");
}

}  // namespace Furble

#endif  // FURBLE_CONSOLE
