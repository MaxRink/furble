#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <tuple>

#include <M5Unified.h>
#include <esp_chip_info.h>
#include <esp_flash.h>
#include <esp_idf_version.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <lvgl.h>
#if defined(FURBLE_CONSOLE)
#include <lvgl_private.h>
#endif
#include <src/draw/lv_draw_buf_private.h>
#include <src/misc/cache/lv_cache.h>
#include <src/themes/lv_theme_private.h>

#include <Device.h>
#include <Scan.h>

#include "icons.h"

#include "FurbleAutoOff.h"
#include "FurbleBoard.h"
#include "FurbleBoardCaps.h"
#include "FurbleBootScreen.h"
#include "FurbleBootTimeline.h"
#include "FurbleCalibrate.h"
#include "FurbleCompanion.h"
#include "FurbleControl.h"
#include "FurbleCrashLog.h"
#include "FurbleDisplay.h"
#include "FurbleDisplayPolicy.h"
#include "FurbleFeedback.h"
#include "FurbleGPS.h"
#include "FurbleGPSFormat.h"
#include "FurbleIR.h"
#include "FurbleLilyGo.h"
#include "FurbleMemoryPressure.h"
#include "FurbleOTABoot.h"
#include "FurblePlatform.h"
#include "FurblePower.h"
#include "FurbleSD.h"
#include "FurbleSettings.h"
#include "FurbleTime.h"
#include "FurbleTimeKeeper.h"
#include "FurbleTimezone.h"
#include "FurbleTimezoneGPS.h"
#include "FurbleUI.h"
#include "FurbleUIMemory.h"
#include "interval.h"
#include "protocol/CameraListProtocol.h"

// Firmware builds define these from SOURCE_DATE_EPOCH in reproducible.py.
// Keep the simulator independent from PlatformIO's pre-build scripts.
#ifndef FURBLE_BUILD_DATE
#define FURBLE_BUILD_DATE "sim"
#endif
#ifndef FURBLE_BUILD_TIME
#define FURBLE_BUILD_TIME ""
#endif

#if defined(FURBLE_SIM)
// Only the simulator-only page-geometry helpers below need these.
#include <functional>
#include <vector>

#include "clock.h"
#include "driver.h"
#include "memory_profile.h"
#include "power_profiler.h"
#include "webui_memory_model.h"
#define FURBLE_SIM_TIMER_FIRE(name) Furble::Sim::profilerTimerFire(name)

namespace {
// Registry of settings switches keyed by Settings::type_t. Scripted scenarios
// toggle a setting through its real widget and persistence callback.
std::unordered_map<int, lv_obj_t *> g_simSettingSwitches;

// Counts doDisconnect() calls so a scenario can prove exactly one disconnect
// fires per Cancel click regardless of how many connect attempts preceded it.
uint32_t g_simDisconnectCalls = 0;
}  // namespace
#else
#define FURBLE_SIM_TIMER_FIRE(name) ((void)0)
#endif
#if defined(FURBLE_CONSOLE)
#include "FurbleUIAudit.h"
#endif

// Decoded images live in the LVGL image cache until it evicts them. Below
// CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL a plain malloc puts them in internal
// RAM, so the connected-page icons kept about 3.4 KiB internal after a
// camera disconnect and HTTPS could not return (plan 304). Only the image
// handler's pixel buffers move; their cache metadata stays where lv_malloc()
// puts it. Larger buffers already went to PSRAM through malloc. A board
// without a persistent image cache (CONFIG_LV_CACHE_DEF_SIZE 0, the Core2)
// frees each buffer after the draw, gains nothing and would pay PSRAM reads
// on every icon, so it keeps the default handlers.
#if defined(CONFIG_SPIRAM) && (LV_CACHE_DEF_SIZE > 0)
#define FURBLE_IMAGE_BUFFERS_IN_PSRAM 1
namespace {
// Only the CPU renderer reads these buffers, so PSRAM is safe. The DMA
// display buffers in UI::UI() use their own internal allocation.
void *imageBufferMalloc(size_t bytes, lv_color_format_t colorFormat) {
  (void)colorFormat;
  // LVGL's default handler over-allocates the same way so the buffer can be
  // aligned.
  bytes += LV_DRAW_BUF_ALIGN - 1;
  // heap_caps_malloc_prefer() tries PSRAM, then the default heap, and aborts
  // only when both fail, so there is no check-then-allocate gap.
  return heap_caps_malloc_prefer(bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void imageBufferFree(void *buffer) {
  heap_caps_free(buffer);
}
}  // namespace
#endif

namespace {
// A camera session decodes the connected-page icons into the image cache, and
// each entry keeps its cache node and draw buffer descriptor in internal RAM
// after the session ends. On the StickS3 that kept the pool under the AMBER
// exit, so HTTPS never came back (plan 304). Dropping the whole cache when the
// session ends returns them. The Main page shown next decodes its own icons
// once and caches them again; nothing redraws every frame. It is safe here:
// LVGL runs without an OS, so a cache entry is referenced only while the
// renderer draws it, and this runs on the UI task outside any refresh.
void dropSessionImages(void) {
#if LV_CACHE_DEF_SIZE > 0
  lv_image_cache_drop(nullptr);
#endif
}
}  // namespace

#if FURBLE_PANEL_NARROW
// Use 24x24 icons for StickC screens
#define icon_add_a_photo icon_add_a_photo_24
#define icon_adjust icon_adjust_24
#define icon_bluetooth icon_bluetooth_24
#define icon_cell_tower icon_cell_tower_24
#define icon_delete icon_delete_24
#define icon_info icon_info_24
#define icon_linked_camera icon_linked_camera_24
#define icon_notifications_active icon_notifications_active_24
#define icon_location_searching icon_location_searching_24
#define icon_no_photography icon_no_photography_24
#define icon_palette icon_palette_24
#define icon_power_settings_new icon_power_settings_new_24
#define icon_settings icon_settings_24
#define icon_settings_brightness icon_settings_brightness_24
#define icon_settings_remote icon_settings_remote_24
#define icon_timer icon_timer_24
#define icon_troubleshoot icon_troubleshoot_24
#define icon_wand_stars icon_wand_stars_24
#endif

namespace Furble {

#if !FURBLE_HAS_OWN_PANEL
namespace Display {
/*
 * The M5 arm of the display seam.
 *
 * `screen()` is declared once in include/FurbleDisplay.h and defined once per
 * image: here for every M5 board, where it is M5Unified's display, and in
 * src/FurbleDisplay.cpp for a LilyGO board, where it is the panel class built
 * from the facts row. It is defined here, not in src/FurblePlatform.cpp,
 * because this is the display owner the simulator also compiles: the simulator
 * does not build src/FurblePlatform.cpp, and undefined `Display::screen()` is
 * exactly what review 549 finding 1 caught.
 *
 * The binding is a named reference so that this file's M5Unified coupling does
 * not grow: the display object is the one this file already talks to on every M5
 * board, and the ratchet counts `M5.` call sites, which this line does not add.
 */
lgfx::LGFX_Device &screen(void) {
  auto &m5 = M5;
  return m5.Display;
}
}  // namespace Display
#endif

imu_mutex_t g_IMUMutex;

namespace {
bool imuSensorEnabledForUI(void) {
#if defined(FURBLE_SIM)
  return Furble::Sim::imuEnabled();
#else
  return M5.Imu.isEnabled();
#endif
}

// The persisted opt-in is intentionally evaluated only while constructing or
// redisplaying the menu. Live sensor timers must never perform NVS reads.
bool imuEnabledForUI(void) {
  return Settings::load<bool>(Settings::IMU) && imuSensorEnabledForUI();
}

// Whether the user asked for GPS. This is the setting, not GPS::isEnabled(): a
// board whose profile row carries GpsPinSource::NONE has no GPS UART, so its
// receiver can never start and isEnabled() stays false however the setting
// reads. Gating the GPS surfaces on the receiver would hide the settings rows,
// the GPS Data entry and every GPS sub-page on those boards, including the page
// that reports the receiver as absent. Like imuEnabledForUI() this reads NVS
// only while a menu is built or redisplayed.
bool gpsEnabledForUI(void) {
  return Settings::load<bool>(Settings::GPS);
}

void setLabelTextIfChanged(lv_obj_t *label, const char *text) {
  const char *current = lv_label_get_text(label);
  if ((current == nullptr) || (std::strcmp(current, text) != 0)) {
    lv_label_set_text(label, text);
  }
}

template <typename... Args>
void setLabelTextFmtIfChanged(lv_obj_t *label, const char *format, Args... args) {
  char text[96];
  std::snprintf(text, sizeof(text), format, args...);
  setLabelTextIfChanged(label, text);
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

#if !FURBLE_PANEL_80X160
/**
 * Create one receiver detail row on the GPS Data page.
 *
 * The detail rows pack several fields each, so they use the smallest font and
 * wrap inside the page width instead of running off the narrow panels. The
 * smaller type also reads as secondary next to the fix rows above. Creation is
 * once only, the page timer writes the text.
 */
lv_obj_t *addGPSDetailLabel(lv_obj_t *page) {
  lv_obj_t *label = lv_label_create(page);
  lv_obj_set_style_text_font(label, &lv_font_montserrat_10, 0);
  lv_obj_set_width(label, LV_PCT(100));
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  // the fix rows above are centred, keep the detail rows in the same column
  lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
  return label;
}

#endif

uint32_t gpsDutyIndex(uint8_t seconds) {
  for (size_t i = 0; i < GPS::DUTY_SECONDS.size(); i++) {
    if (GPS::DUTY_SECONDS[i] == seconds) {
      return i;
    }
  }
  return 0;
}

void addToInputGroup(lv_group_t *group, lv_obj_t *obj) {
  if ((group != nullptr) && (obj != nullptr) && (lv_obj_get_group(obj) != group)) {
    lv_group_add_obj(group, obj);
  }
}

bool inputObjectVisible(lv_obj_t *obj) {
  if (obj == nullptr || !lv_obj_is_valid(obj)) {
    return false;
  }
  for (lv_obj_t *parent = obj; parent != nullptr; parent = lv_obj_get_parent(parent)) {
    if (lv_obj_has_flag(parent, LV_OBJ_FLAG_HIDDEN)) {
      return false;
    }
  }
  return true;
}

void setLabelIfChanged(lv_obj_t *label, const char *text) {
  if ((label != nullptr) && (std::strcmp(lv_label_get_text(label), text) != 0)) {
    lv_label_set_text(label, text);
  }
}

// Show or hide a status-row icon, but only when its visibility actually
// changes. A 64x64 icon costs a decompress on every draw, so toggling the
// hidden flag every tick would needlessly invalidate and redraw it. The guard
// keeps periodic callers within the LVGL redraw discipline.
void showStatusIcon(lv_obj_t *icon, bool show) {
  if (icon == nullptr) {
    return;
  }
  const bool hidden = lv_obj_has_flag(icon, LV_OBJ_FLAG_HIDDEN);
  if (show && hidden) {
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_HIDDEN);
  } else if (!show && !hidden) {
    lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
  }
}

template <typename... Args>
void setLabelIfChangedFmt(lv_obj_t *label, const char *format, Args... args) {
  char text[128];
  std::snprintf(text, sizeof(text), format, args...);
  setLabelIfChanged(label, text);
}
const lv_font_t *fontForTextSize(uint8_t textSize) {
  // Clamp to the board maximum so a value stored past this board's limit (for
  // example Large carried over from a larger board's NVS, or forced through the
  // console) can never select a font that overflows the panel.
  textSize = TextSizePolicy::clamp(textSize);
  switch (textSize) {
    case Settings::TEXT_SIZE_SMALL:
#if FURBLE_PANEL_80X160
      return &lv_font_montserrat_10;
#elif FURBLE_PANEL_135X240
      return &lv_font_montserrat_12;
#elif FURBLE_PANEL_128X64
      return &lv_font_montserrat_10;
#else
      return &lv_font_montserrat_16;
#endif

    case Settings::TEXT_SIZE_LARGE:
#if FURBLE_PANEL_80X160
      return &lv_font_montserrat_14;
#elif FURBLE_PANEL_135X240
      return &lv_font_montserrat_22;
#elif FURBLE_PANEL_128X64
      return &lv_font_montserrat_12;
#else
      return &lv_font_montserrat_28;
#endif

    case Settings::TEXT_SIZE_NORMAL:
    default:
#if FURBLE_PANEL_128X64
      return &lv_font_montserrat_10;
#else
      return LV_FONT_DEFAULT;
#endif
  }
}

const lv_font_t *fontForIconMenu(uint8_t textSize) {
  // Large may only grow the icon menu font, never shrink it below the default.
  const lv_font_t *base = &lv_font_montserrat_16;
  if (textSize == Settings::TEXT_SIZE_LARGE) {
    const lv_font_t *large = fontForTextSize(textSize);
    if (lv_font_get_line_height(large) > lv_font_get_line_height(base)) {
      return large;
    }
  }
  return base;
}

// LVGL 9.4 has no public long press time getter. This is its default.
constexpr uint32_t BUTTON_MODE_CLICK_WINDOW_MS = 400;

// Narrowest panel that carries the dropped camera's name in a reconnect
// indicator. The 135 px StickS3/StickC Plus and the 320 px Core clear it; the
// 80 px StickC stays icon/count only. The banner label still wraps within a
// capped width, so a long name never overflows even on the boards that show it.
constexpr int32_t RECONNECT_NAME_MIN_WIDTH = 135;

}  // namespace

const char *UI::intervalStateName(Intervalometer::state_t state) {
  switch (state) {
    case Intervalometer::STATE_IDLE:
      return "idle";
    case Intervalometer::STATE_WAIT:
      return "wait";
    case Intervalometer::STATE_SHUTTER_OPEN:
      return "shutter";
    case Intervalometer::STATE_DELAY:
      return "delay";
    case Intervalometer::STATE_FINISHED:
      return "finished";
  }
  return "unknown";
}

const char *UI::bulbStateName(Bulb::state_t state) {
  switch (state) {
    case Bulb::STATE_IDLE:
      return "idle";
    case Bulb::STATE_RUNNING:
      return "running";
    case Bulb::STATE_DONE:
      return "done";
  }
  return "unknown";
}

static lv_obj_t *addRollerItem(lv_obj_t *page, const char *text, const char *options);

std::mutex UI::m_Mutex;

UI::ConnectContext_t UI::m_ConnectContext;

int32_t UI::m_LegendWidth = 0;

// Empty until UI::UI() measures the floating legend. A top greater than the
// bottom means no row intersects it.
int32_t UI::m_LegendBandTop = 0;
int32_t UI::m_LegendBandBottom = -1;

lv_obj_t *UI::m_ScanFinished;

lv_timer_t *UI::m_ConnectTimer;

lv_timer_t *UI::m_GPSDataTimer;

UI::gps_data_t UI::m_GPSData = {};

lv_timer_t *UI::m_CamerasTimer;
lv_timer_t *UI::m_LevelTimer;

lv_timer_t *UI::m_IntervalPageRefresh;
uint32_t UI::m_IntervalNext;
std::atomic<uint8_t> UI::m_IntervalometerState {0};
std::atomic<uint16_t> UI::m_IntervalometerRemaining {0};
bool UI::m_IntervalCountdownActive;
uint8_t UI::m_IntervalLastAnnouncedSecond;
uint8_t UI::m_LegendActive = Settings::LEGEND_BUTTONS;
std::atomic<uint32_t> UI::m_GestureSettingsGeneration {0};

#if defined(FURBLE_SIM)
uint64_t UI::m_BatteryLabelWrites = 0;
#endif
lv_timer_t *UI::m_BulbTimer;
lv_timer_t *UI::m_BulbPageRefresh;
uint32_t UI::m_BulbEnd;

UI::menu_t UI::m_MainMenu;

lv_obj_t *UI::m_LevelMainButton = nullptr;

std::unordered_map<const char *, UI::menu_t> UI::m_Menu = {
    {m_ConnectStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_ScanStr,                   {nullptr, nullptr, nullptr, nullptr, {1, 0}}},
    {m_DeleteStr,                 {nullptr, nullptr, nullptr, nullptr, {2, 0}}},
    {m_IRStr,                     {nullptr, nullptr, nullptr, nullptr, {0, 1}}},
    {m_SettingsStr,               {nullptr, nullptr, nullptr, nullptr, {3, 0}}},
    {m_PowerOffStr,               {nullptr, nullptr, nullptr, nullptr, {3, 1}}},
    {m_ConnectedStr,              {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_FeaturesStr,               {nullptr, nullptr, nullptr, nullptr, {1, 0}}},
    {m_SensorsStr,                {nullptr, nullptr, nullptr, nullptr, {3, 0}}},
    {m_GesturesStr,               {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSStr,                    {nullptr, nullptr, nullptr, nullptr, {2, 0}}},
    {m_TimeStr,                   {nullptr, nullptr, nullptr, nullptr, {3, 3}}},
    {m_GPSDataStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSBaudStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSRateStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSSentencesStr,           {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSConstellationStr,       {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSPowerStr,               {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSAssistStr,              {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSHoldStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSPlatformStr,            {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSNMEAStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_GPSSatStr,                 {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IntervalometerStr,         {nullptr, nullptr, nullptr, nullptr, {0, 3}}},
    {m_IntervalCountStr,          {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IntervalDelayStr,          {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IntervalShutterStr,        {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IntervalWaitStr,           {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_DisplayStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IRSettingsStr,             {nullptr, nullptr, nullptr, nullptr, {1, 2}}},
    {m_TextSizeStr,               {nullptr, nullptr, nullptr, nullptr, {2, 2}}},
    {m_LegendStr,                 {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_ThemeStr,                  {nullptr, nullptr, nullptr, nullptr, {0, 1}}},
    {m_BluetoothStr,              {nullptr, nullptr, nullptr, nullptr, {1, 1}}},
    {m_AboutStr,                  {nullptr, nullptr, nullptr, nullptr, {2, 1}}},
    {m_PowerStr,                  {nullptr, nullptr, nullptr, nullptr, {3, 1}}},
    {m_FeedbackStr,               {nullptr, nullptr, nullptr, nullptr, {1, 3}}},
    {m_DiagnosticsStr,            {nullptr, nullptr, nullptr, nullptr, {0, 2}}},
    {m_StorageStr,                {nullptr, nullptr, nullptr, nullptr, {3, 2}}},
    {m_BatteryStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_FeedbackEventsStr,         {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_FeedbackVolumeStr,         {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_DeviceInfoStr,             {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_PowerStateStr,             {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_BLEStr,                    {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IMUDataStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_TransmitPowerStr,          {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_RemoteShutter,             {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_CamerasStr,                {nullptr, nullptr, nullptr, nullptr, {2, 1}}},
    {m_RemoteBulb,                {nullptr, nullptr, nullptr, nullptr, {1, 0}}},
    {m_RemoteInterval,            {nullptr, nullptr, nullptr, nullptr, {2, 0}}},
    {m_LevelStr,                  {nullptr, nullptr, nullptr, nullptr, {0, 1}}},
    {m_RemoteGPSData,             {nullptr, nullptr, nullptr, nullptr, {1, 1}}},
    {m_RemoteDisconnect,          {nullptr, nullptr, nullptr, nullptr, {3, 1}}},
    {m_IntervalometerRunStr,      {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_BulbRunStr,                {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_BulbDurationStr,           {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
    {m_IntervalSleepThresholdStr, {nullptr, nullptr, nullptr, nullptr, {0, 0}}},
};

UI::UI(const interval_t &interval)
    : m_GPS {GPS::getInstance()},
      m_Intervalometer(interval),
      m_Bulb(Settings::load<Settings::BULB>()),
      m_CalibrationUI(Display::uiExtent().width, Display::uiExtent().height) {
  BootTimeline::mark(BootTimeline::UI_CTOR_START);
#if defined(FURBLE_SIM)
  // The regression scenario deliberately applies GPS settings before the
  // shared motion source is armed, matching the headless boot ordering.
  const bool gpsMotionPrearm = Sim::scenarioSettingIsTrue("gps_motion_prearm");
#else
  constexpr bool gpsMotionPrearm = false;
#endif

  if (gpsMotionPrearm) {
    m_GPS.init();
  }

  if (m_RequestQueue != nullptr) {
    drainRequests();
    vQueueDelete(m_RequestQueue);
    m_RequestQueue = nullptr;
  }
  m_RequestQueue = xQueueCreate(m_RequestQueueLength, sizeof(request_t *));
  if (m_RequestQueue == NULL) {
    ESP_LOGE(LOG_TAG, "Failed to create the UI request queue.");
    abort();
  }

  Camera::setPairingRequestCallback(
      [](Camera *camera) { return UI::sendRequest(Request::CAMERA_PAIRING, 0, camera); });

  // The backlight PWM is clocked from the APB bus. DFS scaling the APB
  // frequency modulates the PWM and the whole screen flickers, so pin the
  // APB clock while the display is on. Display off can release this later.
  Power::getInstance().acquire(Power::LockType::APB_FREQ_MAX, "display");

  lv_init();
  lv_tick_set_cb(tick);
#if defined(FURBLE_IMAGE_BUFFERS_IN_PSRAM)
  lv_draw_buf_handlers_t *imageHandlers = lv_draw_buf_get_image_handlers();
  imageHandlers->buf_malloc_cb = imageBufferMalloc;
  imageHandlers->buf_free_cb = imageBufferFree;
#endif

#if FURBLE_HAS_OWN_PANEL && defined(FURBLE_SIM)
  // Only the simulator brings the panel up here: its platform does not, and a
  // UI sized from an unopened panel gets zero width. Firmware Platform::init()
  // owns the one bring-up and leaves the panel unready when its rail step
  // failed; retrying Display::begin() from the UI would call powerOn() and
  // could enable the XL9555 panel supply and send init into an unpowered panel.
  if (!Display::ready() && !Display::begin()) {
    ESP_LOGW(LOG_TAG, "display panel did not answer; keeping panel bus idle");
  }
#endif
  // set display resolution
  const auto extent = Display::uiExtent();
  m_Width = extent.width;
  m_Height = extent.height;

  // set display brightness
  auto brightness = Settings::load<Settings::BRIGHTNESS>();
  Display::setBrightness(brightness);
  m_DisplayOffMode = Settings::displayOffEffective();
  if (m_DisplayOffMode > 3) {
    m_DisplayOffMode = 0;
  }
  setInactivityTimeout(Settings::inactivityEffective());

  // The Legend setting is documented as taking effect after a restart. The
  // floating right indicator is anchored once here, so capture the mode the
  // rest of the UI must use for placement, visibility and row reservation.
  m_LegendActive =
      legendSelectable() ? Settings::load<uint8_t>(Settings::LEGEND) : Settings::LEGEND_BOTTOM;
#if defined(FURBLE_SIM)
  Sim::profilerSetDisplayState("on");
#endif
  reloadPowerPolicies();

  // set minimum, ensure this is a multiple of m_BrightnessSteps so the slider steps work
  m_MinimumBrightness = Board::profile().minBrightness;

  // start the one-second housekeeping timer, the power policies run
  // independently of the inactivity decision
  m_InactivityTimer = lv_timer_create(
      [](lv_timer_t *t) {
        FURBLE_SIM_TIMER_FIRE("inactivity_timer");
        auto *ui = static_cast<Furble::UI *>(lv_timer_get_user_data(t));
        ui->processInactivity();
        ui->processAutoOff();
        ui->processLowBattery();
        // The motion source shares this timer rather than adding its own. A
        // hardware engine only needs its status register read, and the software
        // backend thresholds one sample, so 1 Hz is enough for all three.
        IMU::MotionSource::getInstance().poll();
      },
      1000, this);

  // configure display
  m_Display = lv_display_create(m_Width, m_Height);
  lv_display_set_default(m_Display);
  // LVGL calls the static flush callback; carry the instance for the panel state.
  lv_display_set_user_data(m_Display, this);
  lv_display_set_flush_cb(m_Display, displayFlush);

  // Configure display buffers. Size them to the detected panel instead of the
  // largest supported panel: the old fixed 320x240 pair wasted 11.8 KiB on the
  // StickS3 and 17.3 KiB on the StickC, all of it internal DMA-capable RAM that
  // the optional HTTPS server needs. Both buffers stay internal because they
  // feed the SPI panel and cannot live in PSRAM. Narrow panels also halve the
  // partial row count and use a single buffer, which doubles the number of
  // flush bands and serialises render with transfer. The single-buffer flush
  // callback waits for the SPI DMA, so the display stays correct.
  const size_t drawBufferSize = UIMemory::drawBufferBytes(m_Width, m_Height, BYTES_PER_PIXEL);
  const bool singleBuffer = UIMemory::singleDrawBuffer(m_Width);
  m_Buffer1 = heap_caps_aligned_alloc(64, drawBufferSize, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!singleBuffer) {
    m_Buffer2 = heap_caps_aligned_alloc(64, drawBufferSize, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  }
  if (m_Buffer1 == nullptr) {
    ESP_LOGE(LOG_TAG, "LVGL draw buffer allocation failed (%u bytes)",
             static_cast<unsigned>(drawBufferSize));
    abort();
  }
  if (singleBuffer) {
    m_SingleBuffer = true;
    ESP_LOGI(LOG_TAG, "LVGL single draw buffer on the narrow panel");
  } else if (m_Buffer2 == nullptr) {
    // LVGL accepts a single buffer. Keep the display usable rather than
    // aborting when only one internal DMA block is available. The flush
    // callback waits for the SPI DMA before releasing a single buffer, because
    // M5GFX starts the transfer asynchronously and LVGL would otherwise draw
    // over pixels that are still on the wire.
    m_SingleBuffer = true;
    ESP_LOGW(LOG_TAG, "LVGL second draw buffer unavailable, using single buffering");
  }
  lv_display_set_buffers(m_Display, m_Buffer1, m_Buffer2, drawBufferSize,
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  if (Display::ready()) {
    Display::attach(m_Display);
  } else {
    lv_display_enable_invalidation(m_Display, false);
  }

  // Motion counts as user activity, the same way the spirit level page keeps the
  // panel awake while it is open. processInactivity() already wakes a sleeping
  // panel as soon as the idle clock is reset, so this needs no wake call of its
  // own. Arming also installs the light-sleep wake source, so the CPU sleeps
  // between events instead of polling the accelerometer.
  if (imuEnabledForUI()) {
    auto &motion = IMU::MotionSource::getInstance();
    motion.addCallback(
        [](IMU::MotionState state, void *context) {
          if (state != IMU::MotionState::MOVING) {
            return;
          }
          auto *ui = static_cast<UI *>(context);
          if ((ui->m_WakeGesture == 0) || (ui->m_Display == nullptr)) {
            return;
          }
          lv_display_trigger_activity(ui->m_Display);
        },
        this);
    motion.arm();
  }

#if defined(FURBLE_CONSOLE) && defined(CONFIG_LV_USE_PERF_MONITOR)
  // Create the sysmon label and timer, then keep the overlay hidden by default.
  lv_sysmon_show_performance(m_Display);
  lv_sysmon_hide_performance(m_Display);
#endif

#if defined(FURBLE_CONSOLE)
  // diagnostic: log what invalidates, rate limited to avoid flooding
  lv_display_add_event_cb(
      m_Display,
      [](lv_event_t *e) {
        auto *area = static_cast<lv_area_t *>(lv_event_get_param(e));
        static uint32_t count = 0;
        static uint32_t window = 0;
        uint32_t now = Platform::getInstance().tick();
        count++;
        if ((now - window) >= 1000) {
          ESP_LOGI(LOG_TAG, "invalidate: %lu/s last=(%ld,%ld)-(%ld,%ld)", count, area->x1, area->y1,
                   area->x2, area->y2);
          count = 0;
          window = now;
        }
      },
      LV_EVENT_INVALIDATE_AREA, NULL);
#endif

#if defined(FURBLE_SIM)
  lv_display_add_event_cb(
      m_Display,
      [](lv_event_t *e) {
        const auto *area = static_cast<const lv_area_t *>(lv_event_get_param(e));
        if (area != nullptr) {
          const uint64_t width =
              static_cast<uint64_t>(area->x2) - static_cast<uint64_t>(area->x1) + 1;
          const uint64_t height =
              static_cast<uint64_t>(area->y2) - static_cast<uint64_t>(area->y1) + 1;
          Sim::profilerInvalidatedArea(width * height);
        }
      },
      LV_EVENT_INVALIDATE_AREA, NULL);
#endif

  initInputDevices();

  setTheme(Settings::load<Settings::THEME>(), Settings::load<Settings::TEXT_SIZE>());

  m_Screen = lv_screen_active();

  m_Root = lv_win_create(m_Screen);
  lv_obj_update_layout(m_Root);

  m_Status.title = lv_win_add_title(m_Root, m_Title);
  m_Header = lv_win_get_header(m_Root);

  if (!gpsMotionPrearm) {
    m_GPS.init();
  }
  m_Status.gps = &m_GPS;

  // End-align the header row so the icon-and-battery block is pinned to the
  // right edge. The battery is the last child, so its right edge stays fixed
  // no matter which status icons (GPS, the reconnecting Bluetooth symbol) show
  // or hide, and whether the title is shown or hidden (the sticks drop it for
  // header width). A shown title still grows into the free space and stays
  // left aligned. With the title hidden, icons that need more than the row
  // spill off the left edge instead of pushing the battery off the right one.
  // Do not use a zero-width spacer for this: it still costs a flex column gap,
  // which overflowed the 80 px header with three icons.
  lv_obj_set_flex_align(m_Header, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  m_Status.reconnectIcon = addIcon(&icon_all_inclusive);
  // Non-blocking indicator for an in-progress mid-session reconnect. Hidden
  // until a live link drops, so it never competes with the connected view. It
  // is recolored red so the status row makes a mid-session drop unmistakable,
  // matching the red Bluetooth glyph on the Remote shutter page banner. The
  // recolor is set once here: the icon is only ever shown while reconnecting,
  // so there is nothing to restore on recovery (it is hidden instead) and no
  // per-tick style work.
  m_Status.reconnectingIcon = addIcon(&icon_bluetooth);
  lv_obj_set_style_image_recolor(m_Status.reconnectingIcon, lv_palette_main(LV_PALETTE_RED), 0);
  lv_obj_set_style_image_recolor_opa(m_Status.reconnectingIcon, LV_OPA_COVER, 0);
  lv_obj_add_flag(m_Status.reconnectingIcon, LV_OBJ_FLAG_HIDDEN);
  // Captured once the main menu is built (addMainMenu). Left null until then.
  m_Status.menuTitle = nullptr;
  m_Status.reconnectBackoff = nullptr;
  m_Status.gpsIcon = addIcon(&icon_location_disabled);
  m_Status.batteryIcon = addIcon(&icon_battery_android_frame_4);
  m_Status.batteryLabel = lv_label_create(m_Header);
  m_Status.batteryLevel = nullptr;
  m_Status.batteryVoltage = nullptr;
  m_Status.batteryCurrent = nullptr;
  m_Status.batteryCharging = nullptr;
  m_Status.batteryRuntime = nullptr;
  m_Status.gpsExtrapolate = nullptr;
  m_GPSData.fix = nullptr;
  m_Status.screenLocked = false;

  // prime the battery cache before anything renders it
  const auto sample = Platform::getInstance().sampleBattery();
  m_Status.battery = sample.battery;
  m_Status.meanLevel = sample.meanLevel;
  m_Status.meanVoltage = sample.meanVoltage;
  m_Status.meanCurrent = sample.meanCurrent;
  m_Status.displayLevel = sample.displayLevel;
  m_Status.sampleCount = 0;
  lv_label_set_text_fmt(m_Status.batteryLabel, "%u%%", m_Status.displayLevel);
  setBatteryStyle(Settings::load<Settings::BATT_STYLE>());
  setShowTitle(Settings::load<Settings::SHOW_TITLE>());

  m_GPS.setIcon(m_Status.gpsIcon);
  // Set the GPS icon before the first frame. It is created visible, and
  // waiting for the first icon tick showed it for 500 ms with GPS off.
  updateGpsIcon(&m_Status);

  // sample the battery every 5s, the PMIC is on I2C and the values move slowly
  m_BatteryTimer = lv_timer_create(batteryUpdate, 5000, &m_Status);

  // refresh the diagnostics pages every second, but only while one is open
  m_DiagnosticsTimer = lv_timer_create(diagnosticsUpdate, 1000, &m_Diagnostics);
  lv_timer_pause(m_DiagnosticsTimer);

  // Refresh icons twice a second. The battery level moves at the 5 s sample
  // rate, the GPS icon changes on a setting, and the lock message is not
  // time-critical, so 500 ms halves the timer wakeups with no visible change.
  m_IconTimer = lv_timer_create(
      [](lv_timer_t *timer) {
        FURBLE_SIM_TIMER_FIRE("icon_timer");
        // A fresh wired fix can change the automatic zone. This runs on the UI
        // task and never touches the GPS parser directly.
        (void)TimezoneGPS::service();
        status_t *status = static_cast<status_t *>(lv_timer_get_user_data(timer));

        const lv_image_dsc_t *symbol = NULL;
        uint8_t level = status->displayLevel;
        if (level >= 95) {
          symbol = &icon_battery_android_frame_full;
        } else if (level >= 66) {
          symbol = &icon_battery_android_frame_6;
        } else if (level >= 33) {
          symbol = &icon_battery_android_frame_4;
        } else if (level >= 5) {
          symbol = &icon_battery_android_frame_2;
        } else {
          symbol = &icon_battery_android_0;
        }
        // setting the source invalidates the image and forces a decode, only
        // do it when the icon actually changes
        static const lv_image_dsc_t *renderedSymbol = NULL;
        if (renderedSymbol != symbol) {
          renderedSymbol = symbol;
          lv_image_set_src(status->batteryIcon, symbol);
        }

        // the label only changes when the sampled level changes
        static uint8_t rendered = UINT8_MAX;
        if (rendered != level) {
          rendered = level;
          lv_label_set_text_fmt(status->batteryLabel, "%u%%", level);
        }

        updateGpsIcon(status);

        static lv_obj_t *lockMsgBox = NULL;
        if (status->screenLocked && (lockMsgBox == NULL)) {
          lockMsgBox = lv_msgbox_create(NULL);
          lv_msgbox_add_title(lockMsgBox, "Screen Locked");
          lv_msgbox_add_text(lockMsgBox, "Double-click PWR button to unlock.");
        } else if (!status->screenLocked && (lockMsgBox != NULL)) {
          lv_msgbox_close_async(lockMsgBox);
          lockMsgBox = NULL;
        }
      },
      500, &m_Status);

  lv_obj_update_layout(m_Header);
#if FURBLE_PANEL_128X64
  // The 64-row panel spends its height on rows, so the header takes only the
  // line it draws and the compact icons define the bar below it.
  lv_obj_set_height(
      m_Header, lv_font_get_line_height(fontForTextSize(Settings::load<Settings::TEXT_SIZE>())));
#else
  lv_obj_set_height(m_Header, 1.2f * lv_font_get_line_height(LV_FONT_DEFAULT));
#endif

  lv_obj_t *x = lv_win_get_content(m_Root);
  lv_obj_set_width(x, LV_PCT(100));
  lv_obj_set_layout(x, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(x, LV_FLEX_FLOW_COLUMN);
  m_Content = lv_obj_create(x);
  lv_obj_set_width(m_Content, LV_PCT(100));
  lv_obj_set_flex_grow(m_Content, 1);

  // zero the padding
  lv_obj_set_style_pad_top(m_Content, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_row(m_Content, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(m_Content, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(m_Content, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(m_Content, 0, LV_STATE_DEFAULT);

  lv_obj_set_style_pad_row(x, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_top(x, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(x, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(x, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(x, 0, LV_STATE_DEFAULT);

  if (M5.Touch.isEnabled()) {
    // load calibration
    Settings::calibration_t calibration = Settings::load<Settings::TOUCH_CALIBRATION>();
    if (calibration.calibrated && Display::ready()) {
      Display::screen().setTouchCalibrate(calibration.points);
    }
  } else {
    // add navigation buttons
    m_NavBar = lv_obj_create(x);

    lv_obj_set_width(m_NavBar, LV_PCT(100));
    lv_obj_set_height(m_NavBar, ICON_HEADER_SIZE + 2);
    lv_obj_set_layout(m_NavBar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m_NavBar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(m_NavBar, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(m_NavBar, LV_OBJ_FLAG_SCROLLABLE);

    switch (M5.getBoard()) {
      case m5::board_t::board_M5StickC:
      case m5::board_t::board_M5StickCPlus2:
      case m5::board_t::board_M5StickCPlus:
      case m5::board_t::board_M5StickS3:
        lv_obj_set_style_pad_left(m_Content, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_right(m_Content, 0, LV_STATE_DEFAULT);

        m_Left = lv_button_create(m_Screen);
        m_OK = lv_button_create(m_Screen);
        m_Right = lv_button_create(m_Screen);
        lv_obj_set_style_radius(m_Left, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(m_OK, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(m_Right, 0, LV_PART_MAIN);

        lv_obj_add_flag(m_Left, LV_OBJ_FLAG_FLOATING);
        lv_obj_align(m_Left, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        lv_obj_add_flag(m_OK, LV_OBJ_FLAG_FLOATING);
        lv_obj_align(m_OK, LV_ALIGN_BOTTOM_MID, 0, 0);

        lv_obj_add_flag(m_Right, LV_OBJ_FLAG_FLOATING);
        // BUTTONS, the default, is where this legend has always been drawn:
        // beside the button it names. BOTTOM moves it into the navigation band
        // with the other two. Nothing else changes between the two, so a page
        // laid out for one is laid out for the other.
        if (legendPlacement() == Settings::LEGEND_BOTTOM) {
          lv_obj_align(m_Right, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
        } else {
          lv_obj_align(m_Right, LV_ALIGN_RIGHT_MID, 0, m_RightYOffset);
        }

        // These indicators float against the screen edges, so the level page
        // must re-anchor them whenever it rotates the panel. Hand their handles
        // to the level state for that reflow.
        m_Level.navLeft = m_Left;
        m_Level.navOK = m_OK;
        m_Level.navRight = m_Right;
        m_Level.navRightYOffset = m_RightYOffset;
        break;

      default:
        m_Left = lv_button_create(m_NavBar);
        m_OK = lv_button_create(m_NavBar);
        m_Right = lv_button_create(m_NavBar);
        break;
    }

    // lighten the buttons 50%, to distinguish from other widget selection
    lv_color_t lighter = lv_color_lighten(lv_obj_get_style_bg_color(m_Left, LV_PART_MAIN), 255 / 2);

    lv_obj_set_style_bg_color(m_Left, lighter, LV_PART_MAIN);
    lv_obj_set_style_bg_color(m_OK, lighter, LV_PART_MAIN);
    lv_obj_set_style_bg_color(m_Right, lighter, LV_PART_MAIN);

    // prepare shutter handling
    prepareShutterControl();

    // ensure buttons do not receive focus
    lv_group_remove_obj(m_Left);
    lv_group_remove_obj(m_OK);
    lv_group_remove_obj(m_Right);

    // In SHUTTER mode the physical buttons drive these indicators through a
    // LV_INDEV_TYPE_BUTTON device. LVGL click focus sends LV_EVENT_FOCUSED to a
    // click focusable object on press and only clears it when another object is
    // pressed, so the green focus outline lingers after release. The indicators
    // are pure hints and never take focus, so drop the flag to stop it.
    lv_obj_remove_flag(m_Left, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_remove_flag(m_OK, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_remove_flag(m_Right, LV_OBJ_FLAG_CLICK_FOCUSABLE);

    lv_obj_set_size(m_Left, ICON_HEADER_SIZE, ICON_HEADER_SIZE);
    lv_obj_set_size(m_OK, ICON_HEADER_SIZE, ICON_HEADER_SIZE);
    lv_obj_set_size(m_Right, ICON_HEADER_SIZE, ICON_HEADER_SIZE);

    // Width every potentially scrolling row keeps clear in Buttons placement.
    // Sample after the final size and layout so the reservation matches the
    // legend box that is actually drawn, not a theme default width. The same
    // settled box gives the vertical band the reservation applies to.
    lv_obj_update_layout(m_Right);
    m_LegendWidth = lv_obj_get_width(m_Right);
    measureLegendBand(m_Right);
  }

  configureControl(ControlMode::MENU);

  // create connection timer
  m_ConnectContext = {this, NULL, NULL, NULL, NULL, NULL, false, {}, 0, false, false, 0};
  m_ConnectTimer = lv_timer_create(connectTimerHandler, 50, &m_ConnectContext);
  lv_timer_pause(m_ConnectTimer);

  // create intervalometer timer
  m_IntervalTimer = lv_timer_create(intervalometer, 100, &m_Intervalometer);
  lv_timer_pause(m_IntervalTimer);

  if (Settings::load<Settings::COMPANION>()) {
    startCompanionPairingTimer();
  }

  BootTimeline::mark(BootTimeline::UI_MENU_START);
  addMainMenu();
  BootTimeline::mark(BootTimeline::UI_MENU_DONE);

  setPresetPicker(Settings::load<Settings::PRESET_PICKER>());
  showIMUGestureWidgets(imuEnabledForUI());
  updateGestureTimer();

  m_GPS.startService();
  setDisplayMode(Settings::load<uint8_t>(Settings::DISPLAY_MODE));
  BootTimeline::mark(BootTimeline::UI_CTOR_DONE);
}

void UI::notifyGestureSettingsChanged(void) {
  m_GestureSettingsGeneration.fetch_add(1, std::memory_order_release);
}

void UI::startCompanionPairingTimer(void) {
  if (m_CompanionPairingTimer == nullptr) {
    m_CompanionPairingTimer = lv_timer_create(companionPairingTimer, 250, this);
  }
}

lv_group_t *UI::activeInputGroup(void) const {
  return m_ModalInputs.empty() ? m_Group : m_ModalInputs.back().group;
}

void UI::acquireModalInput(lv_obj_t *dialog,
                           std::initializer_list<lv_obj_t *> controls,
                           lv_obj_t *focus) {
  lv_group_t *current = activeInputGroup();
  modal_input_t input = {dialog, lv_group_create(), lv_group_get_focused(current)};
  for (lv_obj_t *control : controls) {
    addToInputGroup(input.group, control);
  }
  m_ModalInputs.push_back(input);

  // Modal footer controls are encoder-driven even when the page below was in
  // shutter, slider or preset mode. Keep the remembered page mode unchanged;
  // releaseModalInput restores it after the final dialog closes.
  configureControl(ControlMode::MENU, false);
  lv_indev_set_group(m_ButtonL, input.group);
  lv_indev_set_group(m_ButtonO, input.group);
  lv_indev_set_group(m_ButtonR, input.group);
  if (focus != nullptr) {
    lv_group_focus_obj(focus);
  }
}

void UI::releaseModalInput(lv_obj_t *dialog) {
  auto found =
      std::find_if(m_ModalInputs.begin(), m_ModalInputs.end(),
                   [dialog](const modal_input_t &input) { return input.dialog == dialog; });
  if (found == m_ModalInputs.end()) {
    return;
  }

  const bool wasActive = found == m_ModalInputs.end() - 1;
  lv_obj_t *previousFocus = found->previousFocus;
  lv_group_delete(found->group);
  m_ModalInputs.erase(found);
  if (!wasActive) {
    return;
  }

  lv_group_t *group = activeInputGroup();
  lv_indev_set_group(m_ButtonL, group);
  lv_indev_set_group(m_ButtonO, group);
  lv_indev_set_group(m_ButtonR, group);

  const bool connectVisible = group == m_Group && m_ConnectContext.cancel != nullptr
                              && lv_obj_is_valid(m_ConnectContext.cancel)
                              && m_ConnectContext.messageBox != nullptr
                              && lv_obj_is_valid(m_ConnectContext.messageBox)
                              && !lv_obj_has_flag(m_ConnectContext.messageBox, LV_OBJ_FLAG_HIDDEN);
  configureControl(connectVisible ? ControlMode::MENU : ControlMode::REVERT, false);

  if (connectVisible) {
    lv_group_focus_obj(m_ConnectContext.cancel);
  } else if (inputObjectVisible(previousFocus) && lv_obj_get_group(previousFocus) == group) {
    lv_group_focus_obj(previousFocus);
  } else if (inputObjectVisible(lv_group_get_focused(group))) {
    // The underlying modal may already have selected another footer control.
  } else if (group == m_Group) {
    lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
    const auto scan = m_Menu.find(m_ScanStr);
    lv_obj_t *fallback =
        inputObjectVisible(back) ? back : (scan != m_Menu.end() ? scan->second.button : nullptr);
    if (inputObjectVisible(fallback)) {
      lv_group_focus_obj(fallback);
    }
  }
}

void UI::startPairingTimer(void) {
  if (m_PairingTimer == nullptr) {
    m_PairingTimer = lv_timer_create(pairingTimer, 250, this);
  } else {
    lv_timer_resume(m_PairingTimer);
  }
}

void UI::stopPairingTimer(void) {
  if (m_PairingTimer != nullptr) {
    lv_timer_pause(m_PairingTimer);
  }
}

void UI::closePairingDialog(void) {
  if (m_PairingDialog != nullptr) {
    releaseModalInput(m_PairingDialog);
    if (lv_obj_is_valid(m_PairingDialog)) {
      lv_msgbox_close_async(m_PairingDialog);
    }
  }
  m_PairingDialog = nullptr;
  m_PairingCamera.reset();
  m_PairingIsCamera = false;

  // A second camera may have raised a request while this modal was visible.
  // Keep polling until that request gets its own modal instead of orphaning it
  // behind the first answer.
  bool pending = false;
  const auto connecting = Control::getInstance().getConnectingCamera();
  if (connecting && connecting->hasPendingPairing()) {
    pending = true;
  }
  if (!pending) {
    for (const auto &camera : Control::getInstance().getTargetCameras()) {
      if (camera && camera->hasPendingPairing()) {
        pending = true;
        break;
      }
    }
  }
  if (!pending) {
    stopPairingTimer();
  }
}

void UI::showCameraPairing(Camera *camera) {
  // One security prompt owns the screen at a time. Two live dialogs would each
  // restore page focus underneath the other one when closed.
  if ((camera == nullptr) || (m_PairingDialog != nullptr)
      || (m_CompanionPairingDialog != nullptr)) {
    return;
  }

  std::shared_ptr<Camera> owner = Control::getInstance().getConnectingCamera();
  if (owner.get() != camera) {
    owner.reset();
    for (const auto &targetCamera : Control::getInstance().getTargetCameras()) {
      if (targetCamera.get() == camera) {
        owner = targetCamera;
        break;
      }
    }
  }
  if (!owner || !owner->hasPendingPairing()) {
    return;
  }
  if (owner->pairingTimedOut()) {
    owner->cancelPairing();
    return;
  }

  const Camera::PairingType type = owner->getPairingType();
  if (type == Camera::PairingType::NONE) {
    return;
  }

  m_PairingCamera = owner;
  m_PairingIsCamera = true;
  m_PairingToken = owner->getPairingToken();
  m_PairingDialog = lv_msgbox_create(nullptr);
  lv_obj_set_width(m_PairingDialog, LV_PCT(100));
  lv_obj_set_style_max_width(m_PairingDialog, m_Width - 4, 0);
  lv_msgbox_add_title(m_PairingDialog, "Pair camera");

  lv_obj_t *content = lv_msgbox_get_content(m_PairingDialog);
  lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *name = lv_label_create(content);
  lv_label_set_text(name, owner->getDisplayName().c_str());
  lv_obj_set_width(name, LV_PCT(100));
  lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);

  const bool confirm = type == Camera::PairingType::NUMERIC_COMPARISON;
  lv_obj_t *instruction = nullptr;
  if (m_Height >= 170) {
    instruction = lv_label_create(content);
    lv_label_set_text(instruction,
                      confirm ? "Confirm it matches the camera" : "Enter this code on the camera");
    lv_obj_set_width(instruction, LV_PCT(100));
    lv_label_set_long_mode(instruction, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(instruction, LV_TEXT_ALIGN_CENTER, 0);
  }

  lv_obj_t *code = lv_label_create(content);
  lv_label_set_text_fmt(code, "%06lu", static_cast<unsigned long>(owner->getPairingCode()));
#if FURBLE_PANEL_80X160
  // The 80 px StickC panel always takes the narrow branch; naming only that
  // font keeps the unused 25 KB Montserrat 22 out of the image.
  lv_obj_set_style_text_font(code, &lv_font_montserrat_16, 0);
#else
  lv_obj_set_style_text_font(code, m_Width < 100 ? &lv_font_montserrat_16 : &lv_font_montserrat_22,
                             0);
#endif
  lv_obj_set_style_text_align(code, LV_TEXT_ALIGN_CENTER, 0);

  const bool narrowFooter = m_Width < 200;
  const auto fitFooterButton = [narrowFooter](lv_obj_t *button) {
    if (narrowFooter) {
      lv_obj_set_style_pad_hor(button, 3, 0);
      lv_obj_set_style_text_font(button, fontForTextSize(Settings::TEXT_SIZE_SMALL), 0);
    }
  };

  lv_obj_t *accept = nullptr;
  if (confirm) {
    accept = lv_msgbox_add_footer_button(m_PairingDialog, m_Width < 100 ? "Yes" : "Confirm");
    fitFooterButton(accept);
    lv_obj_add_event_cb(
        accept,
        [](lv_event_t *event) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(event));
          auto camera = ui->m_PairingCamera.lock();
          if (camera) {
            camera->answerPairing(true, ui->m_PairingToken);
          }
          ui->closePairingDialog();
        },
        LV_EVENT_CLICKED, this);
  }

  lv_obj_t *cancel = lv_msgbox_add_footer_button(m_PairingDialog, m_Width < 100 ? "No" : "Cancel");
  fitFooterButton(cancel);
  lv_obj_add_event_cb(
      cancel,
      [](lv_event_t *event) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(event));
        auto camera = ui->m_PairingCamera.lock();
        if (camera) {
          camera->cancelPairing(ui->m_PairingToken);
        }
        ui->closePairingDialog();
      },
      LV_EVENT_CLICKED, this);
  lv_obj_t *footer = lv_msgbox_get_footer(m_PairingDialog);
  if (narrowFooter && footer != nullptr) {
    lv_obj_set_style_pad_hor(footer, 2, 0);
    lv_obj_set_style_pad_column(footer, 2, 0);
  }

  lv_obj_update_layout(m_PairingDialog);
  if (lv_obj_get_height(m_PairingDialog) > lv_display_get_vertical_resolution(m_Display)) {
    const lv_font_t *small = fontForTextSize(Settings::TEXT_SIZE_SMALL);
    lv_obj_set_style_pad_all(m_PairingDialog, 2, 0);
    if (content != nullptr) {
      lv_obj_set_style_pad_all(content, 2, 0);
    }
    lv_obj_set_style_text_font(name, small, 0);
    if (instruction != nullptr) {
      lv_obj_set_style_text_font(instruction, small, 0);
    }
    lv_obj_set_style_text_font(code, small, 0);
    if (footer != nullptr) {
      lv_obj_set_style_pad_all(footer, 2, 0);
    }
    lv_obj_update_layout(m_PairingDialog);
  }
  // Encoder input for the footer, including the non-touch boards whose page
  // routing maps the buttons to fixed coordinates. The modal group also keeps
  // the page underneath out of reach while the code is on screen.
  acquireModalInput(m_PairingDialog, {accept, cancel}, accept != nullptr ? accept : cancel);
}

void UI::pairingTimer(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("pairing_timer");
  auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
  if (ui->m_PairingDialog != nullptr) {
    auto camera = ui->m_PairingCamera.lock();
    if (!camera || !camera->hasPendingPairing()) {
      ui->closePairingDialog();
    } else if (camera->getPairingToken() != ui->m_PairingToken) {
      // A disconnect and retry replaced the request while this modal was up.
      // Rebuild it against the new code instead of answering a prompt the user
      // never saw.
      ui->closePairingDialog();
      ui->showCameraPairing(camera.get());
    } else if (camera->pairingTimedOut()) {
      camera->cancelPairing(ui->m_PairingToken);
      ui->closePairingDialog();
    }
    return;
  }
  auto connecting = Control::getInstance().getConnectingCamera();
  if (connecting && connecting->hasPendingPairing()) {
    ui->showCameraPairing(connecting.get());
    return;
  }
  for (const auto &camera : Control::getInstance().getTargetCameras()) {
    if (camera && camera->hasPendingPairing()) {
      ui->showCameraPairing(camera.get());
      return;
    }
  }
  ui->stopPairingTimer();
}

void UI::closeCompanionPairingDialog(void) {
  if (m_CompanionPairingDialog != nullptr) {
    releaseModalInput(m_CompanionPairingDialog);
    if (lv_obj_is_valid(m_CompanionPairingDialog)) {
      lv_msgbox_close_async(m_CompanionPairingDialog);
    }
    m_CompanionPairingDialog = nullptr;
  }
}

void UI::closeConnectErrorDialog(void) {
  if (m_ConnectErrorDialog != nullptr) {
    releaseModalInput(m_ConnectErrorDialog);
    if (lv_obj_is_valid(m_ConnectErrorDialog)) {
      lv_msgbox_close_async(m_ConnectErrorDialog);
    }
    m_ConnectErrorDialog = nullptr;
  }
}

void UI::showConnectError(const char *title, const char *text) {
  if (m_ConnectErrorDialog != nullptr) {
    if (lv_obj_is_valid(m_ConnectErrorDialog)) {
      return;
    }
    // The box went away with its screen. Drop the dangling handle rather than
    // letting it block the prompt for the rest of the session.
    releaseModalInput(m_ConnectErrorDialog);
    m_ConnectErrorDialog = nullptr;
  }

  m_ConnectErrorDialog = lv_msgbox_create(nullptr);
  // A message box is LV_SIZE_CONTENT by default, so a prose string makes it
  // wider than the panel and the text is clipped on both edges: on the 135x240
  // StickS3 the title rendered as "lost" and the body as "M X100VI no long /
  // his pairing. Put th". The instruction the user has to act on is the whole
  // point of this box, so bind it to the display and wrap the body, the same
  // shape the low battery box and the connect progress box use.
  lv_obj_set_width(m_ConnectErrorDialog, LV_PCT(100));
  // Height has the same failure one axis over: the wrapped body plus a footer
  // button is taller than the panel, and the OK button itself was drawn off the
  // bottom of the StickS3. It is fixed by the fit pass below, once the children
  // exist and the assembled height can be measured. A max_height style is
  // deliberately not used: it clamps the box while the content keeps its
  // natural height, so the footer still ends up outside.

  lv_obj_t *heading = lv_msgbox_add_title(m_ConnectErrorDialog, title);
  // The header is a flex row, so bind the title to the room it has and wrap it.
  // Deliberately not LV_LABEL_LONG_DOT: LVGL rewrites the label's own text to
  // insert the ellipsis, so an ellipsized title is invisible to
  // `ui.connect_error`, which reads that text back. "Already saved" is 13
  // characters and does not fit one 80x160 line, so a dotted title would have
  // been silently truncated on the smallest panel with nothing to catch it.
  // Wrapping costs a line there and keeps the words.
  lv_obj_set_flex_grow(heading, 1);
  lv_label_set_long_mode(heading, LV_LABEL_LONG_WRAP);

  // Every caller composes the message as "<camera>: <instruction>". Split on
  // that first separator and give the camera a line of its own that ellipsizes.
  // A name grows to model plus serial once PR #266 lands, so it can be 25
  // characters, which wraps to three lines on an 80x160 panel and pushes the
  // instruction out of the box entirely. The instruction is the part the user
  // has to act on, so it is the part that must always render whole. A message
  // with no separator simply becomes the body.
  const std::string message(text == nullptr ? "" : text);
  const size_t split = message.find(": ");
  lv_obj_t *who = nullptr;
  if (split != std::string::npos) {
    who = lv_msgbox_add_text(m_ConnectErrorDialog, message.substr(0, split).c_str());
    lv_label_set_long_mode(who, LV_LABEL_LONG_DOT);
    lv_obj_set_width(who, LV_PCT(100));
  }

  lv_obj_t *body = lv_msgbox_add_text(
      m_ConnectErrorDialog,
      (split == std::string::npos) ? message.c_str() : message.substr(split + 2).c_str());
  lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(body, LV_PCT(100));

  lv_obj_t *ok = lv_msgbox_add_footer_button(m_ConnectErrorDialog, "OK");
  // Modal input ownership makes the button encoder-operable on no-touch boards.
  lv_obj_add_event_cb(
      ok,
      [](lv_event_t *event) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(event));
        ui->closeConnectErrorDialog();
      },
      LV_EVENT_CLICKED, this);

  // Fit pass.
  //
  // "Fits" is not "the outer box ends inside the display". A message box clips
  // its content area, so the box can end at the last row of the panel while the
  // body label runs six pixels past the clip box and the last line of the
  // instruction is drawn at half height and cut. That is exactly what 80x160
  // did while every assertion passed. The acceptance test is therefore the
  // content's scroll extent: anything hidden means not fitted.
  const int32_t limit = lv_display_get_vertical_resolution(m_Display);
  lv_obj_t *content = lv_msgbox_get_content(m_ConnectErrorDialog);

  auto fitted = [&]() {
    lv_obj_update_layout(m_ConnectErrorDialog);
    if (lv_obj_get_height(m_ConnectErrorDialog) > limit) {
      return false;
    }
    if (content == nullptr) {
      return true;
    }
    return (lv_obj_get_scroll_bottom(content) <= 0) && (lv_obj_get_scroll_top(content) <= 0);
  };

  // Step one is the font. An 80x160 panel fits about eight characters of the
  // theme font per line, which is not enough for a whole instruction, so drop
  // the text to the board's small font. That is the same font the Small text
  // size setting selects on that board, not a new size, and it only happens
  // where the alternative is unreadable.
  const lv_font_t *small = fontForTextSize(Settings::TEXT_SIZE_SMALL);
  if (!fitted()) {
    lv_obj_set_style_text_font(body, small, 0);
    if (who != nullptr) {
      lv_obj_set_style_text_font(who, small, 0);
    }
    // The title goes with it. At 80 px the theme font wraps "Pairing lost" onto
    // two lines, and those two lines cost more of the panel than the words are
    // worth when the instruction underneath is the part being cut off.
    lv_obj_set_style_text_font(heading, small, 0);
    // Reclaim the theme padding as well. On a panel this small the margins cost
    // whole lines of the instruction, and a line of text is worth more here
    // than a few pixels of air. Wider content also means fewer wrapped lines.
    lv_obj_set_style_pad_all(m_ConnectErrorDialog, 2, 0);
    if (content != nullptr) {
      lv_obj_set_style_pad_all(content, 2, 0);
    }
  }

  // Step two is the footer, which the first version of this pass never touched.
  // On an 80x160 panel the OK row is about a quarter of the display and it was
  // still carrying the theme font and the theme padding while the title, the
  // name and the body had all been shrunk. Those are the six pixels the last
  // line of the instruction was missing.
  if (!fitted()) {
    // Sizing the rows explicitly, not just trimming their padding. The theme
    // gives the header and the footer a row height of their own, and the title
    // is flex-grown so it stretches to whatever the row decided: measured on
    // 80x160 the header and the footer were 43 px each, 86 px of chrome on a
    // 160 px panel, while the whole instruction had 62 px to live in.
    const int32_t row = lv_font_get_line_height(small) + 8;

    lv_obj_t *header = lv_msgbox_get_header(m_ConnectErrorDialog);
    if (header != nullptr) {
      lv_obj_set_style_pad_all(header, 2, 0);
      // Content sized, not pinned to one row: the title wraps rather than
      // ellipsizing, so the header has to be allowed the second line.
      lv_obj_set_height(header, LV_SIZE_CONTENT);
    }

    lv_obj_t *footer = lv_msgbox_get_footer(m_ConnectErrorDialog);
    if (footer != nullptr) {
      lv_obj_set_style_pad_all(footer, 2, 0);
      lv_obj_set_height(footer, row);
    }
    lv_obj_set_style_pad_all(ok, 2, 0);
    lv_obj_set_style_text_font(ok, small, 0);
    lv_obj_set_height(ok, row - 4);
  }

  // Step three, and only if none of that was enough: pin the camera name to a
  // single ellipsized line. LV_LABEL_LONG_DOT clips to the label's height and a
  // content sized label grows to hold every wrapped line, so the height has to
  // be set for the ellipsis to happen at all, and it has to be set after the
  // font decision above because the line height depends on which font won.
  //
  // This step is last because it is the only one that loses information. A
  // panel with room shows the whole name over as many lines as it takes; a
  // panel without room trades the tail of the name for the whole instruction,
  // which is the part the user has to act on.
  if ((who != nullptr) && !fitted()) {
    const lv_font_t *font = lv_obj_get_style_text_font(who, LV_PART_MAIN);
    if (font != nullptr) {
      lv_obj_set_height(who, lv_font_get_line_height(font));
    }
  }

  // Backstop. If even that overruns the display, give the surplus back to the
  // content area so the box still ends inside the panel and the OK button stays
  // reachable. This leaves a scroll extent behind on purpose, which
  // `ui.modal_overflow` reports as a failure: a box nobody can fully read is a
  // bug, and the scenarios should say so rather than hide it.
  lv_obj_update_layout(m_ConnectErrorDialog);
  const int32_t overshoot = lv_obj_get_height(m_ConnectErrorDialog) - limit;
  if ((overshoot > 0) && (content != nullptr)) {
    const int32_t room = lv_obj_get_height(content) - overshoot;
    lv_obj_set_height(content, (room > 0) ? room : 0);
    lv_obj_update_layout(m_ConnectErrorDialog);
  }

  acquireModalInput(m_ConnectErrorDialog, {ok}, ok);
}

void UI::stopCompanionPairingTimer(void) {
  closeCompanionPairingDialog();
  if (m_CompanionPairingTimer != nullptr) {
    lv_timer_del(m_CompanionPairingTimer);
    m_CompanionPairingTimer = nullptr;
  }
}

void UI::companionPairingTimer(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("companion_pairing_timer");
  auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
  auto &companion = Companion::getInstance();
  if (!companion.isEnabled() || !companion.hasPendingPairing()) {
    ui->closeCompanionPairingDialog();
    return;
  }

  if (ui->m_CompanionPairingDialog != nullptr) {
    return;
  }

  // Serialize with the camera pairing modal. The timer keeps running while the
  // companion request is pending, so it opens on the next tick after the
  // camera prompt closes.
  if (ui->m_PairingDialog != nullptr) {
    return;
  }

  ui->m_CompanionPairingDialog = lv_msgbox_create(nullptr);
  // The default content-sized msgbox is wider than the 135 px Stick panel and
  // clipped the title, number and footer pills. Keep it inside the panel with a
  // symmetric margin and reuse the compact camera-pairing layout.
  lv_obj_set_width(ui->m_CompanionPairingDialog, LV_PCT(100));
  lv_obj_set_style_max_width(ui->m_CompanionPairingDialog, ui->m_Width - 12, 0);
  lv_msgbox_add_title(ui->m_CompanionPairingDialog, "Pair device");

  lv_obj_t *content = lv_msgbox_get_content(ui->m_CompanionPairingDialog);
  lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *instruction = nullptr;
  if (ui->m_Height >= 170) {
    instruction = lv_label_create(content);
    lv_label_set_text(instruction, "Confirm this number");
    lv_obj_set_width(instruction, LV_PCT(100));
    lv_label_set_long_mode(instruction, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(instruction, LV_TEXT_ALIGN_CENTER, 0);
  }

  lv_obj_t *code = lv_label_create(content);
  lv_label_set_text_fmt(code, "%06lu",
                        static_cast<unsigned long>(companion.getPendingPairingPin()));
  lv_obj_set_style_text_font(code, fontForTextSize(Settings::load<Settings::TEXT_SIZE>()), 0);
  lv_obj_set_style_text_align(code, LV_TEXT_ALIGN_CENTER, 0);

  const bool narrowFooter = ui->m_Width < 200;
  const auto fitFooterButton = [narrowFooter](lv_obj_t *button) {
    if (narrowFooter) {
      lv_obj_set_style_pad_hor(button, 3, 0);
      lv_obj_set_style_text_font(button, &lv_font_montserrat_12, 0);
    }
  };

  lv_obj_t *accept =
      lv_msgbox_add_footer_button(ui->m_CompanionPairingDialog, narrowFooter ? "Yes" : "Accept");
  fitFooterButton(accept);
  // The dedicated modal group below keeps both buttons encoder-operable without
  // exposing background page controls.
  lv_obj_add_event_cb(
      accept,
      [](lv_event_t *event) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(event));
        Companion::getInstance().confirmPairing(true);
        ui->closeCompanionPairingDialog();
      },
      LV_EVENT_CLICKED, ui);

  lv_obj_t *reject =
      lv_msgbox_add_footer_button(ui->m_CompanionPairingDialog, narrowFooter ? "No" : "Reject");
  fitFooterButton(reject);
  lv_obj_add_event_cb(
      reject,
      [](lv_event_t *event) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(event));
        Companion::getInstance().confirmPairing(false);
        ui->closeCompanionPairingDialog();
      },
      LV_EVENT_CLICKED, ui);

  lv_obj_t *footer = lv_msgbox_get_footer(ui->m_CompanionPairingDialog);
  if (narrowFooter && footer != nullptr) {
    lv_obj_set_style_pad_hor(footer, 2, 0);
    lv_obj_set_style_pad_column(footer, 2, 0);
  }

  lv_obj_update_layout(ui->m_CompanionPairingDialog);
  if (lv_obj_get_height(ui->m_CompanionPairingDialog)
      > lv_display_get_vertical_resolution(ui->m_Display)) {
    const lv_font_t *small = fontForTextSize(Settings::TEXT_SIZE_SMALL);
    lv_obj_set_style_pad_all(ui->m_CompanionPairingDialog, 2, 0);
    if (content != nullptr) {
      lv_obj_set_style_pad_all(content, 2, 0);
    }
    if (instruction != nullptr) {
      lv_obj_set_style_text_font(instruction, small, 0);
    }
    lv_obj_set_style_text_font(code, small, 0);
    if (footer != nullptr) {
      lv_obj_set_style_pad_all(footer, 2, 0);
    }
    lv_obj_update_layout(ui->m_CompanionPairingDialog);
  }

  ui->acquireModalInput(ui->m_CompanionPairingDialog, {accept, reject}, accept);
}

#if FURBLE_LILYGO_BOARD
namespace {
bool navRolePressed(LilyGo::Nav role) {
  return LilyGo::Buttons::getInstance().pressed(role);
}

// The keyboard controller answers only after the peripheral rail has been up
// for a few hundred milliseconds, so the probe in initInputDevices() can fail on
// a cold battery boot. Retrying from the UI loop, every 100 cycles, keeps a slow
// keyboard from disabling the only input device the board has for the session.
bool s_LilyGoInputReady = false;
uint32_t s_LilyGoInputRetry = 0;
}  // namespace

/*
 * The LilyGO input roles.
 *
 * The left role also carries the keyboard's Backspace, which the vendor
 * keyboard firmware sends as 0x08, the trackball's Left and Up switches, the
 * T-Watch Ultra's AXP2101 power key and the T-Beam's BOOT button. The select
 * role carries the trackball center switch, the T-Watch Ultra's BOOT button,
 * the T-Beam's power key and the keyboard's Enter; each row's facts say which
 * switch fills which role. Everything the UI already does for a
 * physical button then applies unchanged: the long-press menu on the left
 * role, the press edge that reopens companion advertising, and the wake that a
 * press on a blanked panel performs.
 */
void UI::navLeftRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  const bool pressed = navRolePressed(LilyGo::Nav::LEFT);
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }
  data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void UI::navSelectRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  const bool pressed = navRolePressed(LilyGo::Nav::SELECT);
  if (ui->handleDisplayInput(drv, data, pressed, false)) {
    return;
  }
  data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void UI::navRightRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  const bool pressed = navRolePressed(LilyGo::Nav::RIGHT);
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }
  data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
#endif  // FURBLE_LILYGO_BOARD

void UI::buttonPWRRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  bool pressed = M5.BtnPWR.isPressed();
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }

  if (M5.BtnPWR.isReleased()) {
    data->state = LV_INDEV_STATE_RELEASED;
  } else if (pressed) {
    data->state = LV_INDEV_STATE_PRESSED;
  }
}

// read power button for M5StickC and M5StickCPlus
void UI::buttonPEKRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  bool held = M5.BtnPWR.isPressed();
  if (ui->handleLeftLongPress(drv, held)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  bool pressed = Platform::getInstance().getPWRClickCount() > 0;
  if (ui->handleDisplayInput(drv, data, pressed, false)) {
    return;
  }

  if (pressed) {
    data->state = LV_INDEV_STATE_PRESSED;
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

void UI::buttonARead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  bool pressed = M5.BtnA.isPressed();
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }

  if (M5.BtnA.isReleased()) {
    data->state = LV_INDEV_STATE_RELEASED;
  } else if (pressed) {
    data->state = LV_INDEV_STATE_PRESSED;
  }
}

void UI::buttonBRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  bool pressed = M5.BtnB.isPressed();
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }

  if (M5.BtnB.isReleased()) {
    data->state = LV_INDEV_STATE_RELEASED;
  } else if (pressed) {
    data->state = LV_INDEV_STATE_PRESSED;
  }
}

void UI::buttonCRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  bool pressed = M5.BtnC.isPressed();
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  if (ui->handleDisplayInput(drv, data, pressed, true)) {
    return;
  }

  if (M5.BtnC.isReleased()) {
    data->state = LV_INDEV_STATE_RELEASED;
  } else if (pressed) {
    data->state = LV_INDEV_STATE_PRESSED;
  }
}

void UI::touchRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto count = M5.Touch.getCount();
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  if (ui->handleDisplayInput(drv, data, count > 0, true)) {
    return;
  }

  if (count == 0) {
    data->state = LV_INDEV_STATE_RELEASED;
  } else {
    auto touch = M5.Touch.getDetail(0);
    data->state = LV_INDEV_STATE_PRESSED;
    data->point.x = touch.x;
    data->point.y = touch.y;
  }
}

uint32_t UI::inputKey(lv_indev_t *drv) const {
  if (drv == m_ButtonL) {
    return m_KeyLeft;
  }
  if (drv == m_ButtonO) {
    return m_KeyEnter;
  }
  if (drv == m_ButtonR) {
    return m_KeyRight;
  }
  return 0;
}

bool UI::handleDisplayInput(lv_indev_t *drv,
                            lv_indev_data_t *data,
                            bool pressed,
                            bool releaseExpected) {
  // Any physical press may mean the user is reaching for the companion app,
  // whatever the display state or control mode. Only a press edge across all
  // inputs reopens the fast advertising window; see PressEdge.
  if (m_PressEdge.sample(inputBit(drv), pressed)) {
    Companion::getInstance().boostAdvertising();
  }

  if (m_SwallowInput) {
    // Swallow every source until all of them report released. On touch
    // boards one tap drives the touch indev and a synthesized button indev,
    // so swallowing only the waking source would let the other one through.
    data->state = LV_INDEV_STATE_RELEASED;
    if (pressed && releaseExpected) {
      m_SwallowPending |= inputBit(drv);
    } else {
      m_SwallowPending &= ~inputBit(drv);
    }
    if (m_SwallowPending == 0) {
      m_SwallowInput = false;
    }
    return true;
  }

  if (!m_DisplayOff || !pressed || isBlindRemoteInput(drv)) {
    return false;
  }

  wakeDisplay();
  // the swallowed press never reaches LVGL, so record the activity here
  lv_display_trigger_activity(m_Display);
  data->state = LV_INDEV_STATE_RELEASED;
  if (releaseExpected) {
    m_SwallowInput = true;
    m_SwallowPending = inputBit(drv);
  }
  return true;
}

bool UI::handleLeftLongPress(lv_indev_t *drv, bool pressed) {
  if (drv != m_ButtonL) {
    return false;
  }

  if (!pressed) {
    const bool handled = m_LeftLongPressHandled;
    // A handled long press skips handleDisplayInput() on release, so clear
    // the press-edge bit here or the next press would not count as an edge.
    m_PressEdge.release(inputBit(drv));
    m_LeftPressed = false;
    m_LeftLongPressHandled = false;
    m_LeftPressTick = 0;
    return handled;
  }

  if (!m_LeftPressed) {
    m_LeftPressed = true;
    m_LeftPressTick = tick();
  }

  if (m_LeftLongPressHandled) {
    return true;
  }

  if ((tick() - m_LeftPressTick) < LEFT_LONG_PRESS_MS) {
    return false;
  }

  m_LeftLongPressHandled = true;
  m_SwallowPending &= static_cast<uint8_t>(~inputBit(drv));
  if (m_SwallowPending == 0) {
    m_SwallowInput = false;
  }
  if (m_DisplayOff) {
    wakeDisplay();
  }
  navigateBack();
  return true;
}

void UI::navigateBack(void) {
  // A modal owns input while it is open. A physical long press must not
  // navigate the page behind it and run that page's exit handlers.
  if (!m_ModalInputs.empty()) {
    return;
  }

  if ((m_MainMenu.main == nullptr) || !lv_obj_is_valid(m_MainMenu.main)) {
    return;
  }

  lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
  if ((back == nullptr) || !lv_obj_is_valid(back)) {
    return;
  }

  // Some connected and remote pages hide or disable the visual back arrow.
  // The raw left-button escape is deliberately stronger than that policy.
  lv_obj_remove_state(back, LV_STATE_DISABLED);
  lv_obj_clear_flag(back, LV_OBJ_FLAG_HIDDEN);
  if (m_Group != nullptr) {
    lv_group_set_editing(m_Group, false);
  }
  lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
  configureControl(ControlMode::MENU);
}

uint8_t UI::inputBit(lv_indev_t *drv) const {
  if (drv == m_ButtonL) {
    return 0x01;
  }
  if (drv == m_ButtonO) {
    return 0x02;
  }
  if (drv == m_ButtonR) {
    return 0x04;
  }
  if (drv == m_Touch) {
    return 0x08;
  }
  return 0;
}

bool UI::isBlindRemoteInput(lv_indev_t *drv) const {
  return isBlindRemoteActive() && ((drv == m_ButtonO) || (drv == m_ButtonR));
}

bool UI::isBlindRemoteActive(void) const {
  // A security prompt owns the screen. Blind-remote input has no visible
  // target, so a dark-screen press must wake the panel and be swallowed rather
  // than confirm a code the user cannot see.
  const bool promptOpen = (m_PairingDialog != nullptr) || (m_CompanionPairingDialog != nullptr);
  return (m_DisplayOffMode == 2) && !M5.Touch.isEnabled() && !promptOpen
         && (m_ControlMode == ControlMode::SHUTTER);
}

void UI::sleepDisplay(void) {
  if (m_DisplayOff) {
    return;
  }

  // The panel datasheets require 120 ms from Sleep Out to the next Sleep In.
  // Refuse to sleep too soon after a wake, the inactivity timer retries.
  if ((tick() - m_WakeTick) < DISPLAY_SLEEP_DWELL_MS) {
    return;
  }

  // A panel-off period must not leave the user's discovery scan running at
  // full receive duty. Only stop it while Control is idle: Fujifilm Secure and
  // Nikon run their saved-camera reconnect scan through the same singleton, and
  // stopping that would fail a connect whose camera advertises later in the
  // window.
  auto &scan = Scan::getInstance();
  if (scan.isActive() && (Control::getInstance().getState() == Control::STATE_IDLE)) {
    scan.stop();
    if (m_ScanFinished != nullptr) {
      lv_obj_remove_flag(m_ScanFinished, LV_OBJ_FLAG_HIDDEN);
    }
  }

  // Do not enter SLPIN with a frame still in flight; the panel would be
  // commanded to sleep mid-transfer.
  Display::sleep();
  m_SleepTick = tick();
  m_DisplayOff = true;
  m_DisplayState = DisplayState::OFF;
  Feedback::getInstance().setDisplayOff(true);
  Platform::getInstance().setDisplayOff(true);
#if defined(FURBLE_SIM)
  Sim::profilerSetDisplayState("off");
#endif
  lv_timer_pause(m_IconTimer);
  // Nobody can see the panel. Stop recording invalidations so periodic setters
  // cannot resume the refresh timer and render frames that are never flushed.
  // LVGL keeps the refresh timer paused while nothing is invalid.
  lv_display_enable_invalidation(m_Display, false);

  // The backlight PWM no longer needs a fixed APB clock while the panel sleeps.
  Power::getInstance().release(Power::LockType::APB_FREQ_MAX, "display");
}

void UI::wakeDisplay(void) {
  if (!m_DisplayOff) {
    return;
  }

  // The ILI934x pair needs 120 ms this way too, from Sleep In to the next
  // Sleep Out (ILI9342C V101 8.2.11, 8.2.12), so it is required on
  // m5stack-core, m5stack-core2 and the core usb debug profile. ST7789 and
  // ST7796 bound only Sleep Out to the next Sleep In, which sleepDisplay()
  // gates, plus 5 ms after SLPIN or SLPOUT before any other command. M5GFX
  // 0.2.27 writes the bare command and no delay, so both 120 ms waits are
  // furble's and satisfy all four panels. No Control mutex is held here.
  uint32_t elapsed = tick() - m_SleepTick;
  if (elapsed < DISPLAY_SLEEP_DWELL_MS) {
    vTaskDelay(pdMS_TO_TICKS(DISPLAY_SLEEP_DWELL_MS - elapsed));
  }

  // Acquire before wakeup because M5GFX restores the backlight during wakeup.
  Power::getInstance().acquire(Power::LockType::APB_FREQ_MAX, "display");
  // A timed wake restores the brightness M5GFX last applied, which is the dim
  // value in the staged mode. Restore the configured level so the screen does
  // not come back at minimum brightness.
  Display::wakeup(Settings::load<uint8_t>(Settings::BRIGHTNESS));
  m_WakeTick = tick();
  m_DisplayOff = false;
  // Invalidation was disabled while the panel slept, so LVGL believes the old
  // frame is still on the glass. Re-enable it and redraw the active screen once
  // when a live panel is attached.
  if (Display::ready()) {
    lv_display_enable_invalidation(m_Display, true);
    lv_obj_invalidate(lv_screen_active());
  }
  m_DisplayState = DisplayState::ACTIVE;
  // Console mode keeps the panel logically off even after a wake event from
  // the inactivity sleep, so the status LED follows the combined state.
  Platform::getInstance().setDisplayOff(m_DisplayConsole);
  Feedback::getInstance().setDisplayOff(false);
#if defined(FURBLE_SIM)
  Sim::profilerSetDisplayState("on");
#endif
  lv_timer_resume(m_IconTimer);
  // Deliberately no lv_display_trigger_activity() here. A wake is not user
  // activity, the input path that saw a real press triggers it itself. The
  // low battery warning also wakes the panel and must not postpone auto off.
}

size_t UI::inactivityIndex(uint8_t value) {
  size_t closest = 0;
  uint8_t distance = UINT8_MAX;

  for (size_t index = 0; index < m_InactivityValues.size(); index++) {
    uint8_t candidate = m_InactivityValues[index];
    uint8_t current = (value > candidate) ? (value - candidate) : (candidate - value);
    if (current < distance) {
      distance = current;
      closest = index;
    }
  }

  return closest;
}

void UI::displayFlush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);
  auto *ui = static_cast<UI *>(lv_display_get_user_data(disp));

  if ((ui != nullptr) && ui->m_DisplayOff) {
    // The panel is in SLPIN. sleepDisplay() disables invalidation, so only a
    // frame already pending at sleep time can reach here. Swapping and pushing
    // pixels nobody can see costs CPU, bus time, and a DMA completion for no
    // output. Report the flush as done so LVGL can keep its bookkeeping moving;
    // wakeDisplay() invalidates the screen so the next visible frame is complete.
#if defined(FURBLE_SIM)
    ui->m_FlushedWhileOff++;
#endif
    lv_disp_flush_ready(disp);
    return;
  }

#if defined(FURBLE_SIM)
  if (ui != nullptr) {
    ui->m_FlushCount++;
  }
  Sim::profilerFlushedPixels(static_cast<uint64_t>(w) * h);
#endif
#if FURBLE_HAS_OWN_PANEL
  if (!Display::ready()) {
    lv_disp_flush_ready(disp);
    return;
  }
#endif
  lv_draw_sw_rgb565_swap(px_map, w * h);
  Display::screen().pushImageDMA<uint16_t>(area->x1, area->y1, w, h,
                                           reinterpret_cast<uint16_t *>(px_map));
  if ((ui != nullptr) && ui->m_SingleBuffer) {
    // M5GFX only queues the SPI DMA. With one LVGL buffer the next render
    // would overwrite the pixels still being shifted out, so wait for the
    // transfer before reporting the flush complete. The two-buffer path keeps
    // the overlap and does not pay this wait.
#if defined(FURBLE_SIM)
    ui->m_FlushWaitCount++;
#endif
    Display::screen().waitDMA();
  }
  lv_disp_flush_ready(disp);
}

uint32_t UI::tick(void) {
  return Platform::getInstance().tick();
}

void UI::initInputDevices(void) {
  m_Group = lv_group_create();
  lv_group_set_default(m_Group);

  m_ButtonL = lv_indev_create();
  lv_indev_set_type(m_ButtonL, LV_INDEV_TYPE_ENCODER);
  lv_indev_set_user_data(m_ButtonL, this);
  lv_indev_set_group(m_ButtonL, m_Group);

  m_ButtonO = lv_indev_create();
  lv_indev_set_type(m_ButtonO, LV_INDEV_TYPE_ENCODER);
  lv_indev_set_user_data(m_ButtonO, this);
  lv_indev_set_group(m_ButtonO, m_Group);

  m_ButtonR = lv_indev_create();
  lv_indev_set_type(m_ButtonR, LV_INDEV_TYPE_ENCODER);
  lv_indev_set_user_data(m_ButtonR, this);
  lv_indev_set_group(m_ButtonR, m_Group);

#if FURBLE_LILYGO_BOARD
  // No M5 board answers here: the LilyGO images pin M5GFX at a display-less M5
  // name only to suppress the probe, and M5Unified reports that name. The real
  // input devices come from the LilyGO facts row, including the AXP2101 power
  // key Platform::update() polls. A three-key tier for a two-control board is
  // the remaining UI item in plans/390-tbeam-supreme-port.md.
  lv_indev_set_read_cb(m_ButtonL, navLeftRead);
  lv_indev_set_read_cb(m_ButtonO, navSelectRead);
  lv_indev_set_read_cb(m_ButtonR, navRightRead);
  s_LilyGoInputReady = LilyGo::Buttons::getInstance().begin();
  s_LilyGoInputRetry = 0;
#else
  switch (M5.getBoard()) {
    case m5::board_t::board_M5StickC:
    case m5::board_t::board_M5StickCPlus:
      lv_indev_set_read_cb(m_ButtonL, buttonPEKRead);
      lv_indev_set_read_cb(m_ButtonO, buttonARead);
      lv_indev_set_read_cb(m_ButtonR, buttonBRead);
      break;

    case m5::board_t::board_M5StickCPlus2:
    case m5::board_t::board_M5StickS3:
      lv_indev_set_read_cb(m_ButtonL, buttonPWRRead);
      lv_indev_set_read_cb(m_ButtonO, buttonARead);
      lv_indev_set_read_cb(m_ButtonR, buttonBRead);
      break;

    // The CoreS3 and SE have no front buttons and their touch ends at y 239, so
    // M5Unified's virtual BtnA/B/C (raw y >= 240) never fire: the panel is the
    // input and the callbacks below read released. No touch button strip is
    // taken, since each touch in it would also press a button. The SE runs the
    // unknown profile row (plans/393-cores3-port.md).
    case m5::board_t::board_M5StackCoreS3:
    case m5::board_t::board_M5StackCoreS3SE:
    case m5::board_t::board_M5Tough:
    case m5::board_t::board_M5StackCore2:
      m_Touch = lv_indev_create();
      lv_indev_set_type(m_Touch, LV_INDEV_TYPE_POINTER);
      lv_indev_set_user_data(m_Touch, this);
      lv_indev_set_read_cb(m_Touch, touchRead);
      __attribute__((fallthrough));

    case m5::board_t::board_M5Stack:
      lv_indev_set_read_cb(m_ButtonL, buttonARead);
      lv_indev_set_read_cb(m_ButtonO, buttonBRead);
      lv_indev_set_read_cb(m_ButtonR, buttonCRead);
      break;

    default:
      ESP_LOGE("ui", "Unknown hardware, not configuring input devices");
  }
#endif  // FURBLE_LILYGO_BOARD

#if defined(FURBLE_SIM)
  // The simulator's pointer clicks are much easier to over-hold than a real
  // tact switch. Keep a normal click free of repeats and only start repeating
  // after one second, matching the hardware's intended long-press feel.
  for (lv_indev_t *indev : {m_ButtonL, m_ButtonO, m_ButtonR}) {
    if (indev != nullptr) {
      lv_indev_set_long_press_time(indev, 1000);
      lv_indev_set_long_press_repeat_time(indev, 250);
    }
  }
#endif
}

void UI::setTheme(const std::string &name, uint8_t textSize) {
  lv_display_t *display = lv_display_get_default();
  // The default theme fills focused rows, selected roller parts and buttons
  // with the primary colour and draws their text in white. The stock blue and
  // orange only reach 3.1:1 and 2.2:1 against white, so both accents use a
  // darker shade that clears 4.5:1 for normal-size text. The Default theme's
  // focus ring is darkened to stay above 3:1 on its white page.
  lv_color_t primary = LV_COLOR_MAKE(0x19, 0x76, 0xD2);
  lv_color_t secondary = lv_color_black();
  bool dark = false;
  static lv_theme_t theme;
  static lv_style_t style_img;
  static lv_style_t style_bg;
  static lv_style_t style_button;
  static lv_style_t style_disable;
  static lv_style_t style_no_shadow;

  lv_style_init(&style_img);
  lv_style_init(&style_bg);
  lv_style_init(&style_button);
  lv_style_init(&style_disable);
  lv_style_init(&style_no_shadow);

  lv_style_set_shadow_width(&style_no_shadow, 0);

  // fully recolor black pixels in images
  lv_style_set_image_recolor_opa(&style_img, LV_OPA_COVER);

  // add 40% opacity for disabled widgets
  lv_style_set_text_opa(&style_disable, LV_OPA_40);
  lv_style_set_image_opa(&style_disable, LV_OPA_40);

  // Make the focus ring explicit and bold so the selected item is obvious in
  // every theme. Without this the ring inherits the LVGL default width and
  // opacity, which reads weakly on switches and rollers in the light Default
  // theme where the outline sits on a white background. The per-theme
  // outline_color set below still controls the hue.
  lv_style_set_outline_width(&style_button, 3);
  lv_style_set_outline_opa(&style_button, LV_OPA_COVER);
  lv_style_set_outline_pad(&style_button, 2);

  if (name == "Dark") {
    dark = true;
    lv_style_set_image_recolor(&style_img, lv_color_white());
    lv_style_set_bg_color(&style_bg, lv_color_black());
    lv_style_set_outline_color(&style_button, LV_COLOR_MAKE(127, 255, 0));
  } else if (name == "Mono Furble") {
    dark = true;
    // Dark orange keeps white text and white focused icons above 4.5:1 on the
    // filled selection. Recolouring icons white instead of the fill colour
    // also keeps the icon of the selected row visible.
    primary = LV_COLOR_MAKE(0xC4, 0x50, 0x00);
    lv_style_set_image_recolor(&style_img, lv_color_white());
    lv_style_set_image_recolor(&style_button, lv_color_white());
    lv_style_set_bg_color(&style_bg, lv_color_black());
    lv_style_set_outline_color(&style_button, lv_color_white());
  } else {
    // Default
    dark = false;

    // lighten focused images
    lv_style_set_image_recolor_opa(&style_button, LV_OPA_50);

    lv_style_set_outline_color(&style_button, LV_COLOR_MAKE(0xE6, 0x51, 0x00));
  }

  lv_theme_t *theme_default =
      lv_theme_default_init(display, primary, secondary, dark, fontForTextSize(textSize));
  theme = *theme_default;
  lv_theme_set_parent(&theme, theme_default);
  lv_theme_set_apply_cb(&theme, [](lv_theme_t *th, lv_obj_t *obj) {
    // The focus outline belongs on the focusable item container only. Menu rows
    // set LV_OBJ_FLAG_STATE_TRICKLE, so focusing a row propagates
    // LV_STATE_FOCUSED to its child icon and label. Attaching style_button (which
    // carries the outline) to those children draws a second and third ring inside
    // the row. Keep the outline off image and label widgets. Menu row containers
    // are excluded as well: the LVGL default theme already fills a focused
    // lv_menu_cont with the primary accent colour, so the ring on top of that
    // fill is a redundant second highlight. Switches, rollers, sliders and
    // plain buttons get no focus fill from the theme, so the ring stays their
    // only focus cue.
    const bool outlineTarget = !lv_obj_check_type(obj, &lv_image_class)
                               && !lv_obj_check_type(obj, &lv_label_class)
                               && !lv_obj_check_type(obj, &lv_menu_cont_class);
    if (lv_obj_check_type(obj, &lv_button_class) || lv_obj_check_type(obj, &lv_roller_class)
        || lv_obj_check_type(obj, &lv_slider_class) || lv_obj_check_type(obj, &lv_switch_class)) {
      lv_obj_add_style(obj, &style_button, LV_STATE_FOCUS_KEY);
    } else if (!lv_obj_check_type(obj, &lv_button_class)
               && !lv_obj_check_type(obj, &lv_msgbox_footer_button_class)) {
      lv_obj_add_style(obj, &style_bg, LV_STATE_DEFAULT);
    }

    lv_obj_add_style(obj, &style_no_shadow, LV_STATE_DEFAULT);
    lv_obj_add_style(obj, &style_img, LV_STATE_DEFAULT);
    if (outlineTarget) {
      lv_obj_add_style(obj, &style_button, LV_STATE_FOCUSED);
    }
    lv_obj_add_style(obj, &style_disable, LV_STATE_DISABLED);
  });
  lv_display_set_theme(display, &theme);
}

void UI::shutterLock(Control &control) {
  if (!m_ShutterLock) {
    control.sendCommand(Control::CMD_SHUTTER_PRESS);
    Feedback::getInstance().signal(Feedback::SHUTTER_FIRED);
    m_ShutterLock = true;
    ESP_LOGI("ui", "SHUTTER LOCKED");

    if (M5.Touch.isEnabled()) {
      lv_obj_add_state(m_OK, LV_STATE_DISABLED);
      lv_obj_add_state(m_Right, LV_STATE_DISABLED);
      lv_obj_set_style_bg_image_src(m_ShutterLockIcon, &icon_lock, 0);
    } else {
      lv_obj_set_style_bg_image_src(m_ShutterLockIcon, &icon_lock_24, 0);
      lv_obj_set_style_radius(m_ShutterLockIcon, (ICON_HEADER_SIZE / 2), LV_PART_MAIN);
    }
  }
}

void UI::shutterUnlock(Control &control) {
  if (m_ShutterLock) {
    control.sendCommand(Control::CMD_SHUTTER_RELEASE);
    m_ShutterLock = false;
    ESP_LOGI("ui", "SHUTTER UNLOCKED");

    if (M5.Touch.isEnabled()) {
      lv_obj_remove_state(m_OK, LV_STATE_DISABLED);
      // Unlocking ends the held exposure, it does not grant a focus primitive.
      // A session without one keeps the focus indicator disabled.
      if (m_CapabilityFocus) {
        lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
      }
      lv_obj_set_style_bg_image_src(m_ShutterLockIcon, &icon_lock_open_right, 0);
    } else {
      lv_obj_set_style_bg_image_src(m_ShutterLockIcon, &icon_lock_open_right_24, 0);
      lv_obj_set_style_radius(m_ShutterLockIcon, 0, LV_PART_MAIN);
    }
  }
}

void UI::handleShutter(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  auto &control = Control::getInstance();
  lv_event_code_t code = lv_event_get_code(e);

  if (ui->m_ControlMode == ControlMode::PRESET) {
    if (code == LV_EVENT_RELEASED) {
      ui->presetConfirm();
    }
    return;
  }

  switch (code) {
    case LV_EVENT_PRESSED:
      if (ui->m_FocusPressed) {
        ui->shutterLock(control);
      } else if (!ui->m_ShutterLock) {
        control.sendCommand(Control::CMD_SHUTTER_PRESS);
        Feedback::getInstance().signal(Feedback::SHUTTER_FIRED);
      }
      break;
    case LV_EVENT_RELEASED:
      if (ui->m_ShutterLock) {
        if (!ui->m_FocusPressed) {
          ui->shutterUnlock(control);
        }
      } else {
        control.sendCommand(Control::CMD_SHUTTER_RELEASE);
      }
      break;
    default:
      break;
  }
}

void UI::handleButtonMode(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  if (Settings::load<Settings::BUTTON_MODE>() != Settings::BUTTON_MODE_ONE_BUTTON_VALUE) {
    handleShutter(e);
    return;
  }

  auto &control = Control::getInstance();
  const lv_event_code_t code = lv_event_get_code(e);
  auto *indev = lv_indev_active();
  uint8_t streak = indev == nullptr ? 0 : lv_indev_get_short_click_streak(indev);
#if defined(FURBLE_SIM)
  // Headless scenarios cannot drive LVGL's real click-streak timing, so they
  // inject the streak the dispatch should classify. The 400 ms window itself
  // stays a hardware concern; this only feeds the classification input.
  if (ui->m_SimClickStreakActive) {
    streak = ui->m_SimClickStreak;
  }
#endif

  switch (code) {
    case LV_EVENT_PRESSED:
    {
      if (ui->m_ShutterLock || ui->m_ButtonModeFocusPressed || ui->m_ButtonModeShutterPressed) {
        break;
      }
      ui->m_ButtonModeLongPressed = false;
      // Defer the single-click focus action. Firing focus eagerly on the first
      // press leaked a stray focus tap before every double click and
      // click-then-hold. Instead, focus only engages when this first press is
      // held (LONG_PRESSED). A press that follows a recent short click is the
      // second half of a multi-click gesture (double click or click-then-hold),
      // so it drives the shutter directly with no leading focus. A quick release
      // makes the shutter tap; a held release makes a sustained shutter press.
      const bool followsClick = (ui->m_ButtonModeClickStreak >= 1)
                                && (lv_tick_diff(lv_tick_get(), ui->m_ButtonModeLastClick)
                                    <= BUTTON_MODE_CLICK_WINDOW_MS);
      if (followsClick) {
        control.sendCommand(Control::CMD_SHUTTER_PRESS);
        ui->m_ButtonModeShutterPressed = true;
        // Consume the click so the release does not re-arm another shutter.
        ui->m_ButtonModeClickStreak = 0;
      }
      break;
    }
    case LV_EVENT_LONG_PRESSED:
      // LVGL can send the initial long press twice. Require release first.
      if (ui->m_ButtonModeLongPressed) {
        break;
      }
      ui->m_ButtonModeLongPressed = true;
      // A held first press with no shutter already in flight is the single
      // press-and-hold focus gesture. A session without a focus primitive must
      // not send it, the same rule handleFocus() applies to the two-indicator
      // control.
      if (ui->m_CapabilityFocus && !ui->m_ButtonModeShutterPressed
          && !ui->m_ButtonModeFocusPressed) {
        control.sendCommand(Control::CMD_FOCUS_PRESS);
        ui->m_ButtonModeFocusPressed = true;
      }
      break;
    case LV_EVENT_RELEASED:
      if (ui->m_ButtonModeShutterPressed) {
        control.sendCommand(Control::CMD_SHUTTER_RELEASE);
        ui->m_ButtonModeShutterPressed = false;
      }
      if (ui->m_ButtonModeFocusPressed) {
        control.sendCommand(Control::CMD_FOCUS_RELEASE);
        ui->m_ButtonModeFocusPressed = false;
      }
      ui->m_ButtonModeLongPressed = false;
      break;
    case LV_EVENT_SHORT_CLICKED:
      // Record the short click so a press within the streak window is treated
      // as the second half of a multi-click gesture. A lone short click does
      // nothing on its own.
      ui->m_ButtonModeClickStreak = streak;
      ui->m_ButtonModeLastClick = lv_tick_get();
      break;
    default:
      break;
  }
}

void UI::handleFocus(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  auto &control = Control::getInstance();
  lv_event_code_t code = lv_event_get_code(e);

  if (ui->m_ControlMode == ControlMode::PRESET) {
    if ((code == LV_EVENT_PRESSED) || (code == LV_EVENT_LONG_PRESSED_REPEAT)) {
      ui->presetStep(1);
    }
    return;
  }

  // A camera class with no half-press primitive must not emit a focus command.
  // Ricoh has no focus opcode, LUMIX `01`/`02` are Confirm and Start, and the
  // Nikon Remote profile has no focus command at all.
  if (!ui->m_CapabilityFocus) {
    return;
  }

  switch (code) {
    case LV_EVENT_PRESSED:
      ui->m_FocusPressed = true;
      if (ui->m_ShutterLock) {
        ui->shutterUnlock(control);
      } else {
        control.sendCommand(Control::CMD_FOCUS_PRESS);
      }
      break;
    case LV_EVENT_RELEASED:
      ui->m_FocusPressed = false;
      if (!ui->m_ShutterLock) {
        control.sendCommand(Control::CMD_FOCUS_RELEASE);
      }
      break;
    default:
      break;
  }
}

void UI::handleShutterLock(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  auto &control = Control::getInstance();
  lv_event_code_t code = lv_event_get_code(e);

  // Bug in LVGL?
  // Initial long pressed is triggered twice, fix with requiring release event
  static bool released = true;

  switch (code) {
    case LV_EVENT_LONG_PRESSED:
      if (released) {
        if (ui->m_ShutterLock) {
          ui->shutterUnlock(control);
        } else if (ui->m_CapabilityBulb) {
          ui->shutterLock(control);
        } else {
          // A locked exposure needs a release command. Ricoh has no stop
          // primitive, so the shutter would stay pressed until the link drops.
          ESP_LOGW("ui", "Shutter lock refused: the session cannot end a held exposure");
        }
        released = false;
      }
      break;
    case LV_EVENT_RELEASED:
      released = true;
      break;
    default:
      break;
  }
}

void UI::prepareShutterControl(void) {
  lv_obj_add_event_cb(
      m_Left,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        lv_event_code_t code = lv_event_get_code(e);
        if (ui->m_ControlMode == ControlMode::PRESET) {
          if ((code == LV_EVENT_PRESSED) || (code == LV_EVENT_LONG_PRESSED_REPEAT)) {
            ui->presetStep(-1);
          }
          return;
        }

        if (code == LV_EVENT_CLICKED) {
          lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
          lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
          ui->configureControl(ControlMode::MENU);
        }
      },
      LV_EVENT_ALL, this);

  lv_obj_add_event_cb(m_OK, handleButtonMode, LV_EVENT_ALL, this);

  lv_obj_add_event_cb(m_Right, handleFocus, LV_EVENT_ALL, this);
}

void UI::updateGpsIcon(status_t *status) {
  if (status->gps->isEnabled() || (status->gps->getSource() == GPS::SOURCE_COMPANION)) {
    lv_obj_clear_flag(status->gpsIcon, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(status->gpsIcon, LV_OBJ_FLAG_HIDDEN);
  }
}

lv_obj_t *UI::addIcon(const lv_image_dsc_t *symbol) {
  lv_obj_t *icon = lv_image_create(m_Header);

  setIcon(icon, symbol);

  return icon;
}

void UI::setIcon(lv_obj_t *icon, const lv_image_dsc_t *symbol) {
  lv_obj_set_size(icon, ICON_HEADER_SIZE, ICON_HEADER_SIZE);
  lv_image_set_src(icon, symbol);
}

// The floating right legend covers only the vertical band its box occupies, so
// only rows that intersect that band have to keep its column clear. Rows above
// and below it keep the full page width. A row can scroll into or out of the
// band, so the widths are re-evaluated on the page's SCROLL and SCROLL_END
// events rather than once at page load.
void UI::measureLegendBand(lv_obj_t *legend) {
  if ((legend == nullptr) || !lv_obj_is_valid(legend)) {
    m_LegendBandTop = 0;
    m_LegendBandBottom = -1;
    return;
  }
  lv_area_t area;
  lv_obj_get_coords(legend, &area);
  m_LegendBandTop = area.y1;
  m_LegendBandBottom = area.y2;
}

bool UI::hasFloatingLegendBand(void) {
  return (floatingIndicatorReserve() > 0) && (m_LegendBandBottom >= m_LegendBandTop);
}

bool UI::rowIntersectsLegendBand(const lv_obj_t *row) {
  if ((row == nullptr) || (m_LegendBandBottom < m_LegendBandTop)) {
    return false;
  }
  lv_area_t area;
  lv_obj_get_coords(row, &area);
  return (area.y2 >= m_LegendBandTop) && (area.y1 <= m_LegendBandBottom);
}

void UI::applyLegendBandWidths(lv_obj_t *page, bool settle, bool pinBottom, bool labels) {
  if ((page == nullptr) || !lv_obj_is_valid(page)) {
    return;
  }
  const int32_t indicator = floatingIndicatorReserve();
  const int32_t reserve = indicator > 0 ? indicator + LEGEND_GAP : 0;
  // Without a floating legend there is no band and no row may be resized.
  // This matters on Bottom placement and on touch builds, where the reservation
  // is zero but the page is still built through this path.
  const bool bandValid = (reserve > 0) && (m_LegendBandBottom >= m_LegendBandTop);
  if (!bandValid && !settle) {
    return;
  }
  // Remember whether the page was scrolled to its bottom under the widths the
  // user was actually looking at. Narrowing a row at the band can make it
  // taller, which extends the content after the scroll position was already
  // clamped; without this the bottom row would sit below the new extent until
  // another scroll. Sample before the layout update below, which is what
  // applies the new row widths.
  bool wasAtBottom = false;
  if (settle) {
    if (pinBottom) {
      wasAtBottom = lv_obj_get_scroll_bottom(page) <= 0;
    }
    lv_obj_update_layout(page);
  }
  const int32_t fullWidth = lv_obj_get_content_width(page);
  if (fullWidth <= 0) {
    return;
  }
  // Most pages are a list of row containers. A page built as one full-height
  // container of centred widgets has a single child whose box spans the page,
  // so it intersects every band and keeps receiving the reservation.
  // A label that does not fit the width it was given wraps and the page scrolls
  // vertically. Circular label scrolling invalidates even hidden pages on
  // every frame, so it cannot be used for these eager-built menu rows.
  // Rows are lv_menu_cont children; a direct button or label child is still
  // sized with them because it can sit in the legend's column too.
  // A row only moves when a row above it changes height, so a top-to-bottom
  // sweep settles. Each pass re-reads the positions the previous pass moved;
  // the bound stops a pathological page from looping.
  const uint32_t passes = settle ? (lv_obj_get_child_count(page) + 2) : 1;
  for (uint32_t pass = 0; pass < passes; pass++) {
    bool widthChangedAny = false;
    for (uint32_t i = 0; i < lv_obj_get_child_count(page); i++) {
      lv_obj_t *row = lv_obj_get_child(page, i);
      if ((row == nullptr) || !lv_obj_is_valid(row) || lv_obj_has_flag(row, LV_OBJ_FLAG_FLOATING)
          || lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN)) {
        continue;
      }
      bool widthChanged = false;
      bool rowInBand = false;
      if (bandValid) {
        // The legend's measured display-coordinate band, against the row's own
        // box. lv_obj_get_coords includes the page's scroll offset, so this is
        // the row's current position on the panel, not its content position.
        rowInBand = rowIntersectsLegendBand(row);
        // The row's own box, not its padding. A child is clipped to its
        // parent's box, so padding alone still lets a roller or switch enter the
        // reserved strip. Recompute from the page so loading twice cannot shrink
        // it twice.
        const int32_t desired = rowInBand ? (fullWidth - reserve) : fullWidth;
        if (lv_obj_get_width(row) != desired) {
          lv_obj_set_width(row, desired);
          widthChanged = true;
          widthChangedAny = true;
        }
        // Menu pages centre their rows on the cross axis. Move the narrowed row
        // left by the half-width LVGL would otherwise leave on both sides, so
        // the entire reservation stays beside the right-hand legend.
        const int32_t translate = rowInBand ? -(reserve / 2) : 0;
        if (lv_obj_get_style_translate_x(row, LV_PART_MAIN) != translate) {
          lv_obj_set_style_translate_x(row, translate, LV_PART_MAIN);
        }
        // An info page is one full-height container of wrapped text, so it is in
        // the band at every scroll position. The reservation already keeps its
        // text clear of the legend, so its own right padding would only take a
        // second gap from what is left. On the 80 px StickC that left 34 px and
        // broke "Reset:" over five lines, taller than the viewport.
        if (lv_obj_has_flag(row, LV_OBJ_FLAG_USER_1)) {
          bool padChanged = false;
          if (rowInBand) {
            if (lv_obj_get_style_pad_right(row, LV_PART_MAIN) != 0) {
              lv_obj_set_style_pad_right(row, 0, LV_PART_MAIN);
              padChanged = true;
            }
          } else {
            padChanged = lv_obj_remove_local_style_prop(row, LV_STYLE_PAD_RIGHT, LV_PART_MAIN);
          }
          widthChanged = widthChanged || padChanged;
          widthChangedAny = widthChangedAny || padChanged;
        }
      }
      if (!labels) {
        // Mid-gesture passes change only the row box. Label widths, long modes
        // and button wrapping all invalidate or re-measure text and can change
        // a row's height, so they wait for the scroll-end settle.
        continue;
      }
      // A row that owns a horizontal control (the Feedback output roller, a
      // slider or a roller row) keeps its own internal layout. Narrowing the row
      // is still required for the legend column; only the label rewrap below is
      // skipped, because wrapping the label beside a roller stacks the row.
      bool rowHasControl = false;
      if (reserve > 0) {
        for (uint32_t j = 0; j < lv_obj_get_child_count(row); j++) {
          lv_obj_t *child = lv_obj_get_child(row, j);
          if ((child != nullptr)
              && (lv_obj_check_type(child, &lv_roller_class)
                  || lv_obj_check_type(child, &lv_slider_class)
                  || lv_obj_check_type(child, &lv_switch_class))) {
            rowHasControl = true;
            break;
          }
        }
      }
      for (uint32_t j = 0; j < lv_obj_get_child_count(row); j++) {
        lv_obj_t *child = lv_obj_get_child(row, j);
        if ((child == nullptr) || !lv_obj_is_valid(child)
            || !lv_obj_check_type(child, &lv_label_class)) {
          continue;
        }
        if ((settle || widthChanged) && lv_obj_has_flag(child, LV_OBJ_FLAG_USER_1)) {
          // Give deliberately wrapped content-sized labels the row's final pixel
          // width so LVGL computes their real multi-line height before drawing.
          lv_obj_set_style_max_width(child, lv_obj_get_content_width(row), LV_PART_MAIN);
        }
        if ((reserve > 0) && !rowHasControl) {
          const lv_label_long_mode_t mode = lv_label_get_long_mode(child);
          if ((mode == LV_LABEL_LONG_SCROLL) || (mode == LV_LABEL_LONG_SCROLL_CIRCULAR)) {
            lv_label_set_long_mode(child, LV_LABEL_LONG_WRAP);
          }
        }
        if ((widthChanged || rowInBand) && (reserve > 0) && lv_obj_check_type(row, &lv_button_class)
            && !lv_obj_has_flag(child, LV_OBJ_FLAG_USER_2)) {
          // A narrowed button label must wrap inside the smaller button instead
          // of clipping "Restart to apply" to "Restart to a". Mark it so a
          // settle pass does not request another pass on every iteration.
          lv_obj_add_flag(child, LV_OBJ_FLAG_USER_2);
          lv_obj_set_width(child, LV_PCT(100));
          lv_label_set_long_mode(child, LV_LABEL_LONG_WRAP);
          widthChangedAny = true;
        }
      }
    }
    if (!settle || !widthChangedAny) {
      break;
    }
    // Wrapping changes a row's height, which moves every row below it. Refresh
    // the page so the next pass measures the rows against their real positions.
    lv_obj_update_layout(page);
  }
  if (settle) {
    lv_obj_update_layout(page);
    if (wasAtBottom) {
      const int32_t below = lv_obj_get_scroll_bottom(page);
      if (below > 0) {
        lv_obj_scroll_by(page, 0, -below, LV_ANIM_OFF);
      }
    }
  }
}

void UI::legendBandDeferred(void *arg) {
  auto *page = static_cast<lv_obj_t *>(arg);
  if ((page == nullptr) || !lv_obj_is_valid(page)) {
    return;
  }
  lv_obj_remove_flag(page, LV_OBJ_FLAG_USER_4);
  // A mid-gesture pass only updates the row boxes. It must not settle the
  // layout, pin the bottom or touch label modes; those belong to SCROLL_END.
  applyLegendBandWidths(page, false, false, false);
}

void UI::legendBandScrollEvent(lv_event_t *e) {
  auto *page = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
  // A child's event can bubble into the page; only the page's own scroll moves
  // its rows through the legend band.
  if ((page == nullptr) || !lv_obj_is_valid(page) || (lv_event_get_target(e) != page)) {
    return;
  }
  if (lv_event_get_code(e) == LV_EVENT_SCROLL_END) {
    // Settle immediately once the gesture stops, including encoder focus
    // scrolling that never sends a separate frame event.
    // Cancel the pass a SCROLL frame queued. It would run after this settle,
    // re-read the rows at their settled positions, change their widths again
    // and, being non-settling, leave the bottom row below the new extent.
    if (lv_obj_has_flag(page, LV_OBJ_FLAG_USER_4)) {
      lv_obj_remove_flag(page, LV_OBJ_FLAG_USER_4);
      lv_async_call_cancel(legendBandDeferred, page);
    }
    applyLegendBandWidths(page, true, true);
    return;
  }
  // Never reflow from inside the scroll callback: a size change there can
  // invalidate the scroll area and feed back into the gesture. Coalesce all
  // scroll frames into one async pass on the next LVGL cycle instead.
  if (lv_obj_has_flag(page, LV_OBJ_FLAG_USER_4)) {
    return;
  }
  lv_obj_add_flag(page, LV_OBJ_FLAG_USER_4);
  lv_async_call(legendBandDeferred, page);
}

void UI::reserveLegendColumns(lv_obj_t *page) {
  if (page == nullptr) {
    return;
  }
  // The reservation is band scoped, so it has to follow a page that scrolls: a
  // row entering the band narrows, and one leaving it gets the full width back.
  // Install the handler once per page; LV_EVENT_SCROLL_END settles the pass with
  // a layout refresh between rows, while SCROLL stays allocation and
  // layout-update free.
  if (!lv_obj_has_flag(page, LV_OBJ_FLAG_USER_2)) {
    lv_obj_add_flag(page, LV_OBJ_FLAG_USER_2);
    // SCROLL frames only queue one coalesced async pass; the geometry change
    // happens outside the callback and does not settle the page. SCROLL_END
    // performs the full settle and bottom pin.
    lv_obj_add_event_cb(page, legendBandScrollEvent, LV_EVENT_SCROLL, page);
    lv_obj_add_event_cb(page, legendBandScrollEvent, LV_EVENT_SCROLL_END, page);
  }
  applyLegendBandWidths(page, true);
  // lv_menu_set_page() raises LV_EVENT_VALUE_CHANGED before it refreshes the
  // header mode, so the row positions read inside that event are not final.
  // Re-run once on the next LVGL cycle, after the page is attached and laid
  // out, and before the first frame the user sees. The flag keeps a page load
  // from queueing one callback per row built into it.
  if (!lv_obj_has_flag(page, LV_OBJ_FLAG_USER_3)) {
    lv_obj_add_flag(page, LV_OBJ_FLAG_USER_3);
    lv_async_call(
        [](void *arg) {
          auto *deferred = static_cast<lv_obj_t *>(arg);
          if ((deferred == nullptr) || !lv_obj_is_valid(deferred)) {
            return;
          }
          lv_obj_remove_flag(deferred, LV_OBJ_FLAG_USER_3);
          applyLegendBandWidths(deferred, true);
        },
        page);
  }
}

int32_t UI::floatingIndicatorReserve(void) {
  // The Stick boards float m_Left, m_OK and m_Right over the page instead of
  // reserving a navbar row, so full width content draws under the right one.
  // Everything else reserves a navbar and needs nothing kept clear.
  //
  // Only in BUTTONS placement. In BOTTOM the right legend is in the navigation
  // band with the other two and nothing is drawn over the page, so a row that
  // gave up width there would be giving it up for nothing.
  //
  // This is applied per row rather than as page padding, so centred content and
  // controls share the same stable boundary while the page scrolls.
  if (!legendSelectable() || (legendPlacement() != Settings::LEGEND_BUTTONS)) {
    return 0;
  }
  // The legend's own width, not an assumed one. UI::UI() sizes the button before
  // sampling it, so the reservation matches the box actually drawn. It is
  // recorded there because the pages that reserve the column are built from
  // static helpers.
  return (m_LegendWidth > 0) ? m_LegendWidth : ICON_HEADER_SIZE;
}

/**
 * Static labels never animate.
 *
 * A menu or setting caption is fixed text that should fit its row. If a large
 * font makes it wider, ellipsize with LV_LABEL_LONG_DOT instead of running a
 * circular marquee while the user is reading. Dynamic values that can be long
 * (camera names, spinner values, battery rows) keep their own mode.
 */
static void setStaticLabelMode(lv_obj_t *label) {
  lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
}

#if defined(FURBLE_SIM)
/** Count labels still running a circular marquee under one page. */
static size_t countScrollLabels(lv_obj_t *root) {
  if (root == nullptr) {
    return 0;
  }
  size_t count = 0;
  if (lv_obj_check_type(root, &lv_label_class)
      && (lv_label_get_long_mode(root) == LV_LABEL_LONG_SCROLL_CIRCULAR)) {
    count++;
  }
  const uint32_t children = lv_obj_get_child_count(root);
  for (uint32_t index = 0; index < children; index++) {
    count += countScrollLabels(lv_obj_get_child(root, index));
  }
  return count;
}
#endif

lv_obj_t *UI::addMenuItem(const menu_t &menu,
                          const lv_image_dsc_t *icon,
                          const char *text,
                          bool checkbox,
                          const int32_t col_pos,
                          const int32_t row_pos,
                          bool wrapText) {
  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  // The Connected page is the densest page on every board and the only one that
  // hides its back button, so it is the session root and none of its entries
  // can be dropped. Two of the fixes below are scoped to it.
  [[maybe_unused]] const bool connectedPage = menu.page == m_Menu.at(m_ConnectedStr).page;
  // Whether this row is on the home page. Declared once rather than per panel
  // branch: every branch below and the grid cell computation after them use it,
  // and a panel class with no branch of its own (the T-Watch Ultra's 410x502)
  // used to reach the grid code with no declaration at all.
  [[maybe_unused]] const bool mainPage = menu.page == m_MainMenu.page;
#if FURBLE_PANEL_320X240
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  // Every grid row is content-sized so the name under its icon is never
  // clipped below a fixed-height slice. The tighter horizontal and vertical
  // padding gives a 14 px name room in the 80 px cell without touching the
  // neighbouring label, and the page scrolls once four rows stop fitting.
  lv_obj_set_height(cont, LV_SIZE_CONTENT);
  lv_obj_set_style_pad_all(cont, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_row(cont, 2, LV_STATE_DEFAULT);
#else
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_ROW);
#if FURBLE_PANEL_135X240
  // The device walk kept the home row spacing and accepted vertical scrolling
  // instead of shrinking the chosen font or removing its icons. A 2 px
  // icon-to-label gap and 6 px side padding free enough width for a short row
  // like "Sensors" to fit beside the floating right indicator instead of
  // splitting its last letter.
  const int32_t pad = connectedPage ? 0 : (mainPage ? 3 : 6);
  lv_obj_set_style_pad_top(cont, pad, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(cont, pad, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(cont, 6, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(cont, 6, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_column(cont, 2, LV_STATE_DEFAULT);
#elif FURBLE_PANEL_80X160
  // 80x160 is the shortest panel. Trim the per-row padding so the home menu
  // (Connect, Scan, Delete, IR, Settings, Level, Power off) fits without
  // scrolling. It has no icons, so a row is one text line plus the padding
  // and the text size grows it. This board defaults to Small and clamps Large
  // to Normal; at padding 1 seven Normal rows overflow by 5 px, at zero
  // padding they fit. The home page therefore joins the Connected page,
  // which carries the most rows now that it also holds the Cameras entry, at
  // zero padding. Other pages keep 1, matching the large narrow panels
  // above. home-seven-rows-large.txt guards this on the touch layout; this
  // board ships the physical-button layout, where the home menu still fits at
  // Normal. stick-notouch-layout-80.txt measures that layout.
  const int32_t pad = (connectedPage || mainPage) ? 0 : 1;
  lv_obj_set_style_pad_top(cont, pad, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(cont, pad, LV_STATE_DEFAULT);
#elif FURBLE_PANEL_128X64
  // A 64-row panel has no vertical room for the theme's menu_cont padding.
  lv_obj_set_style_pad_top(cont, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(cont, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(cont, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(cont, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_column(cont, 2, LV_STATE_DEFAULT);
#endif
#endif
  lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);

#if FURBLE_PANEL_80X160
  // screen is too small for icons
#else
  if (icon) {
    lv_obj_t *img = lv_image_create(cont);
    lv_obj_set_size(img, ICON_MENU_SIZE, ICON_MENU_SIZE);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    lv_image_set_src(img, icon);
    // Every 320x240 grid cell starts at the top of its content-sized row, so
    // the icon and its name define the row height together.
    lv_obj_set_grid_cell(cont, LV_GRID_ALIGN_STRETCH, col_pos, 1, LV_GRID_ALIGN_START, row_pos, 1);
  }
#endif

  if (checkbox) {
    lv_obj_t *check = lv_checkbox_create(cont);
    lv_checkbox_set_text(check, text);
    lv_obj_set_width(check, LV_PCT(100));
    lv_obj_add_flag(check, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    addToInputGroup(menu.group, check);
    return check;
  } else {
    lv_obj_t *label = lv_label_create(cont);
    lv_label_set_text(label, text);
    if (icon) {
#if FURBLE_PANEL_320X240
      lv_obj_set_style_text_font(label, fontForIconMenu(Settings::load<Settings::TEXT_SIZE>()), 0);
      // Tighten the grid label tracking instead of pulling another LVGL font
      // face into the binary. A 76 px cell then holds names like "Connect",
      // "Settings" and "Bluetooth" on one line; Large keeps its larger face.
      lv_obj_set_style_text_letter_space(label, -1, 0);
      // Wrap inside the cell rather than scroll across it. The rows size to
      // their content now, so the name is visible instead of clipped away, and
      // a scrolling name would animate every visible cell for as long as the
      // page is open.
      lv_obj_set_width(label, LV_PCT(100));
      lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
      lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
#else
      // Keep the full name inside the row and let the page scroll vertically.
      // Circular scrolling repaints eager-built rows even while their page is
      // hidden, breaking the steady-state redraw budget.
      lv_obj_set_flex_grow(label, 1);
      lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
#endif
    } else if (wrapText) {
      // A camera name is composed by the vendor client, so it can be wider than
      // an 80x160 row. Wrap it instead of scrolling it.
      // LV_LABEL_LONG_SCROLL_CIRCULAR runs a permanent animation that
      // invalidates the row on every frame, which is the redraw trap the
      // project guide names, and it hides most of the name at any instant.
      // rebuildCamerasPage() already made the same choice for the same reason.
      //
      // Only the rows whose text is a camera name ask for this. The camera row
      // is not the only icon-less menu item, which is what PR #266 assumed:
      // "Feedback Events" is icon-less too, and wrapping it to a second line
      // overflowed the 135x240 Feedback page by 13 px.
      // reserveLegendColumns() narrows the complete row when the floating
      // legend is present. Do not reserve that width again as label padding.
      lv_obj_set_width(label, LV_PCT(100));
      lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
      // Camera names deliberately wrap instead of animating. Keep the page-load
      // fit pass from converting this explicit choice to a circular scroller.
      lv_obj_add_flag(label, LV_OBJ_FLAG_USER_1);
    } else {
      // An iconless submenu row has only this label. Use the full row width and
      // wrap at every placement: with Bottom/Off the reserve is zero, so a
      // conditional width left long names at natural width and clipped them.
      lv_obj_set_width(label, LV_PCT(100));
      lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    }
    lv_obj_add_flag(cont, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(cont, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_flag(cont, LV_OBJ_FLAG_STATE_TRICKLE);
    addToInputGroup(menu.group, cont);
  }

  return cont;
}

lv_obj_t *UI::addSettingItem(lv_obj_t *page, const char *symbol, Settings::type_t setting) {
  lv_obj_t *obj = lv_menu_cont_create(page);
  lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_ROW_WRAP);
#if FURBLE_PANEL_128X64
  // Keep each switch row to the compact line height on the 64-row OLED.
  lv_obj_set_style_pad_top(obj, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(obj, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(obj, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(obj, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_row(obj, 0, LV_STATE_DEFAULT);
#endif

  // The timed-wake switch is the fifth row on the Stick timer page and sits
  // beside the floating right indicator. Keep only this newly added row clear;
  // reserving every settings row would needlessly shrink unrelated pages.
  if (setting == Settings::IVL_SLEEP) {
    if (const int32_t reserve = floatingIndicatorReserve(); reserve > 0) {
      lv_obj_set_style_pad_right(obj, reserve, LV_PART_MAIN);
    }
  }

  if (symbol) {
    lv_obj_t *icon = lv_image_create(obj);
    lv_image_set_src(icon, symbol);
  }

  auto &s = Settings::get(setting);

  lv_obj_t *label = lv_label_create(obj);
  lv_label_set_text(label, s.name);
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  // Size the wrapping label explicitly. Content width plus max-width does not
  // give LVGL the wrapping height, and flex-grow lets the switch squeeze the
  // name below one glyph. Each complete name gets a row above its switch.
  lv_obj_set_width(label, LV_PCT(100));

  lv_obj_t *sw = lv_switch_create(obj);
#if FURBLE_PANEL_80X160 || FURBLE_PANEL_128X64
  // Sized to the row's text rather than to the theme's 50x25 default, which ate
  // most of an 80 px row. A track twice as wide as it is tall still reads as a
  // switch and still shows its state at a glance. The 128x64 OLED needs the
  // same fit to leave room for the menu rows above it.
  const int32_t swHeight =
      lv_font_get_line_height(fontForTextSize(Settings::load<Settings::TEXT_SIZE>()));
  lv_obj_set_size(sw, swHeight * 2, swHeight);
#endif
  lv_obj_add_flag(sw, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, sw);
#if defined(FURBLE_SIM)
  g_simSettingSwitches[static_cast<int>(setting)] = sw;
#endif
  bool enable = Settings::load<bool>(setting);
  lv_obj_add_state(sw, enable ? LV_STATE_CHECKED : LV_STATE_DEFAULT);
  if (setting == Settings::IMU_TRIG) {
    m_IMUGestureWidgets.push_back(obj);
    m_IMUGestureWidgets.push_back(sw);
  }
  lv_obj_add_event_cb(
      sw,
      [](lv_event_t *e) {
        const auto *setting = static_cast<Settings::setting_t *>(lv_event_get_user_data(e));
        lv_obj_t *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<bool>(setting->type, lv_obj_has_state(sw, LV_STATE_CHECKED));
        if (setting->type == Settings::CONN_SAVER) {
          Control::getInstance().setConnSaver(lv_obj_has_state(sw, LV_STATE_CHECKED));
        }
      },
      LV_EVENT_VALUE_CHANGED, const_cast<Settings::setting_t *>(&s));

  if (setting == Settings::IR) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          ui->updateIRMenuVisibility();
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::PRESET_PICKER) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          ui->setPresetPicker(lv_obj_has_state(sw, LV_STATE_CHECKED));
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::GPS_EXTRAP) {
    m_Status.gpsWidgets.push_back(obj);
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
          status->gps->reloadSetting();
        },
        LV_EVENT_VALUE_CHANGED, &m_Status);
  }

  if (setting == Settings::GPS) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
          status->gps->reloadSetting();
          showGPSWidgets(status, gpsEnabledForUI());
        },
        LV_EVENT_VALUE_CHANGED, &m_Status);
  }

  if (setting == Settings::SD_GPX) {
    m_StorageGPXSwitch = sw;
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *) {
          // the SD writer task applies the change, never mount from the UI task
          GPS::getInstance().reloadLogSettings();
          SD::getInstance().request(SD::request_t::RELOAD);
        },
        LV_EVENT_VALUE_CHANGED, NULL);
  }

  if (setting == Settings::IMU) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          notifyGestureSettingsChanged();
          ui->showIMUGestureWidgets(imuEnabledForUI());
          ui->updateGestureTimer();
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::IMU_TRIG) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          notifyGestureSettingsChanged();
          ui->updateGestureTimer();
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::GPS_MOTION) {
    m_Status.gpsWidgets.push_back(obj);
    if (!imuEnabledForUI()) {
      lv_obj_add_state(obj, LV_STATE_DISABLED);
      lv_obj_add_state(sw, LV_STATE_DISABLED);
    }

    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
          status->gps->reloadMotionSetting();
        },
        LV_EVENT_VALUE_CHANGED, &m_Status);
  }

  if (setting == Settings::SHOW_TITLE) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          ui->setShowTitle(lv_obj_has_state(sw, LV_STATE_CHECKED));
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::RECONNECT) {
    if (!enable) {
      lv_obj_add_flag(m_Status.reconnectIcon, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
          if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
            lv_obj_clear_flag(status->reconnectIcon, LV_OBJ_FLAG_HIDDEN);
            if (status->reconnectBackoff != nullptr) {
              lv_obj_remove_state(status->reconnectBackoff, LV_STATE_DISABLED);
            }
          } else {
            lv_obj_add_flag(status->reconnectIcon, LV_OBJ_FLAG_HIDDEN);
            if (status->reconnectBackoff != nullptr) {
              lv_obj_add_state(status->reconnectBackoff, LV_STATE_DISABLED);
            }
          }
        },
        LV_EVENT_VALUE_CHANGED, &m_Status);
  }

  if (setting == Settings::RECON_BACKOFF) {
    m_Status.reconnectBackoff = sw;
    if (!Settings::load<Settings::RECONNECT>()) {
      lv_obj_add_state(sw, LV_STATE_DISABLED);
    }
  }

  if (setting == Settings::COMPANION) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
            Companion::getInstance().reloadSetting(true);
            ui->startCompanionPairingTimer();
          } else {
            Companion::getInstance().reloadSetting(false);
            ui->stopCompanionPairingTimer();
          }
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  if (setting == Settings::IVL_SLEEP) {
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          if (ui->m_Intervalometer.m_SleepThreshold.m_Button == nullptr) {
            return;
          }
          if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
            lv_obj_clear_flag(ui->m_Intervalometer.m_SleepThreshold.m_Button, LV_OBJ_FLAG_HIDDEN);
          } else {
            lv_obj_add_flag(ui->m_Intervalometer.m_SleepThreshold.m_Button, LV_OBJ_FLAG_HIDDEN);
          }
        },
        LV_EVENT_VALUE_CHANGED, this);
  }

  return sw;
}

void UI::updateMultiConnectButton(lv_obj_t *button) {
  if (button == nullptr) {
    return;
  }

  size_t selected = 0;
  for (size_t n = 0; n < CameraList::size(); n++) {
    if (CameraList::get(n)->isActive()) {
      selected++;
    }
  }

  lv_obj_t *label = lv_obj_get_child(button, 0);
  if (label != nullptr) {
    char text[24];
    snprintf(text, sizeof(text), "Connect %u", static_cast<unsigned>(selected));
    if (strcmp(lv_label_get_text(label), text) != 0) {
      lv_label_set_text(label, text);
    }
  }

  if (selected == 0) {
    lv_obj_add_state(button, LV_STATE_DISABLED);
  } else {
    lv_obj_remove_state(button, LV_STATE_DISABLED);
  }
}

void UI::reloadCameraList(void) {
  CameraList::load();
  // The list now holds saved cameras, so a console 'pair' index no longer
  // names anything. Every CameraList::load() in the UI goes through here so
  // that stays true without each caller having to remember it.
  m_ScanListLive = false;
}

bool UI::multiConnectSelectionHas(const Settings::multiselect_t &selection, size_t index) {
  const auto camera = CameraList::get(index);
  // The stored format is fixed width, but the comparison still has to be over
  // the complete stored name: a prefix match marks a different body whose name
  // only agrees for the first MULTISELECT_NAME_MAX - 1 characters.
  return Settings::multiselectContains(selection, camera->getName().c_str());
}

void UI::refreshMultiConnectPage(void) {
  if (!Settings::load<Settings::MULTICONNECT>()) {
    return;
  }
  menu_t &menu = m_Menu.at(m_ConnectStr);
  if (lv_menu_get_cur_main_page(m_MainMenu.main) != menu.page) {
    // The page rebuilds from the persisted selection on the next entry, so
    // there is nothing stale to repair while it is not visible.
    return;
  }
  lv_obj_t *button = lv_obj_get_child(menu.page, 0);
  if ((button == nullptr) || !lv_obj_check_type(button, &lv_button_class)) {
    // The setting was enabled while a single-connect page was already visible;
    // its child 0 is a camera row, not the Connect button. Rebuild on entry.
    return;
  }
  for (size_t n = 0; n < CameraList::size(); n++) {
    lv_obj_t *item = lv_obj_get_child(menu.page, n + 1);
    if (item == nullptr) {
      break;
    }
    // The checkbox is child 0 of the row container built by addMenuItem().
    lv_obj_t *checkbox = lv_obj_get_child(item, 0);
    lv_obj_t *stateObject = (checkbox != nullptr) ? checkbox : item;
    if (CameraList::get(n)->isActive()) {
      lv_obj_add_state(stateObject, LV_STATE_CHECKED);
    } else {
      lv_obj_remove_state(stateObject, LV_STATE_CHECKED);
    }
  }
  updateMultiConnectButton(button);
}

void UI::seedMultiConnectSelection(void) {
  // One NVS read for the whole list. The per-camera load this replaced cost a
  // store round trip per row of the Connect page.
  const Settings::multiselect_t selection = Settings::load<Settings::MULTISELECT>();

  for (size_t n = 0; n < CameraList::size(); n++) {
    CameraList::get(n)->setActive(multiConnectSelectionHas(selection, n));
  }
}

bool UI::saveMultiConnectSelection(void) {
  Settings::multiselect_t selection = {};

  for (size_t n = 0; n < CameraList::size(); n++) {
    auto camera = CameraList::get(n);
    if (!camera->isActive()) {
      continue;
    }

    if (!Settings::multiselectAdd(selection, camera->getName().c_str())) {
      return false;
    }
  }

  // skip the NVS write when the remembered set is unchanged
  const Settings::multiselect_t stored = Settings::load<Settings::MULTISELECT>();
  if (memcmp(&stored, &selection, sizeof(selection)) != 0) {
    const auto &setting = Settings::get(Settings::MULTISELECT);
    Preferences prefs;
    if (!prefs.begin(setting.nvs_namespace, false)
        || prefs.put(setting.key, &selection, sizeof(selection)) != sizeof(selection)) {
      prefs.end();
      return false;
    }
    prefs.end();
  }
  return true;
}

lv_obj_t *UI::addCameraItem(size_t index, const menu_t &menu, const CameraListMode_t mode) {
  bool checkbox = (mode == MODE_MULTICONNECT);

  if (index >= CameraList::size()) {
    return nullptr;
  }

  auto camera = CameraList::get(index);
  lv_obj_t *item = addMenuItem(menu, NULL, camera->getName().c_str(), checkbox, 0, 0, true);

  // Stash the CameraList index, not a raw Camera pointer. A raw pointer would
  // dangle once CameraList::load() frees and rebuilds the list, so a stale menu
  // item click would be a use-after-free. The event callbacks resolve the index
  // back to a Camera fresh from CameraList, so a stale entry resolves to nothing
  // (out of range) instead of a freed pointer.
  void *ctx = reinterpret_cast<void *>(static_cast<uintptr_t>(index));

  switch (mode) {
    case MODE_DELETE:
      lv_obj_add_event_cb(
          item,
          [](lv_event_t *e) {
            size_t index =
                static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            if (index >= CameraList::size()) {
              return;
            }
            CameraList::remove(CameraList::get(index).get());
            refreshDelete();
          },
          LV_EVENT_CLICKED, ctx);
      break;
    case MODE_SCAN:
      // A scan row is a pairing request, so it goes through beginPairing(),
      // which refuses a camera that is already saved. The Connect page below
      // shares the row builder but not this check: everything on that page is
      // saved by definition.
      lv_obj_add_event_cb(
          item,
          [](lv_event_t *e) {
            size_t index =
                static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            beginPairing(index, e);
          },
          LV_EVENT_CLICKED, ctx);
      break;
    case MODE_CONNECT:
      lv_obj_add_event_cb(
          item,
          [](lv_event_t *e) {
            size_t index =
                static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            if (index >= CameraList::size()) {
              return;
            }
            CameraList::get(index)->setActive(true);

            doConnect(e);
          },
          LV_EVENT_CLICKED, ctx);
      break;
    case MODE_MULTICONNECT:
      lv_obj_add_event_cb(
          item,
          [](lv_event_t *e) {
            size_t index =
                static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            if (index >= CameraList::size()) {
              return;
            }
            auto *check = static_cast<lv_obj_t *>(lv_event_get_target(e));

            CameraList::get(index)->setActive(lv_obj_has_state(check, LV_STATE_CHECKED));

            lv_obj_t *container = lv_obj_get_parent(check);
            lv_obj_t *page = container == nullptr ? nullptr : lv_obj_get_parent(container);
            lv_obj_t *button = page == nullptr ? nullptr : lv_obj_get_child(page, 0);
            updateMultiConnectButton(button);
          },
          LV_EVENT_VALUE_CHANGED, ctx);
      break;
  }

  // Saved, delete and scan rows are rebuilt after their page-load layout pass.
  // Apply the same whole-row legend reservation as static menu rows, including
  // results appended asynchronously while a scan page is already visible.
  reserveLegendColumns(menu.page);

  return item;
}

UI::menu_t &UI::addMenu(const char *name,
                        const lv_image_dsc_t *icon,
                        bool button,
                        const menu_t &parent) {
  menu_t &menu = m_Menu.at(name);
  menu.main = m_MainMenu.main;
  menu.group = m_Group;
  menu.page = lv_menu_page_create(m_MainMenu.main, name);

  if (button) {
    menu.button = addMenuItem(parent, icon, name, false, menu.grid.column, menu.grid.row);
  }

  // Every menu and sub page is built here during startup, all on the main task
  // before the UI loop begins. Yield once per page so the synchronous build
  // never holds CPU0 long enough to starve IDLE0 and trip the task watchdog.
  bootYield();

  return menu;
}

void UI::addMainMenu(void) {
  lv_obj_update_layout(m_Content);
  lv_obj_set_scrollbar_mode(m_Content, LV_SCROLLBAR_MODE_OFF);

  m_MainMenu.main = lv_menu_create(m_Content);
  if (M5.Touch.isEnabled()) {
    lv_menu_set_mode_header(m_MainMenu.main, LV_MENU_HEADER_BOTTOM_FIXED);
  } else {
    lv_menu_set_mode_header(m_MainMenu.main, LV_MENU_HEADER_TOP_FIXED);
  }

  lv_menu_set_mode_root_back_button(m_MainMenu.main, LV_MENU_ROOT_BACK_BUTTON_DISABLED);
  lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
  addToInputGroup(m_Group, back);

  // Cache the menu header title label so a mid-session reconnect can rewrite the
  // connected page title in place (Connected -> Reconnecting). lv_menu keeps a
  // single header title label, populated from the current page on load, so we
  // find it once here by its type rather than a brittle child index.
  lv_obj_t *header = lv_menu_get_main_header(m_MainMenu.main);
  if (header != nullptr) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(header); i++) {
      lv_obj_t *child = lv_obj_get_child(header, i);
      if (lv_obj_check_type(child, &lv_label_class)) {
        m_Status.menuTitle = child;
        break;
      }
    }
  }
#if FURBLE_PANEL_320X240 || FURBLE_PANEL_135X240
  // StickC display too narrow for icons
  lv_obj_t *back_img = lv_obj_get_child(back, 0);
  lv_image_set_src(back_img, &icon_undo);
#if FURBLE_PANEL_320X240
  lv_obj_set_width(back_img, 48);
#else
  lv_obj_set_width(back_img, 24);
#endif
#endif

  lv_obj_set_size(m_MainMenu.main, LV_PCT(100), LV_PCT(100));
  lv_obj_center(m_MainMenu.main);

  m_MainMenu.page = lv_menu_page_create(m_MainMenu.main, NULL);
  m_MainMenu.group = m_Group;

#if FURBLE_PANEL_320X240
  lv_obj_set_grid_dsc_array(m_MainMenu.page, m_GridLayoutColDsc.data(), m_GridLayoutRowDsc.data());
  lv_obj_set_layout(m_MainMenu.page, LV_LAYOUT_GRID);
#else
#endif
  lv_obj_set_size(m_MainMenu.page, LV_PCT(100), LV_PCT(100));
  lv_obj_center(m_MainMenu.page);

  addConnectMenu();
  addScanMenu();
  addDeleteMenu();
  addIRMenu();
  addSettingsMenu();
  addConnectedMenu();

  // The spirit level is a standalone tool, so it also gets a home menu entry
  // and stays usable with no camera connected. The button loads the same Level
  // page the Connected entry uses, so this must run after addConnectedMenu()
  // has built that page. Boards without a usable IMU hide the entry through
  // the shared showIMUWidgets() gate below.
  menu_t &menuLevel = m_Menu.at(m_LevelStr);
  m_LevelMainButton = addMenuItem(m_MainMenu, &icon_adjust, m_LevelStr, false, 1, 1);
  lv_menu_set_load_page_event(menuLevel.main, m_LevelMainButton, menuLevel.page);
  if (!imuEnabledForUI()) {
    lv_obj_add_flag(m_LevelMainButton, LV_OBJ_FLAG_HIDDEN);
  }

  menu_t &off = addMenu(m_PowerOffStr, &icon_power_settings_new);

  lv_obj_add_event_cb(
      off.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->doPowerOff();
      },
      LV_EVENT_CLICKED, this);

  lv_obj_add_event_cb(
      m_MainMenu.main,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
        auto *page = lv_menu_get_cur_main_page(target);
        auto *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
        auto &scan = Scan::getInstance();

        // The Remote page owns the shutter legends. Any other page gets the menu
        // ones back: entering the page set them, and before this nothing put
        // them back when the page was left by a route other than its own
        // button, so the home menu could be left showing a camera legend.
        if ((page != m_Menu.at(m_RemoteShutter).page)
            && (ui->m_ControlMode == ControlMode::SHUTTER)) {
          ui->configureControl(ControlMode::MENU);
        }

        // A roller or slider can leave the shared encoder group in edit mode.
        // Menu pages always start in navigation mode so left/right can reach
        // the shared header back button.
        lv_group_set_editing(ui->m_Group, false);

        // LVGL hides the header back button on the root page. Only re-enable and
        // un-hide it on sub-pages so the encoder can reach it. On the root page
        // keep it hidden so no stray back arrow appears on the home screen.
        if (page != m_MainMenu.page) {
          lv_obj_remove_state(back, LV_STATE_DISABLED);
          lv_obj_clear_flag(back, LV_OBJ_FLAG_HIDDEN);
        } else {
          lv_obj_add_flag(back, LV_OBJ_FLAG_HIDDEN);
        }

        // The diagnostics pages hold only read-only info rows. Each row is a
        // clickable label so button boards can scroll, but a click does nothing,
        // and lv_menu lands the focus on the first row when the page opens. A
        // short-press select then hits a dead label and only the universal
        // long-press escape leaves the page. Move the focus onto the header back
        // button so a normal select returns to the parent, the same as any other
        // sub-page. This reuses the existing header arrow, it adds no new widget.
        // The focus is queued so it runs after lv_menu's own page-load focus,
        // which would otherwise put it straight back on the first row.
        if ((page == m_Menu.at(m_IMUDataStr).page) || (page == m_Menu.at(m_BLEStr).page)
            || (page == m_Menu.at(m_AboutStr).page) || (page == m_Menu.at(m_DeviceInfoStr).page)
            || (page == m_Menu.at(m_TimeStr).page)) {
          lv_async_call(
              [](void *arg) {
                auto *button = static_cast<lv_obj_t *>(arg);
                if (button != nullptr && lv_obj_is_valid(button)) {
                  lv_group_focus_obj(button);
                }
              },
              back);
        }

        // the diagnostics values only refresh while one of their pages is open
        if ((page == m_Menu.at(m_AboutStr).page) || (page == m_Menu.at(m_DeviceInfoStr).page)
            || (page == m_Menu.at(m_PowerStateStr).page) || (page == m_Menu.at(m_BLEStr).page)
            || (page == m_Menu.at(m_IMUDataStr).page) || (page == m_Menu.at(m_TimeStr).page)) {
          lv_timer_resume(ui->m_DiagnosticsTimer);
          lv_timer_ready(ui->m_DiagnosticsTimer);
        } else {
          lv_timer_pause(ui->m_DiagnosticsTimer);
        }

        // the diagnostics timer polls the IMU only while its live page is open
        ui->m_Diagnostics.imuPageActive = (page == m_Menu.at(m_IMUDataStr).page);

        // the spirit level timer only runs while its page is open
        if (page == m_Menu.at(m_LevelStr).page) {
          ui->m_Level.filterReady = false;
          ui->m_Level.displayReady = false;
          // Always enter the page flat in portrait. The auto-rotate then flips
          // it to landscape from the live tilt while the page stays open.
          applyLevelRotation(&ui->m_Level, 0);
          lv_timer_resume(m_LevelTimer);
        } else {
          lv_timer_pause(m_LevelTimer);
          // Leaving the page must restore portrait so the rest of the UI is
          // upright. Only touch the display when the page actually rotated it.
          if (ui->m_Level.rotation != 0) {
            applyLevelRotation(&ui->m_Level, 0);
          }
        }

        bool presetPage =
            (page == m_Menu.at(m_BulbDurationStr).page) && ui->m_Bulb.m_Duration.usesPresetPicker();
        if (presetPage) {
          ui->configureControl(ControlMode::PRESET);
        } else if (ui->m_ControlMode == ControlMode::PRESET) {
          ui->configureControl(ControlMode::MENU);
        }

        // the Cameras rows only refresh while their page is open
        if (page == m_Menu.at(m_CamerasStr).page) {
          rebuildCamerasPage(m_Menu.at(m_CamerasStr));
          lv_timer_resume(m_CamerasTimer);
        } else {
          lv_timer_pause(m_CamerasTimer);
        }

        // a bulb exposure only runs on its own page, never strand a held shutter
        if (page != m_Menu.at(m_BulbRunStr).page) {
          ui->bulbStop();
        }

        if (page == m_MainMenu.page) {
          size_t saveCount = CameraList::getSaveCount();
          ui->m_MainCount++;

          // keep the home Level entry in step with the IMU runtime gate
          showIMUWidgets(imuEnabledForUI());

          // Hide connect & delete if there are zero saved
          if (saveCount == 0) {
            lv_obj_add_state(m_Menu.at(m_ConnectStr).button, LV_STATE_DISABLED);
            lv_obj_add_state(m_Menu.at(m_DeleteStr).button, LV_STATE_DISABLED);
            lv_group_focus_obj(m_Menu.at(m_ScanStr).button);
          } else {
            lv_obj_remove_state(m_Menu.at(m_ConnectStr).button, LV_STATE_DISABLED);
            lv_obj_remove_state(m_Menu.at(m_DeleteStr).button, LV_STATE_DISABLED);
          }

          // Ensure no active scans
          scan.stop();

          // Enable Back button
          if (lv_obj_has_state(back, LV_STATE_DISABLED)) {
            lv_obj_remove_state(back, LV_STATE_DISABLED);
          }

          const bool resume = ui->m_Intervalometer.hasResume();
          const bool autoConnect = Settings::load<Settings::AUTOCONNECT>();
          if ((saveCount > 0) && (ui->m_MainCount == 1) && (resume || autoConnect)) {
            reloadCameraList();
            const auto savedCameras = CameraList::savedSnapshot();
            std::shared_ptr<Camera> camera;

            if (resume) {
              const uint8_t cameraId = ui->m_Intervalometer.resumeCameraId();
              const auto found = std::find_if(
                  savedCameras.begin(), savedCameras.end(), [cameraId](const auto &candidate) {
                    return CameraList::getCameraId(candidate.get()) == cameraId;
                  });
              if (found != savedCameras.end()) {
                camera = *found;
              } else {
                ESP_LOGE(LOG_TAG, "Intervalometer resume camera is unavailable");
                ui->m_Intervalometer.clearResume();
              }
            }

            if ((camera == nullptr) && autoConnect && (CameraList::size() > 0)) {
              camera = CameraList::get(0);
            }

            if (camera != nullptr) {
              for (size_t n = 0; n < CameraList::size(); n++) {
                CameraList::get(n)->setActive(false);
              }
              camera->setActive(true);
              doConnect(e);
            }
          }
        } else if (page == m_Menu.at(m_DeleteStr).page) {
        } else if (page == m_Menu.at(m_ScanStr).page) {
          startScan();
        } else if (page == m_Menu.at(m_SettingsStr).page) {
        } else if (page == m_Menu.at(m_BatteryStr).page) {
          // refresh the battery page on entry rather than waiting for the timer
          lv_timer_ready(ui->m_BatteryTimer);
        } else if (page == m_Menu.at(m_ConnectStr).page) {
          // ensure menu control
          // especially if arrived here from a disconnect/cancel
          ui->configureControl(ControlMode::MENU);
        } else if (page == m_Menu.at(m_ConnectedStr).page) {
          // Ensure no active scans
          scan.stop();

          // Disable any control the connected session cannot honour before the
          // user can reach it.
          ui->updateCapabilityGating();

          // only offer GPS data when the user has GPS switched on. The
          // receiver's own state is not the gate: a board with no GPS UART
          // reports the receiver absent on the page the entry opens.
          if (gpsEnabledForUI()) {
            lv_obj_clear_flag(m_Menu.at(m_RemoteGPSData).button, LV_OBJ_FLAG_HIDDEN);
          } else {
            lv_obj_add_flag(m_Menu.at(m_RemoteGPSData).button, LV_OBJ_FLAG_HIDDEN);
          }
          showIMUWidgets(imuEnabledForUI());

          // hide and disable back button
          lv_obj_add_state(back, LV_STATE_DISABLED);
          lv_obj_add_flag(back, LV_OBJ_FLAG_HIDDEN);
        } else if (page == m_Menu.at(m_DiagnosticsStr).page) {
          showIMUWidgets(imuEnabledForUI());
        } else if (page == m_Menu.at(m_RemoteShutter).page) {
          // The Remote page has its own control mode: the legends read back,
          // camera and centre focus, not the menu's previous, select and next.
          // Setting it here, where every route into the page passes, is what
          // makes the page look the same however it was reached. It used to be
          // set only by the button handler and by the simulator's "blind"
          // action, so "page shutter" rendered the page in menu mode and every
          // measurement taken that way was of a state the device never shows.
          ui->configureControl(ControlMode::SHUTTER);
          if (M5.Touch.isEnabled()) {
            // if touch screen, enable back
            lv_obj_remove_state(back, LV_STATE_DISABLED);
            // The physical buttons remain encoder inputs on touch boards. Keep
            // their focus on the visible Remote control instead of the menu
            // row from the previous page. Queue this after lv_menu applies its
            // own page-load focus, as for the read-only pages below.
            lv_async_call(
                [](void *arg) {
                  auto *ui = static_cast<UI *>(arg);
                  if (ui->m_OK != nullptr && lv_obj_is_valid(ui->m_OK)
                      && lv_menu_get_cur_main_page(ui->m_MainMenu.main)
                             == ui->m_Menu.at(m_RemoteShutter).page) {
                    lv_group_focus_obj(ui->m_OK);
                  }
                },
                ui);
          } else {
            // hide the back button
            lv_obj_add_flag(back, LV_OBJ_FLAG_HIDDEN);
          }
        } else if ((page == m_Menu.at(m_RemoteBulb).page)
                   || (page == m_Menu.at(m_BulbRunStr).page)) {
          // bulb is reachable from the connected page, always display 'Back'
          lv_obj_remove_state(back, LV_STATE_DISABLED);
          lv_obj_clear_flag(back, LV_OBJ_FLAG_HIDDEN);
        } else if (page == m_Menu.at(m_IntervalometerStr).page) {
          // always display 'Back' in intervalometer
          lv_obj_remove_state(back, LV_STATE_DISABLED);
        } else if (page == m_Menu.at(m_IntervalometerRunStr).page) {
          // disable 'Back' while the intervalometer is running so the run cannot
          // be orphaned by navigating away; 'Stop' is the only way out
          lv_obj_add_state(back, LV_STATE_DISABLED);
        } else if ((page == m_Menu.at(m_GPSDataStr).page)
                   || (page == m_Menu.at(m_CamerasStr).page)) {
          // These pages are reachable from the connected page, always display 'Back'
          lv_obj_remove_state(back, LV_STATE_DISABLED);
          lv_obj_clear_flag(back, LV_OBJ_FLAG_HIDDEN);
        } else if (page == m_Menu.at(m_LevelStr).page) {
          // 'Level' is reachable from the connected page, always display 'Back'
          lv_obj_remove_state(back, LV_STATE_DISABLED);
          lv_obj_clear_flag(back, LV_OBJ_FLAG_HIDDEN);
        }

        // Rows level with the floating right legend keep its column clear; the
        // rest of the page keeps its full width. Apply this after the
        // page-specific visibility changes above: showing or hiding a row moves
        // every row below it, so reserving earlier would measure stale
        // positions. Page load is where the final row geometry is known.
        ui->reserveLegendColumns(page);
      },
      LV_EVENT_VALUE_CHANGED, this);

  lv_obj_add_event_cb(
      m_MainMenu.main,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        auto *page = lv_menu_get_cur_main_page(target);

        if (page == m_MainMenu.page) {
        } else if (page == m_Menu.at(m_DeleteStr).page) {
        } else if (page == m_Menu.at(m_SettingsStr).page) {
        } else if (page == m_Menu.at(m_ConnectedStr).page) {
          lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
          if (lv_obj_has_state(back, LV_STATE_FOCUS_KEY)) {
            lv_group_focus_next(lv_group_get_default());
          }
          ui->shutterUnlock(Control::getInstance());
        }
      },
      LV_EVENT_CLICKED, this);

  lv_menu_set_page(m_MainMenu.main, m_MainMenu.page);
}

void UI::bootYield(void) {
#if !defined(FURBLE_SIM)
  // The task loop has not started yet, so nothing else touches LVGL here and a
  // one tick sleep is safe. It hands CPU0 to IDLE0 long enough to reset the
  // ESP-IDF task watchdog while the menu tree is built.
  vTaskDelay(1);
#endif
}

void UI::displayNavigationBar(bool show) {
  if (!M5.Touch.isEnabled()) {
    if (show) {
      lv_obj_clear_flag(m_NavBar, LV_OBJ_FLAG_HIDDEN);
      lv_obj_clear_flag(m_Left, LV_OBJ_FLAG_HIDDEN);
      lv_obj_clear_flag(m_OK, LV_OBJ_FLAG_HIDDEN);
      lv_obj_clear_flag(m_Right, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(m_NavBar, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(m_Left, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(m_OK, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(m_Right, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void UI::configureControl(ControlMode mode, bool set) {
  if (set && mode != ControlMode::REVERT) {
    m_ControlMode = mode;
  }

  ControlMode applied = mode == ControlMode::REVERT ? m_ControlMode : mode;
  if (!m_ModalInputs.empty()) {
    applied = ControlMode::MENU;
  }

  switch (applied) {
    case ControlMode::MENU:
      configMenuControl();
      break;
    case ControlMode::SHUTTER:
      configShutterControl();
      break;
    case ControlMode::SLIDER:
      configSliderControl();
      break;
    case ControlMode::PRESET:
      configPresetControl();
      break;
    case ControlMode::REVERT:
      break;
  }
}

#if defined(FURBLE_SIM)
namespace {

// Resolve a scenario pairing action to a camera Control owns. The shared_ptr
// keeps the target alive while the production pairing callback is exercised.
std::shared_ptr<Camera> simPairingCamera(bool pending) {
  auto &control = Control::getInstance();
  std::shared_ptr<Camera> first;
  auto consider = [&](const std::shared_ptr<Camera> &camera) {
    if (!camera) {
      return false;
    }
    if (!first) {
      first = camera;
    }
    return camera->hasPendingPairing() == pending;
  };
  const auto connecting = control.getConnectingCamera();
  if (consider(connecting)) {
    return connecting;
  }
  for (const auto &camera : control.getTargetCameras()) {
    if (consider(camera)) {
      return camera;
    }
  }
  return first;
}

}  // namespace

bool UI::simRunOnUi(std::function<void()> operation) {
  bool onUi = false;
  {
    std::lock_guard<std::mutex> lock(m_SimRequestMutex);
    onUi = std::this_thread::get_id() == m_SimUiThread;
  }
  if (onUi) {
    operation();
    return true;
  }

  auto request = std::make_shared<sim_request_t>();
  request->operation = std::move(operation);
  {
    std::lock_guard<std::mutex> lock(m_SimRequestMutex);
    m_SimRequests.push_back(request);
  }
  while (true) {
    std::unique_lock<std::mutex> lock(request->mutex);
    if (request->complete.wait_for(lock, std::chrono::seconds(5),
                                   [&request]() { return request->done; })) {
      return request->result;
    }
    // The simulator must fail loudly if the UI task has stopped servicing the
    // queue; silently continuing would turn a thread-ownership regression into
    // a misleading eventual-state assertion.
    return false;
  }
}

void UI::serviceSimRequests(void) {
  // Runs every UI tick; libstdc++ allocates in the deque constructor, so an
  // idle tick returns first, as Scan::processPendingCallbacks does.
  {
    std::lock_guard<std::mutex> lock(m_SimRequestMutex);
    if (m_SimRequests.empty()) {
      return;
    }
  }
  std::deque<std::shared_ptr<sim_request_t>> requests;
  {
    std::lock_guard<std::mutex> lock(m_SimRequestMutex);
    requests.swap(m_SimRequests);
  }
  for (const auto &request : requests) {
    bool result = true;
    try {
      request->operation();
    } catch (...) {
      result = false;
    }
    {
      std::lock_guard<std::mutex> lock(request->mutex);
      request->result = result;
      request->done = true;
    }
    request->complete.notify_one();
  }
}

UI::sim_action_result_t UI::simScenarioAction(const char *action) {
  Sim::scenario_action_t parsed;
  std::string error;
  if (!Sim::parseScenarioAction(action == nullptr ? "" : action, &parsed, &error)) {
    return sim_action_result_t::INVALID;
  }
  return simScenarioAction(parsed);
}

UI::sim_action_result_t UI::simScenarioAction(const Sim::scenario_action_t &action) {
  std::string validationError;
  if (!Sim::validateScenarioAction(action, &validationError)) {
    return sim_action_result_t::INVALID;
  }
  auto actionState = std::make_shared<Sim::scenario_action_t>(action);
  auto resultState = std::make_shared<sim_action_result_t>(sim_action_result_t::INVALID);
  if (!simRunOnUi([this, actionState, resultState]() {
        simScenarioActionOnUi(*actionState);
        *resultState = m_SimActionResult;
      })) {
    return sim_action_result_t::INVALID;
  }
  return *resultState;
}

void UI::simScenarioActionOnUi(const Sim::scenario_action_t &action) {
  m_SimLastActionOnUi.store(std::this_thread::get_id() == m_SimUiThread);
  m_SimActionResult = sim_action_result_t::INVALID;
  const std::string command = action.name;
  const bool simpleAction = action.kind == Sim::scenario_action_kind_t::SIMPLE;
  if (action.kind == Sim::scenario_action_kind_t::SIMPLE) {
    if (command == "blind") {
      m_SimActionResult = sim_action_result_t::APPLIED;
      lv_menu_set_page(m_MainMenu.main, m_Menu.at(m_RemoteShutter).page);
      configureControl(ControlMode::SHUTTER);
      return;
    }
  }
  if (action.kind == Sim::scenario_action_kind_t::CONSOLE) {
    // Post the request the console posts, then let the normal UI loop drain
    // it. serviceRequests() runs after Sim::driverTick() in the same loop
    // iteration, so a scenario has to wait a tick before asserting the answer,
    // exactly as a host script waits for the next prompt.
    static const std::unordered_map<std::string, Request> requests = {
        {"cameras",        Request::CAMERAS           },
        {"connect",        Request::CONNECT           },
        {"scan",           Request::SCAN              },
        {"pair",           Request::PAIR              },
        {"delete",         Request::DELETE            },
        {"multi-select",   Request::MULTI_SELECT      },
        {"multi-deselect", Request::MULTI_DESELECT    },
        {"multi-clear",    Request::MULTI_CLEAR       },
        {"interval",       Request::INTERVAL          },
        {"bulb",           Request::BULB              },
        {"display",        Request::DISPLAY_BRIGHTNESS},
        {"page",           Request::PAGE              },
        {"back",           Request::BACK              },
    };

    const auto request = requests.find(command);
    if (request == requests.end()) {
      m_SimActionResult = sim_action_result_t::INVALID;
      return;
    }
    m_SimActionResult = sendRequest(request->second, action.integer)
                            ? sim_action_result_t::APPLIED
                            : sim_action_result_t::UNAVAILABLE;
    return;
  }

  if (simpleAction && command == "blind-shutter") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    auto &control = Control::getInstance();
    control.sendCommand(Control::CMD_SHUTTER_PRESS);
    control.sendCommand(Control::CMD_SHUTTER_RELEASE);
    return;
  }

  // Replay LVGL's click-focus decision for the shutter button indicators. On a
  // real device the physical buttons drive these indicators through a
  // LV_INDEV_TYPE_BUTTON device; on press LVGL runs indev_click_focus, which
  // sends LV_EVENT_FOCUSED only to a click focusable object and clears it only
  // on the next press of another object. Mirroring that exact flag gate here
  // lets a headless run prove the indicators no longer latch the green focus
  // outline after a release.
  if (simpleAction && command == "indicator-click-focus") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    for (lv_obj_t *indicator : {m_Left, m_OK, m_Right}) {
      if (indicator != nullptr && lv_obj_has_flag(indicator, LV_OBJ_FLAG_CLICK_FOCUSABLE)) {
        lv_obj_send_event(indicator, LV_EVENT_FOCUSED, this);
      }
    }
    return;
  }

  // Focus the Remote page shutter lock so a scenario can confirm its focus
  // outline. The sim always renders the touch remote layout, where key
  // navigation does not land on this floating button, so focus it directly.
  if (simpleAction && command == "focus-lock") {
    m_SimActionResult = m_ShutterLockIcon == nullptr ? sim_action_result_t::UNAVAILABLE
                                                     : sim_action_result_t::APPLIED;
    if (m_ShutterLockIcon != nullptr) {
      lv_obj_add_state(m_ShutterLockIcon,
                       static_cast<lv_state_t>(LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY));
    }
    return;
  }

  // Re-run the capability gate on demand. A reconnect runs it while whatever
  // page is open keeps the screen, so a scenario can prove the refresh does
  // not disable a widget that page repurposed (Preset's plus button).
  if (simpleAction && command == "capability-refresh") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    updateCapabilityGating();
    return;
  }

  // Drive the real connect flow the Scan and Connect buttons trigger. The
  // connect timer then advances the state machine and reveals the connected
  // page, exactly as it does for an on-device button press.
  if (simpleAction && command == "connect") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    if (CameraList::size() == 0) {
      // Saved cameras first: a scenario that seeded virtual BLE peers connects
      // those, exactly as the Connect page would. Only a scenario with nothing
      // saved falls back to the FauxNY test camera.
      reloadCameraList();
    }
    if (CameraList::size() == 0) {
      CameraList::addFauxNY();
    }
    auto camera = CameraList::last();
    if (camera != nullptr) {
      camera->setActive(true);
    }
    doConnect(nullptr);
    return;
  }

  // Connect two cameras so a multi-connect drop can be exercised: one camera
  // dropping must not blank the trigger for the other. Seeds a second FauxNY
  // camera, selects both, and drives the same connect flow as the on-device
  // multi-select screen.
  if (simpleAction && command == "connect-two") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    if (CameraList::size() < 2) {
      reloadCameraList();
    }
    while (CameraList::size() < 2) {
      CameraList::addFauxNY();
    }
    for (size_t n = 0; n < CameraList::size(); n++) {
      CameraList::get(n)->setActive(true);
    }
    doConnect(nullptr);
    return;
  }

  // Mirror the on-device disconnect button.
  if (simpleAction && command == "disconnect") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    doDisconnect();
    return;
  }

  if (action.kind == Sim::scenario_action_kind_t::PAIRING_REQUEST) {
    m_SimActionResult = sim_action_result_t::UNAVAILABLE;
    auto camera = simPairingCamera(false);
    if (!camera) {
      return;
    }
    const Camera::PairingType type = action.mode == "display"
                                         ? Camera::PairingType::PASSKEY_DISPLAY
                                         : Camera::PairingType::NUMERIC_COMPARISON;
    m_SimActionResult = camera->hostSetPairingRequest(type, action.index)
                            ? sim_action_result_t::APPLIED
                            : sim_action_result_t::VALID_NO_EFFECT;
    startPairingTimer();
    return;
  }

  if (simpleAction && (command == "camera-pair-accept" || command == "camera-pair-reject")) {
    m_SimActionResult = sim_action_result_t::VALID_NO_EFFECT;
    if ((m_PairingDialog == nullptr) || !lv_obj_is_valid(m_PairingDialog) || !m_PairingIsCamera) {
      return;
    }
    lv_obj_t *footer = lv_msgbox_get_footer(m_PairingDialog);
    const uint32_t buttons = footer == nullptr ? 0 : lv_obj_get_child_count(footer);
    const bool accept = command == "camera-pair-accept";
    if ((buttons == 0) || (accept && buttons < 2)) {
      return;
    }
    lv_obj_t *button = lv_obj_get_child(footer, accept ? 0 : (buttons - 1));
    if (button != nullptr) {
      lv_obj_send_event(button, LV_EVENT_CLICKED, this);
      m_SimActionResult = sim_action_result_t::APPLIED;
    }
    return;
  }

  if (simpleAction && command == "camera-pair-expire") {
    m_SimActionResult = sim_action_result_t::VALID_NO_EFFECT;
    auto camera = simPairingCamera(true);
    if (!camera) {
      return;
    }
    m_SimActionResult = camera->hostExpirePairing() ? sim_action_result_t::APPLIED
                                                    : sim_action_result_t::VALID_NO_EFFECT;
    startPairingTimer();
    return;
  }

  // Simulate a mid-session BLE link drop on an active link. Control leaves
  // STATE_ACTIVE, which the connect timer must observe so the UI reflects the
  // reconnect (task #54 / F3). "drop" drops every active link; "drop <n>" drops
  // only target n, so a multi-connect session can lose one camera and keep the
  // rest live.
  // Activate a scan result row through its production click handler, which is
  // UI::beginPairing(). Focus-driven activation of that row is not reliable:
  // the row is materialized on the UI task after the page has focused its back
  // button, and a key press lands about half the time on a page that is busy
  // draining advertisements. This is the seam that lets a scenario render the
  // already-saved refusal at all.
  if (action.kind == Sim::scenario_action_kind_t::SCAN_ROW) {
    const size_t index = static_cast<size_t>(action.index);
    if (index >= CameraList::size()) {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      return;
    }
    // Both outcomes are a real dispatch of the production handler: it either
    // starts the connect or refuses with the already-saved box.
    (void)beginPairing(index, nullptr);
    m_SimActionResult = sim_action_result_t::APPLIED;
    return;
  }

  if (action.kind == Sim::scenario_action_kind_t::DROP) {
    m_SimActionResult = sim_action_result_t::APPLIED;
    const int index =
        action.index == std::numeric_limits<uint32_t>::max() ? -1 : static_cast<int>(action.index);
    Control::getInstance().simDropActiveLink(index);
    return;
  }

  // Click the real Cancel button on the connect message box, running the same
  // handler an on-device press would. Used to prove one Cancel click fires
  // exactly one disconnect regardless of prior connect attempts (F4).
  if (simpleAction && command == "cancel") {
    m_SimActionResult = m_ConnectContext.cancel == nullptr ? sim_action_result_t::VALID_NO_EFFECT
                                                           : sim_action_result_t::APPLIED;
    if (m_ConnectContext.cancel != nullptr) {
      lv_obj_send_event(m_ConnectContext.cancel, LV_EVENT_CLICKED, this);
    }
    return;
  }

  // General IMU injection. These set the shared sim IMU state that the firmware reads through
  // the same M5.Imu surface. The level timer, the diagnostics live page and the
  // later motion features all pick it up. The level filter is reset so the next
  // timer tick settles to the exact injected orientation, which keeps the bubble
  // geometry deterministic for a scenario assert.
  auto resetLevelFilter = [this]() {
    if (m_Level.surface != nullptr) {
      lv_obj_update_layout(m_Level.surface);
    }
    if (m_Level.sideTube != nullptr) {
      lv_obj_update_layout(m_Level.sideTube);
    }
    m_Level.filterReady = false;
  };

  if (action.kind == Sim::scenario_action_kind_t::IMU_VECTOR && action.name == "imu.accel") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetAccel(action.values[0], action.values[1], action.values[2]);
    resetLevelFilter();
    return;
  }

  if (action.kind == Sim::scenario_action_kind_t::IMU_ANGLE && action.name == "imu.roll") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetOrientation(action.values[0], 0.0f);
    resetLevelFilter();
    return;
  }

  if (action.kind == Sim::scenario_action_kind_t::IMU_ANGLE && action.name == "imu.pitch") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetOrientation(0.0f, action.values[0]);
    resetLevelFilter();
    return;
  }

  if (action.kind == Sim::scenario_action_kind_t::IMU_VECTOR && action.name == "imu.gyro") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetGyro(action.values[0], action.values[1], action.values[2]);
    return;
  }

  if (simpleAction && (command == "imu.enable" || command == "imu.disable")) {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetEnabled(command == "imu.enable");
    return;
  }

  if (simpleAction && command == "motion.disarm") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    IMU::MotionSource::getInstance().disarm();
    return;
  }

  if (simpleAction && command == "motion.arm") {
    m_SimActionResult = IMU::MotionSource::getInstance().arm() ? sim_action_result_t::APPLIED
                                                               : sim_action_result_t::UNAVAILABLE;
    return;
  }

  if (simpleAction && (command == "imu.accel.fail" || command == "imu.accel.recover")) {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetAccelAvailable(command == "imu.accel.recover");
    return;
  }
  if (simpleAction && (command == "imu.gyro.fail" || command == "imu.gyro.recover")) {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::imuSetGyroAvailable(command == "imu.gyro.recover");
    return;
  }

  // Zero the redraw-storm probe. A scenario resets it, holds a page steady over
  // a wait and asserts ui.invalidate_count stays low, so an unguarded per-tick
  // setter that redraws every frame is caught headlessly.
  if (simpleAction && command == "invalidate.reset") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Furble::Sim::profilerResetInvalidationProbe();
    return;
  }

  // Fire the shutter through the real shutter button handler.
  if (simpleAction && command == "shutter") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    return;
  }

  // Select the main-button behavior mode. BUTTON_MODE is a string roller, not a
  // boolean switch, so it has no toggle entry. handleButtonMode reads the stored
  // value live on each event, so a later gesture picks up the change.
  if (action.kind == Sim::scenario_action_kind_t::BUTTON_MODE && action.mode == "one-button") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Settings::save<std::string>(Settings::BUTTON_MODE, Settings::BUTTON_MODE_ONE_BUTTON_VALUE);
    return;
  }
  if (action.kind == Sim::scenario_action_kind_t::BUTTON_MODE && action.mode == "two-button") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Settings::save<std::string>(Settings::BUTTON_MODE, Settings::BUTTON_MODE_TWO_BUTTON_VALUE);
    return;
  }

  // Single press and hold of the main button (gesture 1). The press is held
  // past the long-press threshold, so one-button mode dispatches focus, held
  // until release. A quick tap alone is a no-op by design.
  if (simpleAction && command == "main-press-hold") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_LONG_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    return;
  }

  // Double click of the main button (gesture 2). This replays the full real
  // event stream so the dispatch's focus-leak path is exercised: the first
  // click is a genuine press, release and short click (streak one), then the
  // second press and release drive the shutter tap. The fixed handler must
  // dispatch exactly one shutter press and release and leak no focus. The sim
  // cannot reproduce LVGL's real streak timing, so it injects the streak the
  // short-click classification records.
  if (simpleAction && command == "main-double-click") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    m_SimClickStreakActive = true;
    m_SimClickStreak = 1;
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    lv_obj_send_event(m_OK, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    m_SimClickStreakActive = false;
    return;
  }

  // Click then hold of the main button (gesture 3). The first click primes the
  // streak, then the second press is held past the long-press threshold. The
  // fixed handler must dispatch a single sustained shutter press and release,
  // and leak no focus.
  if (simpleAction && command == "main-click-hold") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    m_SimClickStreakActive = true;
    m_SimClickStreak = 1;
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    lv_obj_send_event(m_OK, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_send_event(m_OK, LV_EVENT_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_LONG_PRESSED, this);
    lv_obj_send_event(m_OK, LV_EVENT_RELEASED, this);
    m_SimClickStreakActive = false;
    return;
  }

  // Activate whatever the encoder group currently has focused, the same result
  // a short OK press produces on device. Menu navigation and the header back
  // button are driven by clicking the focused object, so this models the normal
  // (non long-press) back: it only returns from a page when the back arrow is
  // reachable and focused there.
  if (simpleAction && command == "select") {
    m_SimActionResult = sim_action_result_t::VALID_NO_EFFECT;
    lv_obj_t *focused = lv_group_get_focused(activeInputGroup());
    if (focused != nullptr && lv_obj_is_valid(focused)) {
      lv_obj_send_event(focused, LV_EVENT_CLICKED, this);
      m_SimActionResult = sim_action_result_t::APPLIED;
    }
    return;
  }

  // Toggle a boolean setting through its real switch widget so the switch's
  // value-changed callback persists the new value, exactly as a button press
  // on that switch would.
  if (action.kind == Sim::scenario_action_kind_t::TOGGLE) {
    const std::string name = action.name;
    static const std::unordered_map<std::string, Settings::type_t> settings = {
        {"gps",           Settings::GPS          },
        {"gps_nmea",      Settings::GPS_NMEA     },
        {"gps_motion",    Settings::GPS_MOTION   },
        {"autoconnect",   Settings::AUTOCONNECT  },
        {"reconnect",     Settings::RECONNECT    },
        {"multiconnect",  Settings::MULTICONNECT },
        {"companion",     Settings::COMPANION    },
#if defined(FURBLE_M5STICKS3)
        {"watchdog",      Settings::WATCHDOG     },
#endif
        {"ir",            Settings::IR           },
        {"show_title",    Settings::SHOW_TITLE   },
        {"tx_adaptive",   Settings::TX_ADAPTIVE  },
        {"conn_saver",    Settings::CONN_SAVER   },
        {"preset_picker", Settings::PRESET_PICKER},
        {"recon_backoff", Settings::RECON_BACKOFF},
    };
    const auto found = settings.find(name);
    if (found == settings.end()) {
      m_SimActionResult =
          name == "watchdog" ? sim_action_result_t::UNAVAILABLE : sim_action_result_t::INVALID;
      return;
    }
    const auto entry = g_simSettingSwitches.find(static_cast<int>(found->second));
    if (entry == g_simSettingSwitches.end() || entry->second == nullptr) {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      return;
    }
    m_SimActionResult = sim_action_result_t::APPLIED;
    lv_obj_t *widget = entry->second;
    if (lv_obj_has_state(widget, LV_STATE_CHECKED)) {
      lv_obj_remove_state(widget, LV_STATE_CHECKED);
    } else {
      lv_obj_add_state(widget, LV_STATE_CHECKED);
    }
    lv_obj_send_event(widget, LV_EVENT_VALUE_CHANGED, nullptr);
    return;
  }

  // Drive the real Start button so the run page loads and the interval timer
  // starts exactly as an on-device press does, including the run page Back
  // handling.
  if (simpleAction && command == "intervalometer") {
    m_SimActionResult = m_IntervalStart == nullptr ? sim_action_result_t::UNAVAILABLE
                                                   : sim_action_result_t::APPLIED;
    if (m_IntervalStart != nullptr) {
      lv_obj_send_event(m_IntervalStart, LV_EVENT_CLICKED, nullptr);
    }
    return;
  }

  // Drive the Bulb page's real Start handler so the run page is reachable in
  // host coverage without relying on a board-specific focus count. The paired
  // stop action releases the simulated shutter and returns through the real
  // menu back path, leaving subsequent page checks deterministic.
  if (simpleAction && command == "bulb-start") {
    m_SimActionResult =
        m_BulbStart == nullptr ? sim_action_result_t::UNAVAILABLE : sim_action_result_t::APPLIED;
    if (m_BulbStart != nullptr) {
      lv_obj_send_event(m_BulbStart, LV_EVENT_CLICKED, nullptr);
    }
    return;
  }
  if (simpleAction && command == "bulb-stop") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    bulbStop();
    simulatorBack();
    return;
  }

  // Drive the real Stop button so the run state reset and back navigation run
  // exactly as an on-device press does.
  if (simpleAction && command == "stop") {
    m_SimActionResult =
        m_IntervalStop == nullptr ? sim_action_result_t::UNAVAILABLE : sim_action_result_t::APPLIED;
    if (m_IntervalStop != nullptr) {
      lv_obj_send_event(m_IntervalStop, LV_EVENT_CLICKED, nullptr);
    }
    return;
  }

  // Open the Bulb Duration page and step the exposure preset picker one 1/3-stop
  // entry, running the same handler the physical plus and minus keys drive. The
  // step snaps the stored bulb duration onto the series and persists it, so a
  // scenario can assert the picked preset survived through Settings::BULB.
  if (simpleAction && (command == "preset-step-up" || command == "preset-step-down")) {
    m_SimActionResult = sim_action_result_t::APPLIED;
    lv_menu_set_page(m_MainMenu.main, m_Menu.at(m_BulbDurationStr).page);
    presetStep(command == "preset-step-up" ? 1 : -1);
    return;
  }

  // Inject a pending companion pairing without a rig TCP peer, then make sure
  // the pairing timer is running so it raises the real modal. This lets the
  // input-after-approve regression (task #32) be reproduced headlessly. The pin
  // is fixed so captures stay deterministic.
  if (simpleAction && command == "companion-pair-request") {
    m_SimActionResult = sim_action_result_t::APPLIED;
    Sim::rigInjectPendingPairing(123456);
    startCompanionPairingTimer();
    return;
  }

  // Click a real companion pairing modal footer button, running the same
  // handler an on-device button press would. Footer child 0 is Accept, 1 is
  // Reject. Used to reproduce the input-after-approve regression (task #32).
  if (simpleAction && (command == "companion-accept" || command == "companion-reject")) {
    m_SimActionResult = sim_action_result_t::VALID_NO_EFFECT;
    if (m_CompanionPairingDialog == nullptr || !lv_obj_is_valid(m_CompanionPairingDialog)) {
      return;
    }
    lv_obj_t *footer = lv_msgbox_get_footer(m_CompanionPairingDialog);
    if (footer == nullptr) {
      return;
    }
    const uint32_t index = command == "companion-accept" ? 0 : 1;
    lv_obj_t *button = lv_obj_get_child(footer, index);
    if (button != nullptr) {
      lv_obj_send_event(button, LV_EVENT_CLICKED, this);
      m_SimActionResult = sim_action_result_t::APPLIED;
    }
    return;
  }

  // Navigate to a page by clicking its real menu button, so LVGL records the
  // menu history and the header back button pops correctly. This reaches the
  // deep diagnostics pages (BLE, Power state, Device info) the position-based
  // key walks cannot easily target.
  if (action.kind == Sim::scenario_action_kind_t::NAV) {
    const std::string name = action.name;
    // The main menu Level entry is a second button onto the shared Level page,
    // so it has no menu_t of its own. Click it directly, honouring the same
    // hidden gate the generic path applies.
    if (name == "level_main") {
      if (m_LevelMainButton != nullptr && !lv_obj_has_flag(m_LevelMainButton, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_send_event(m_LevelMainButton, LV_EVENT_CLICKED, this);
        m_SimActionResult = sim_action_result_t::APPLIED;
      } else {
        m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      }
      return;
    }
    static const std::unordered_map<std::string, const char *> buttons = {
        {"connect",           m_ConnectStr         },
        {"scan",              m_ScanStr            },
        {"delete",            m_DeleteStr          },
        {"power_off",         m_PowerOffStr        },
        {"bulb_duration",     m_BulbDurationStr    },
        {"bulb",              m_RemoteBulb         },
        {"settings",          m_SettingsStr        },
        {"display",           m_DisplayStr         },
        {"features",          m_FeaturesStr        },
        {"sensors",           m_SensorsStr         },
        {"infrared",          m_IRSettingsStr      },
        {"gps_rate",          m_GPSRateStr         },
        {"gps_sentences",     m_GPSSentencesStr    },
        {"gps_constellation", m_GPSConstellationStr},
        {"gps_power",         m_GPSPowerStr        },
        {"gps_assist",        m_GPSAssistStr       },
        {"gps_hold",          m_GPSHoldStr         },
        {"gps_baud",          m_GPSBaudStr         },
        {"gps_platform",      m_GPSPlatformStr     },
        {"gps",               m_GPSStr             },
        {"gps_data",          m_GPSDataStr         },
        {"time",              m_TimeStr            },
        {"nmea",              m_GPSNMEAStr         },
        {"gps_sats",          m_GPSSatStr          },
        {"timer",             m_IntervalometerStr  },
        {"theme",             m_ThemeStr           },
        {"text_size",         m_TextSizeStr        },
        {"legend",            m_LegendStr          },
        {"bluetooth",         m_BluetoothStr       },
        {"tx_power",          m_TransmitPowerStr   },
        {"about",             m_AboutStr           },
        {"power",             m_PowerStr           },
        {"feedback",          m_FeedbackStr        },
        {"feedback_events",   m_FeedbackEventsStr  },
        {"feedback_volume",   m_FeedbackVolumeStr  },
        {"diagnostics",       m_DiagnosticsStr     },
        {"device_info",       m_DeviceInfoStr      },
        {"power_state",       m_PowerStateStr      },
        {"ble",               m_BLEStr             },
        {"interval_count",    m_IntervalCountStr   },
        {"interval_delay",    m_IntervalDelayStr   },
        {"interval_shutter",  m_IntervalShutterStr },
        {"interval_wait",     m_IntervalWaitStr    },
        {"battery",           m_BatteryStr         },
        {"storage",           m_StorageStr         },
        {"imu",               m_IMUDataStr         },
        {"gestures",          m_GesturesStr        },
        {"level",             m_LevelStr           },
    };
    const auto found = buttons.find(name);
    if (found == buttons.end()) {
      m_SimActionResult = sim_action_result_t::INVALID;
      return;
    }
    // Some pages are not registered on every board panel (for example the
    // StickC 80x160 build omits several diagnostics pages). Look the entry up
    // rather than indexing, so a nav to an absent page is a graceful no-op
    // instead of aborting the sim.
    const auto entry = m_Menu.find(found->second);
    if (entry == m_Menu.end()) {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      return;
    }
    lv_obj_t *button = entry->second.button;
    if (button != nullptr && !lv_obj_has_flag(button, LV_OBJ_FLAG_HIDDEN)) {
      lv_obj_send_event(button, LV_EVENT_CLICKED, this);
      m_SimActionResult = sim_action_result_t::APPLIED;
    } else {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
    }
    return;
  }

  // Scroll the current menu page so off-screen rows come into view. A settings
  // page taller than the panel only shows its top rows in one screenshot, so the
  // docs capture drives this between frames to picture every option. The scroll
  // runs on the live LVGL page the same way a touch drag or an encoder walk past
  // the last visible row does, so no shipping layout changes.
  //   scroll next    one viewport down, minus a small overlap so no row is skipped
  //   scroll top     back to the first row
  //   scroll bottom  all the way to the last row
  //   scroll <n>     n pixels down (negative scrolls up)
  if (action.kind == Sim::scenario_action_kind_t::SCROLL) {
    const std::string arg = action.name;
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      return;
    }
    lv_obj_update_layout(page);
    if (arg == "top") {
      lv_obj_scroll_to_y(page, 0, LV_ANIM_OFF);
    } else if (arg == "bottom") {
      const int32_t below = lv_obj_get_scroll_bottom(page);
      if (below > 0) {
        lv_obj_scroll_by(page, 0, -below, LV_ANIM_OFF);
      }
    } else if (arg == "next") {
      // One viewport minus an overlap band keeps a couple of rows shared between
      // consecutive frames, so a row straddling the fold is never lost.
      const int32_t viewport = lv_obj_get_height(page);
      const int32_t overlap = viewport / 6;
      int32_t delta = viewport - overlap;
      if (delta < 1) {
        delta = viewport;
      }
      const int32_t below = lv_obj_get_scroll_bottom(page);
      if (delta > below) {
        delta = below;
      }
      if (delta > 0) {
        lv_obj_scroll_by(page, 0, -delta, LV_ANIM_OFF);
      }
    } else {
      // Clamp explicit pixel steps to the live scroll range before handing the
      // delta to LVGL. Passing an otherwise valid int32-sized scenario value
      // straight through can overflow LVGL's internal coordinate addition and
      // wrap a bottom scroll back near INT32_MAX.
      if (action.integer > 0) {
        const int32_t below = lv_obj_get_scroll_bottom(page);
        const int32_t amount = std::min(action.integer, std::max(below, 0));
        if (amount > 0) {
          lv_obj_scroll_by(page, 0, -amount, LV_ANIM_OFF);
        }
      } else if (action.integer < 0) {
        const int32_t above = lv_obj_get_scroll_top(page);
        const int32_t amount = std::min(-action.integer, std::max(above, 0));
        if (amount > 0) {
          lv_obj_scroll_by(page, 0, amount, LV_ANIM_OFF);
        }
      }
    }
    m_SimActionResult = sim_action_result_t::APPLIED;
    return;
  }

  if (action.kind != Sim::scenario_action_kind_t::PAGE) {
    return;
  }

  const std::string page_name = action.name;
  lv_obj_t *page = m_MainMenu.page;
  // Connected-session sub-pages, so the per-page connection-state sweep can land
  // on each place a user sits during a live session and confirm a drop is
  // surfaced there. Set through the real lv_menu page load so its per-page
  // handler runs, exactly as clicking the connected-page tile does.
  static const std::unordered_map<std::string, const char *> pages = {
      {"connect",           m_ConnectStr          },
      {"scan",              m_ScanStr             },
      {"delete",            m_DeleteStr           },
      {"power_off",         m_PowerOffStr         },
      {"connected",         m_ConnectedStr        },
      {"ir",                m_IRStr               },
      {"shutter",           m_RemoteShutter       },
      {"bulb",              m_RemoteBulb          },
      {"bulb_duration",     m_BulbDurationStr     },
      {"bulb_run",          m_BulbRunStr          },
      {"cameras",           m_CamerasStr          },
      {"remote_timer",      m_RemoteInterval      },
      {"remote_gps",        m_RemoteGPSData       },
      {"remote_disconnect", m_RemoteDisconnect    },
      {"timer",             m_IntervalometerStr   },
      {"timer_run",         m_IntervalometerRunStr},
      {"settings",          m_SettingsStr         },
      {"display",           m_DisplayStr          },
      {"features",          m_FeaturesStr         },
      {"sensors",           m_SensorsStr          },
      {"infrared",          m_IRSettingsStr       },
      {"gps_rate",          m_GPSRateStr          },
      {"gps_sentences",     m_GPSSentencesStr     },
      {"gps_constellation", m_GPSConstellationStr },
      {"gps_power",         m_GPSPowerStr         },
      {"gps_assist",        m_GPSAssistStr        },
      {"gps_hold",          m_GPSHoldStr          },
      {"gps_baud",          m_GPSBaudStr          },
      {"gps_platform",      m_GPSPlatformStr      },
      {"gps",               m_GPSStr              },
      {"gps_data",          m_GPSDataStr          },
      {"time",              m_TimeStr             },
      {"nmea",              m_GPSNMEAStr          },
      {"gps_sats",          m_GPSSatStr           },
      {"theme",             m_ThemeStr            },
      {"text_size",         m_TextSizeStr         },
      {"legend",            m_LegendStr           },
      {"bluetooth",         m_BluetoothStr        },
      {"tx_power",          m_TransmitPowerStr    },
      {"about",             m_AboutStr            },
      {"power",             m_PowerStr            },
      {"feedback",          m_FeedbackStr         },
      {"feedback_events",   m_FeedbackEventsStr   },
      {"feedback_volume",   m_FeedbackVolumeStr   },
      {"storage",           m_StorageStr          },
      {"diagnostics",       m_DiagnosticsStr      },
      {"device_info",       m_DeviceInfoStr       },
      {"battery",           m_BatteryStr          },
      {"power_state",       m_PowerStateStr       },
      {"ble",               m_BLEStr              },
      {"interval_count",    m_IntervalCountStr    },
      {"interval_delay",    m_IntervalDelayStr    },
      {"interval_shutter",  m_IntervalShutterStr  },
      {"interval_wait",     m_IntervalWaitStr     },
  };
  const auto found = pages.find(page_name);
  if (page_name == "main" || page_name == "menu") {
    lv_menu_set_page(m_MainMenu.main, m_MainMenu.page);
    m_SimActionResult = sim_action_result_t::APPLIED;
    return;
  }
  if (found == pages.end()) {
    m_SimActionResult = sim_action_result_t::INVALID;
    return;
  }
  m_SimActionResult = sim_action_result_t::APPLIED;
  if (found != pages.end()) {
    const auto entry = m_Menu.find(found->second);
    if (entry != m_Menu.end() && entry->second.page != nullptr
        && !lv_obj_has_flag(entry->second.page, LV_OBJ_FLAG_HIDDEN)) {
      page = entry->second.page;
    } else {
      m_SimActionResult = sim_action_result_t::UNAVAILABLE;
      return;
    }
  }
  lv_menu_set_page(m_MainMenu.main, page);
}

namespace {
// The three measurement rules the simulator layout queries share. They live
// here rather than inside one query so every query measures the same thing.
//
// LVGL areas are inclusive pixel bounds, so two areas that share an edge pixel
// do overlap; only adjacent areas one pixel apart do not.
bool simAreasIntersect(const lv_area_t &a, const lv_area_t &b) {
  return (a.x1 <= b.x2) && (a.x2 >= b.x1) && (a.y1 <= b.y2) && (a.y2 >= b.y1);
}

// A label object is often stretched by its flex row while the glyphs occupy
// only part of it. Only the drawn text can visually collide with anything, so
// shrink the box to the text extent and honour the text alignment. Every other
// measured widget draws across its whole box, so it is measured as it is.
lv_area_t simDrawnArea(lv_obj_t *obj, const lv_area_t &coords) {
  if (!lv_obj_check_type(obj, &lv_label_class)) {
    return coords;
  }
  lv_area_t box = coords;
  box.x1 += lv_obj_get_style_pad_left(obj, LV_PART_MAIN);
  box.y1 += lv_obj_get_style_pad_top(obj, LV_PART_MAIN);
  box.x2 -= lv_obj_get_style_pad_right(obj, LV_PART_MAIN);
  box.y2 -= lv_obj_get_style_pad_bottom(obj, LV_PART_MAIN);
  const int32_t boxWidth = box.x2 - box.x1 + 1;
  const int32_t boxHeight = box.y2 - box.y1 + 1;
  const int32_t textWidth = lv_obj_get_self_width(obj);
  const int32_t textHeight = lv_obj_get_self_height(obj);
  if ((textWidth > 0) && (textWidth < boxWidth)) {
    switch (lv_obj_get_style_text_align(obj, LV_PART_MAIN)) {
      case LV_TEXT_ALIGN_CENTER:
        box.x1 += (boxWidth - textWidth) / 2;
        box.x2 = box.x1 + textWidth - 1;
        break;
      case LV_TEXT_ALIGN_RIGHT:
        box.x1 = box.x2 - textWidth + 1;
        break;
      default:
        box.x2 = box.x1 + textWidth - 1;
        break;
    }
  }
  if ((textHeight > 0) && (textHeight < boxHeight)) {
    box.y2 = box.y1 + textHeight - 1;
  }
  return box;
}

// Only leaf content counts. A row container spans the full page width by
// construction, so counting it would report an overlap on every page. The
// value-bearing widgets matter as much as the labels: the timer rows are
// rollers, so a query that saw only labels missed the seconds values.
bool simIsMeasuredLeaf(lv_obj_t *obj) {
  for (const lv_obj_class_t *type :
       {&lv_label_class, &lv_image_class, &lv_roller_class, &lv_switch_class, &lv_slider_class,
        &lv_checkbox_class, &lv_bar_class}) {
    if (lv_obj_check_type(obj, type)) {
      return true;
    }
  }
  return false;
}
}  // namespace

uint32_t UI::countIndicatorOverlaps(void) {
  if (M5.Touch.isEnabled()) {
    return 0;
  }
  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == nullptr) {
    return 0;
  }
  lv_obj_update_layout(page);

  std::vector<lv_area_t> indicators;
  for (lv_obj_t *indicator : {m_Left, m_OK, m_Right}) {
    if (indicator == nullptr || !lv_obj_is_valid(indicator) || !lv_obj_is_visible(indicator)) {
      continue;
    }
    lv_area_t area;
    lv_obj_get_coords(indicator, &area);
    indicators.push_back(area);
  }
  if (indicators.empty()) {
    return 0;
  }

  // A scrolled page keeps coordinates for rows that are clipped away, so every
  // area is clamped to the page viewport before it is tested. The viewport ends
  // above the reserved navbar band, so a clamped area can never reach the
  // bottom-edge Left and OK indicators: in practice this query measures the
  // indicators that float over the content, which is the Right one on the Stick
  // boards. It reports no result about the bottom two rather than proving them
  // clear.
  lv_area_t viewport;
  lv_obj_get_coords(page, &viewport);

  uint32_t overlaps = 0;
  std::function<void(lv_obj_t *)> visit = [&](lv_obj_t *obj) {
    if ((obj == nullptr) || !lv_obj_is_valid(obj) || !lv_obj_is_visible(obj)) {
      return;
    }
    // Only leaf content counts. A row container spans the full page width by
    // construction, so counting it would report an overlap on every page. The
    // value-bearing widgets matter as much as the labels: the timer rows are
    // rollers, so a query that saw only labels missed the seconds values the
    // indicator covers.
    if (simIsMeasuredLeaf(obj)) {
      lv_area_t coords;
      lv_obj_get_coords(obj, &coords);
      lv_area_t area = simDrawnArea(obj, coords);
      // LVGL clips children through every ancestor before drawing them. Keep
      // the simulator metric on that visible intersection, including scroll
      // rows and LV_OBJ_FLAG_OVERFLOW_VISIBLE, rather than counting an
      // off-row child whose coordinates still reach the page viewport.
      if (lv_obj_area_is_visible(obj, &area) && simAreasIntersect(area, viewport)) {
        area.x1 = std::max(area.x1, viewport.x1);
        area.y1 = std::max(area.y1, viewport.y1);
        area.x2 = std::min(area.x2, viewport.x2);
        area.y2 = std::min(area.y2, viewport.y2);
        for (const lv_area_t &indicator : indicators) {
          if (simAreasIntersect(area, indicator)) {
            overlaps++;
            break;
          }
        }
      }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
      visit(lv_obj_get_child(obj, i));
    }
  };
  visit(page);

  return overlaps;
}

// How many pairs of visible content widgets on the current page are drawn over
// each other. It is the one layout defect no fit or scroll query can see: a
// grid cell holding two entries still fits, it is simply unreadable.
uint32_t UI::countLabelOverlaps(void) {
  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == nullptr) {
    return 0;
  }
  lv_obj_update_layout(page);

  // Only what is on screen counts, so every area is clamped to the page
  // viewport first and anything entirely outside it is dropped. A scrolled page
  // keeps coordinates for rows that are clipped away, and two of those drawn on
  // top of each other are not something a user can see.
  lv_area_t viewport;
  lv_obj_get_coords(page, &viewport);

  std::vector<lv_area_t> boxes;
  std::function<void(lv_obj_t *)> visit = [&](lv_obj_t *obj) {
    if ((obj == nullptr) || !lv_obj_is_valid(obj) || !lv_obj_is_visible(obj)) {
      return;
    }
    // A floating widget is drawn over the page on purpose: the shutter lock and
    // the reconnect banner both sit on top of their page and are not a
    // collision. Only widgets that take part in the layout can collide. Images
    // are excluded here because an icon and the name under it share a cell by
    // design on the icon grids.
    if (simIsMeasuredLeaf(obj) && !lv_obj_check_type(obj, &lv_image_class)
        && !lv_obj_has_flag(obj, LV_OBJ_FLAG_FLOATING)) {
      lv_area_t coords;
      lv_obj_get_coords(obj, &coords);
      lv_area_t area = simDrawnArea(obj, coords);
      // Use LVGL's native ancestor clipping for the same reason as the
      // indicator metric above. Do not put this in simDrawnArea: cut-labels
      // intentionally inspect the raw drawn area against its parent.
      if (lv_obj_area_is_visible(obj, &area) && simAreasIntersect(area, viewport)) {
        area.x1 = std::max(area.x1, viewport.x1);
        area.y1 = std::max(area.y1, viewport.y1);
        area.x2 = std::min(area.x2, viewport.x2);
        area.y2 = std::min(area.y2, viewport.y2);
        boxes.push_back(area);
      }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
      visit(lv_obj_get_child(obj, i));
    }
  };
  visit(page);

  uint32_t overlaps = 0;
  for (size_t i = 0; i < boxes.size(); i++) {
    for (size_t j = i + 1; j < boxes.size(); j++) {
      if (simAreasIntersect(boxes[i], boxes[j])) {
        overlaps++;
      }
    }
  }
  return overlaps;
}

// Count visible content that intersects conservative bounds around the focused
// widget's body, outline, and outline padding. This deliberately excludes the
// focus object's own descendants (for example a button label) and ancestors,
// while retaining LVGL visibility and current-page clipping. It is a
// decoration diagnostic, not a replacement for the content-only label overlap
// metric.
uint32_t UI::countFocusOverlaps(void) {
  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  lv_obj_t *focused = lv_group_get_focused(m_Group);
  if (page == nullptr || focused == nullptr || !lv_obj_is_valid(focused)
      || !lv_obj_is_visible(focused)) {
    return 0;
  }
  bool focusedOnPage = false;
  for (lv_obj_t *ancestor = focused; ancestor != nullptr; ancestor = lv_obj_get_parent(ancestor)) {
    if (ancestor == page) {
      focusedOnPage = true;
      break;
    }
  }
  if (!focusedOnPage) {
    return 0;
  }
  lv_obj_update_layout(page);
  lv_area_t viewport;
  lv_obj_get_coords(page, &viewport);
  lv_area_t focusArea;
  lv_obj_get_coords(focused, &focusArea);
  const int32_t outline = lv_obj_get_style_outline_width(focused, LV_PART_MAIN);
  const int32_t outlinePad = lv_obj_get_style_outline_pad(focused, LV_PART_MAIN);
  if (outline <= 0 || lv_obj_get_style_outline_opa(focused, LV_PART_MAIN) == LV_OPA_TRANSP) {
    return 0;
  }
  const int32_t expansion = outline + outlinePad;
  focusArea.x1 -= expansion;
  focusArea.y1 -= expansion;
  focusArea.x2 += expansion;
  focusArea.y2 += expansion;
  if (!lv_obj_area_is_visible(focused, &focusArea) || !simAreasIntersect(focusArea, viewport)) {
    return 0;
  }
  focusArea.x1 = std::max(focusArea.x1, viewport.x1);
  focusArea.y1 = std::max(focusArea.y1, viewport.y1);
  focusArea.x2 = std::min(focusArea.x2, viewport.x2);
  focusArea.y2 = std::min(focusArea.y2, viewport.y2);

  auto related = [focused](lv_obj_t *candidate) {
    for (lv_obj_t *ancestor = candidate; ancestor != nullptr;
         ancestor = lv_obj_get_parent(ancestor)) {
      if (ancestor == focused) {
        return true;
      }
    }
    for (lv_obj_t *ancestor = focused; ancestor != nullptr;
         ancestor = lv_obj_get_parent(ancestor)) {
      if (ancestor == candidate) {
        return true;
      }
    }
    return false;
  };

  uint32_t overlaps = 0;
  std::function<void(lv_obj_t *)> visit = [&](lv_obj_t *obj) {
    if (obj == nullptr || !lv_obj_is_valid(obj) || !lv_obj_is_visible(obj)) {
      return;
    }
    if (!related(obj) && simIsMeasuredLeaf(obj)) {
      lv_area_t coords;
      lv_obj_get_coords(obj, &coords);
      lv_area_t area = simDrawnArea(obj, coords);
      if (lv_obj_area_is_visible(obj, &area) && simAreasIntersect(area, focusArea)) {
        overlaps++;
      }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
      visit(lv_obj_get_child(obj, i));
    }
  };
  visit(page);
  return overlaps;
}

// How many visible labels on the current page cannot draw all of their text.
// A name that has lost characters reads as a different entry, so the count is
// asserted at zero rather than measured.
//
// Two ways a label loses characters, and the query has to see both. Its own
// text can be wider than the box it was given. Or the box is wide enough but
// sits partly outside its parent, which clips it: the touch-layout Remote page
// at the maximum size draws "Shu tter Loc k" with the final glyph clipped by
// the cell, and a query that only compared the label against itself read 0.
UI::spin_rows_t UI::measureSpinRows(void) {
  uint32_t clippedValues = 0;
  uint32_t minNameChars = UINT32_MAX;
  uint32_t cutNames = 0;

  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == nullptr) {
    return {clippedValues, minNameChars, cutNames};
  }
  lv_obj_update_layout(page);

  // How many leading characters of the label's own text are drawn inside the
  // given width. The prefix is grown one byte at a time and measured in the
  // label's own face, so this is what a reader can make out, not what
  // lv_label_set_text was handed.
  const auto visibleChars = [](lv_obj_t *label, int32_t width) {
    const char *text = lv_label_get_text(label);
    if (text == nullptr) {
      return static_cast<uint32_t>(0);
    }
    if ((lv_label_get_long_mode(label) == LV_LABEL_LONG_WRAP) && (width > 0)) {
      lv_point_t required = {0, 0};
      const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
      lv_text_get_size(&required, text, font == nullptr ? LV_FONT_DEFAULT : font,
                       lv_obj_get_style_text_letter_space(label, LV_PART_MAIN),
                       lv_obj_get_style_text_line_space(label, LV_PART_MAIN), width,
                       LV_TEXT_FLAG_NONE);
      if ((required.x <= width) && (required.y <= lv_obj_get_content_height(label))) {
        return static_cast<uint32_t>(std::char_traits<char>::length(text));
      }
      return static_cast<uint32_t>(0);
    }
    // A label at its natural width shows all of its text, whatever the per
    // glyph rounding of the prefix walk below says. Only a label narrower than
    // its own text loses characters.
    if (lv_obj_get_self_width(label) <= width) {
      return static_cast<uint32_t>(std::char_traits<char>::length(text));
    }
    const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t spacing = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
    std::string prefix;
    uint32_t fitted = 0;
    for (const char *c = text; *c != '\0'; c++) {
      prefix.push_back(*c);
      lv_point_t size = {0, 0};
      lv_text_get_size(&size, prefix.c_str(), font, spacing, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
      if (size.x > width) {
        break;
      }
      fitted++;
    }
    return fitted;
  };

  std::function<void(lv_obj_t *)> visit = [&](lv_obj_t *obj) {
    if ((obj == nullptr) || !lv_obj_is_valid(obj) || !lv_obj_is_visible(obj)) {
      return;
    }
    // A spin row is a menu container whose only visible children are two labels,
    // the setting name and its value, which is what addSpinItem builds. The
    // menu container class is part of the shape on purpose: the spirit level's
    // readout row is a plain object holding two labels and is not a spin row,
    // and without the class check it reported into these numbers.
    std::vector<lv_obj_t *> visible;
    bool labelsOnly = true;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
      lv_obj_t *child = lv_obj_get_child(obj, i);
      if ((child == nullptr) || !lv_obj_is_valid(child) || !lv_obj_is_visible(child)) {
        continue;
      }
      visible.push_back(child);
      labelsOnly = labelsOnly && lv_obj_check_type(child, &lv_label_class);
    }
    const bool spinRow =
        labelsOnly && (visible.size() == 2) && lv_obj_check_type(obj, &lv_menu_cont_class);
    if (spinRow) {
      lv_obj_t *name = visible[0];
      lv_obj_t *value = visible[1];

      // The row is what clips, not the label. A content-sized label is exactly
      // as wide as its own text, so comparing the two is a tautology that reads
      // 0 however far the label hangs out of its row. Measure the label's box
      // against the row's content box instead: every pixel of the value has to
      // land inside the row that draws it.
      lv_area_t row;
      lv_obj_get_content_coords(obj, &row);
      lv_area_t box;
      lv_obj_get_coords(value, &box);
      if ((box.x1 < row.x1) || (box.x2 > row.x2) || (box.y1 < row.y1) || (box.y2 > row.y2)) {
        clippedValues++;
      } else if (lv_label_get_long_mode(value) == LV_LABEL_LONG_DOT) {
        // An ellipsis is a lost character even when the box fits, so a value on
        // this mode counts whatever its geometry says.
        clippedValues++;
      }

      // Measure the name against the room the row actually gives it, which is
      // its own box intersected with the row. The scenario requires the whole
      // name, just as it requires the whole value.
      lv_area_t nameBox;
      lv_obj_get_coords(name, &nameBox);
      const int32_t nameRight = std::min(nameBox.x2, row.x2);
      const int32_t nameLeft = std::max(nameBox.x1, row.x1);
      const int32_t drawn = (nameRight >= nameLeft) ? (nameRight - nameLeft + 1) : 0;
      const int32_t padded = drawn - lv_obj_get_style_pad_left(name, LV_PART_MAIN)
                             - lv_obj_get_style_pad_right(name, LV_PART_MAIN);
      const uint32_t shown = visibleChars(name, padded);
      minNameChars = std::min(minNameChars, shown);
      const char *nameText = lv_label_get_text(name);
      if ((nameText != nullptr) && (shown < std::char_traits<char>::length(nameText))) {
        cutNames++;
      }
      return;
    }
    for (lv_obj_t *child : visible) {
      visit(child);
    }
  };
  visit(page);

  return {clippedValues, minNameChars, cutNames};
}

uint32_t UI::countCutLabels(void) {
  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == nullptr) {
    return 0;
  }
  lv_obj_update_layout(page);

  lv_area_t viewport;
  lv_obj_get_coords(page, &viewport);

  uint32_t cut = 0;
  std::function<void(lv_obj_t *)> visit = [&](lv_obj_t *obj) {
    if ((obj == nullptr) || !lv_obj_is_valid(obj) || !lv_obj_is_visible(obj)) {
      return;
    }
    // A scrolling label is not intrinsically too narrow because it shows the
    // whole text over time. It is still cut if its drawn box escapes its
    // immediate parent's clipping box.
    if (lv_obj_check_type(obj, &lv_label_class) && !lv_obj_has_flag(obj, LV_OBJ_FLAG_FLOATING)) {
      lv_area_t coords;
      lv_obj_get_coords(obj, &coords);
      if (simAreasIntersect(coords, viewport)) {
        const int32_t width = lv_obj_get_content_width(obj);
        const auto longMode = lv_label_get_long_mode(obj);
        const bool scrolls =
            (longMode == LV_LABEL_LONG_SCROLL) || (longMode == LV_LABEL_LONG_SCROLL_CIRCULAR);
        bool cutByOwnBox = false;
        if ((longMode == LV_LABEL_LONG_WRAP) && (width > 0)) {
          lv_point_t required = {0, 0};
          const char *text = lv_label_get_text(obj);
          const lv_font_t *font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
          lv_text_get_size(
              &required, text == nullptr ? "" : text, font == nullptr ? LV_FONT_DEFAULT : font,
              lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN),
              lv_obj_get_style_text_line_space(obj, LV_PART_MAIN), width, LV_TEXT_FLAG_NONE);
          cutByOwnBox = (required.x > width) || (required.y > lv_obj_get_content_height(obj));
        } else {
          cutByOwnBox = !scrolls && (width > 0) && (lv_obj_get_self_width(obj) > width);
        }
        // Position against the parent's clipping box. Padding affects layout,
        // not clipping, so content coordinates are too strict here.
        // A label whose text fits
        // its own box still loses glyphs when the box hangs over the edge of
        // the cell that holds it.
        bool clippedByParent = false;
        lv_obj_t *parent = lv_obj_get_parent(obj);
        if (parent != nullptr) {
          lv_area_t parentBox;
          lv_obj_get_coords(parent, &parentBox);
          lv_area_t drawn = simDrawnArea(obj, coords);
          clippedByParent = (drawn.x1 < parentBox.x1) || (drawn.x2 > parentBox.x2)
                            || (drawn.y1 < parentBox.y1) || (drawn.y2 > parentBox.y2);
        }
        if (cutByOwnBox || clippedByParent) {
          cut++;
        }
      }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
      visit(lv_obj_get_child(obj, i));
    }
  };
  visit(page);
  return cut;
}

namespace {

/**
 * The label carrying a menu row's text, or nullptr. Encoder focus can sit on
 * a row's switch or roller instead of the row container, so normalize those
 * widgets to their immediate parent first.
 *
 * addMenuItem() builds a row as a container whose first label child holds the
 * text. A multi-connect row is a checkbox and carries its own text instead.
 */
lv_obj_t *simRowLabel(lv_obj_t *row) {
  if (row == nullptr || !lv_obj_is_valid(row)) {
    return nullptr;
  }
  if (lv_obj_check_type(row, &lv_switch_class) || lv_obj_check_type(row, &lv_roller_class)) {
    row = lv_obj_get_parent(row);
    if (row == nullptr || !lv_obj_is_valid(row)) {
      return nullptr;
    }
  }
  if (lv_obj_check_type(row, &lv_label_class)) {
    return row;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(row); i++) {
    lv_obj_t *child = lv_obj_get_child(row, i);
    if (child != nullptr && lv_obj_check_type(child, &lv_label_class)) {
      return child;
    }
  }
  return nullptr;
}

}  // namespace

std::string UI::simQueryState(const char *key) {
  const std::string query = key == nullptr ? "" : key;
  if (query.compare(0, 8, "console.") == 0) {
    return simConsoleField(query.c_str() + 8);
  }
  if (query == "sim_action_on_ui") {
    return m_SimLastActionOnUi.load() ? "yes" : "no";
  }
  if (query == "draw_buffers") {
    // Release target: one buffer on narrow panels, two on wide panels.
    return m_Width <= UIMemory::NARROW_PANEL_WIDTH ? "1" : "2";
  }
  if (query == "flush_serialized") {
    return m_SingleBuffer ? "yes" : "no";
  }
  if (query == "button_presses") {
    return std::to_string(m_SimButtonPresses.load(std::memory_order_relaxed));
  }
  if (query == "button_holds") {
    return std::to_string(m_SimButtonHolds.load(std::memory_order_relaxed));
  }

  if (query == "pairing_code" || query == "pairing_kind" || query == "pairing_overflow") {
    const bool open = m_PairingDialog != nullptr && lv_obj_is_valid(m_PairingDialog);
    if (!open || !m_PairingIsCamera) {
      return query == "pairing_overflow" ? "no" : "none";
    }
    if (query == "pairing_kind") {
      lv_obj_t *footer = lv_msgbox_get_footer(m_PairingDialog);
      const uint32_t buttons = footer == nullptr ? 0 : lv_obj_get_child_count(footer);
      return buttons >= 2 ? "confirm" : "display";
    }
    if (query == "pairing_overflow") {
      lv_obj_update_layout(m_PairingDialog);
      lv_area_t box;
      lv_obj_get_coords(m_PairingDialog, &box);
      bool overflow = box.x1 < 0 || box.y1 < 0 || box.x2 >= m_Width || box.y2 >= m_Height;
      lv_obj_t *content = lv_msgbox_get_content(m_PairingDialog);
      if (content != nullptr) {
        overflow = overflow || lv_obj_get_scroll_bottom(content) > 0
                   || lv_obj_get_scroll_top(content) > 0 || lv_obj_get_scroll_left(content) > 0
                   || lv_obj_get_scroll_right(content) > 0;
      }
      // The footer carries the action labels. A horizontally scrolled footer or
      // a button outside its parent is just as unreadable as clipped body text.
      lv_obj_t *footer = lv_msgbox_get_footer(m_PairingDialog);
      if (footer != nullptr) {
        overflow = overflow || lv_obj_get_scroll_bottom(footer) > 0
                   || lv_obj_get_scroll_top(footer) > 0 || lv_obj_get_scroll_left(footer) > 0
                   || lv_obj_get_scroll_right(footer) > 0;
        lv_area_t footer_area;
        lv_obj_get_coords(footer, &footer_area);
        for (uint32_t i = 0; i < lv_obj_get_child_count(footer); i++) {
          lv_obj_t *child = lv_obj_get_child(footer, i);
          if ((child == nullptr) || !lv_obj_is_valid(child)) {
            continue;
          }
          lv_area_t child_area;
          lv_obj_get_coords(child, &child_area);
          overflow = overflow || (child_area.x1 < footer_area.x1)
                     || (child_area.x2 > footer_area.x2) || (child_area.y1 < footer_area.y1)
                     || (child_area.y2 > footer_area.y2);
          lv_obj_t *text = lv_obj_get_child(child, 0);
          if ((text != nullptr) && lv_obj_check_type(text, &lv_label_class)) {
            const char *label = lv_label_get_text(text);
            if ((label != nullptr) && (label[0] != '\0')) {
              lv_point_t size = {0, 0};
              lv_text_get_size(&size, label, lv_obj_get_style_text_font(text, LV_PART_MAIN),
                               lv_obj_get_style_text_letter_space(text, LV_PART_MAIN),
                               lv_obj_get_style_text_line_space(text, LV_PART_MAIN), LV_COORD_MAX,
                               LV_TEXT_FLAG_EXPAND);
              overflow = overflow || (size.x > lv_obj_get_content_width(text));
            }
          }
        }
      }
      return overflow ? "yes" : "no";
    }
    lv_obj_t *content = lv_msgbox_get_content(m_PairingDialog);
    if (content != nullptr) {
      for (uint32_t i = 0; i < lv_obj_get_child_count(content); i++) {
        lv_obj_t *child = lv_obj_get_child(content, i);
        if (!lv_obj_check_type(child, &lv_label_class)) {
          continue;
        }
        const char *text = lv_label_get_text(child);
        if (text != nullptr && std::strlen(text) == 6 && std::strspn(text, "0123456789") == 6) {
          return text;
        }
      }
    }
    return "none";
  }

  if (query == "pairing_pending") {
    auto camera = simPairingCamera(true);
    return camera && camera->hasPendingPairing() ? "yes" : "no";
  }

  if (query == "pairing_timer") {
    if (m_PairingTimer == nullptr) {
      return "none";
    }
    return lv_timer_get_paused(m_PairingTimer) ? "paused" : "running";
  }

  // Which routing the physical buttons are using. Non-touch boards switch
  // between encoder navigation for menus and modals and fixed page coordinates
  // for SHUTTER and PRESET pages; a scenario has to see that switch to prove a
  // dialog footer is actually reachable with the hardware buttons.
  if (query == "input_mode") {
    if (M5.Touch.isEnabled()) {
      return "touch";
    }
    return lv_indev_get_type(m_ButtonO) == LV_INDEV_TYPE_ENCODER ? "encoder" : "button";
  }

  if (query == "blind_remote") {
    return isBlindRemoteActive() ? "yes" : "no";
  }

  // Keep diagnostics assertions tied to the actual rendered labels. These
  // queries are simulator-only and intentionally return small, stable tokens
  // so scenarios can check dynamic values without depending on clock/build
  // timestamps or host-specific formatting.
  if (query.compare(0, 5, "diag.") == 0) {
    const std::string field = query.substr(5);
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    const lv_obj_t *aboutPage = m_Menu.at(m_AboutStr).page;
    const lv_obj_t *devicePage = m_Menu.at(m_DeviceInfoStr).page;
    const lv_obj_t *batteryPage = m_Menu.at(m_BatteryStr).page;
    const lv_obj_t *powerPage = m_Menu.at(m_PowerStateStr).page;
    const lv_obj_t *blePage = m_Menu.at(m_BLEStr).page;
    const lv_obj_t *nmeaPage = m_Menu.at(m_GPSNMEAStr).page;

    const auto findLabelObject = [](lv_obj_t *root, const char *prefix) -> lv_obj_t * {
      std::function<lv_obj_t *(lv_obj_t *)> visit = [&](lv_obj_t *obj) -> lv_obj_t * {
        if (obj == nullptr) {
          return nullptr;
        }
        if (lv_obj_check_type(obj, &lv_label_class)) {
          const char *text = lv_label_get_text(obj);
          if (text != nullptr && std::strncmp(text, prefix, std::strlen(prefix)) == 0) {
            return obj;
          }
        }
        for (uint32_t n = 0; n < lv_obj_get_child_count(obj); n++) {
          lv_obj_t *result = visit(lv_obj_get_child(obj, n));
          if (result != nullptr) {
            return result;
          }
        }
        return nullptr;
      };
      return visit(root);
    };

    const auto findLabel = [&](lv_obj_t *root, const char *prefix) {
      lv_obj_t *label = findLabelObject(root, prefix);
      if (label == nullptr) {
        return std::string();
      }
      const char *text = lv_label_get_text(label);
      return text == nullptr ? std::string() : std::string(text);
    };

    const auto labelVisible = [&](lv_obj_t *root, const char *prefix) {
      lv_obj_t *label = findLabelObject(root, prefix);
      lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
      if (label == nullptr || page == nullptr) {
        return false;
      }
      lv_area_t labelArea = {};
      lv_area_t viewport = {};
      lv_obj_get_coords(label, &labelArea);
      lv_obj_get_coords(page, &viewport);
      return lv_obj_is_visible(label) && (labelArea.x1 >= viewport.x1)
             && (labelArea.x2 <= viewport.x2) && (labelArea.y1 >= viewport.y1)
             && (labelArea.y2 <= viewport.y2);
    };

    const auto labelText = [](lv_obj_t *label) {
      if (label == nullptr || !lv_obj_is_valid(label)) {
        return std::string();
      }
      const char *text = lv_label_get_text(label);
      return text == nullptr ? std::string() : std::string(text);
    };

    const auto labelValue = [&](lv_obj_t *root, const char *prefix) {
      const std::string text = findLabel(root, prefix);
      return text.size() > std::strlen(prefix) ? text.substr(std::strlen(prefix)) : std::string();
    };

    const auto uptimeIsSane = [](const std::string &value) {
      unsigned hours = 0;
      unsigned minutes = 0;
      unsigned seconds = 0;
      char extra = '\0';
      return std::sscanf(value.c_str(), "%u:%u:%u%c", &hours, &minutes, &seconds, &extra) == 3
             && minutes < 60 && seconds < 60;
    };

    const auto heapIsSane = [](const std::string &value) {
      unsigned freeHeap = 0;
      unsigned minimum = 0;
      char extra = '\0';
      return std::sscanf(value.c_str(), "%u B, min %u B%c", &freeHeap, &minimum, &extra) == 2
             && freeHeap >= minimum && minimum > 0;
    };

    if (field == "about.build") {
      return (page == aboutPage && !labelValue(m_Menu.at(m_AboutStr).page, "Build:\n").empty())
                 ? "yes"
                 : "no";
    }
    if (field == "about.uptime") {
      return (page == aboutPage
              && uptimeIsSane(labelValue(m_Menu.at(m_AboutStr).page, "Uptime:\n")))
                 ? "yes"
                 : "no";
    }
    if (field == "about.heap") {
      return (page == aboutPage && heapIsSane(labelValue(m_Menu.at(m_AboutStr).page, "Heap:\n")))
                 ? "yes"
                 : "no";
    }
    if (field == "about.reset") {
      return (page == aboutPage && !labelValue(m_Menu.at(m_AboutStr).page, "Reset:\n").empty())
                 ? "yes"
                 : "no";
    }
    if (field == "about.reset_visible") {
      return (page == aboutPage && labelVisible(m_Menu.at(m_AboutStr).page, "Reset:\n")) ? "yes"
                                                                                         : "no";
    }

    if (field == "device.chip") {
      unsigned cores = 0;
      unsigned flash = 0;
      char extra = '\0';
      const std::string coreText = labelValue(m_Menu.at(m_DeviceInfoStr).page, "Cores: ");
      const std::string flashText = labelValue(m_Menu.at(m_DeviceInfoStr).page, "Flash: ");
      const bool numeric = std::sscanf(coreText.c_str(), "%u%c", &cores, &extra) == 1
                           && std::sscanf(flashText.c_str(), "%u MB%c", &flash, &extra) == 1;
      return (page == devicePage && numeric && cores > 0 && flash > 0
              && !labelValue(m_Menu.at(m_DeviceInfoStr).page, "Chip:\n").empty())
                 ? "yes"
                 : "no";
    }
    if (field == "device.uptime") {
      return (page == devicePage
              && uptimeIsSane(labelValue(m_Menu.at(m_DeviceInfoStr).page, "Uptime:\n")))
                 ? "yes"
                 : "no";
    }
    if (field == "device.heap") {
      return (page == devicePage
              && heapIsSane(labelValue(m_Menu.at(m_DeviceInfoStr).page, "Heap:\n")))
                 ? "yes"
                 : "no";
    }
    if (field == "device.reset") {
      return (page == devicePage
              && !labelValue(m_Menu.at(m_DeviceInfoStr).page, "Reset:\n").empty())
                 ? "yes"
                 : "no";
    }

    if (field == "battery.level") {
      unsigned level = 0;
      char extra = '\0';
      const std::string value = labelText(m_Status.batteryLevel);
      const size_t prefixLength = std::strlen("Level: ");
      const bool valid = value.compare(0, prefixLength, "Level: ") == 0
                         && std::sscanf(value.c_str() + prefixLength, "%u%%%c", &level, &extra) == 1
                         && level <= 100;
      return (page == batteryPage && valid) ? "yes" : "no";
    }
    if (field == "battery.voltage") {
      unsigned volts = 0;
      unsigned millivolts = 0;
      char extra = '\0';
      const std::string value = labelText(m_Status.batteryVoltage);
      const size_t prefixLength = std::strlen("Volts: ");
      const bool valid =
          value.compare(0, prefixLength, "Volts: ") == 0
          && std::sscanf(value.c_str() + prefixLength, "%u.%u%c", &volts, &millivolts, &extra) == 2
          && volts > 0 && millivolts <= 999;
      return (page == batteryPage && valid) ? "yes" : "no";
    }
    if (field == "battery.charging") {
      const std::string value = labelText(m_Status.batteryCharging);
      const size_t prefixLength = std::strlen("Charging: ");
      if (page != batteryPage || value.compare(0, prefixLength, "Charging: ") != 0) {
        return "invalid";
      }
      const std::string state = value.substr(prefixLength);
      return (state == "yes" || state == "no") ? state : "invalid";
    }

    if (field == "power.cpu") {
      unsigned minimum = 0;
      unsigned maximum = 0;
      char extra = '\0';
      const std::string value = labelValue(m_Menu.at(m_PowerStateStr).page, "CPU:\n");
      const bool valid =
          std::sscanf(value.c_str(), "%u to %u MHz%c", &minimum, &maximum, &extra) == 2
          && minimum > 0 && maximum >= minimum;
      return (page == powerPage && valid) ? "yes" : "no";
    }
    if (field == "power.sleep") {
      const std::string value = labelValue(m_Menu.at(m_PowerStateStr).page, "Light sleep:\n");
      return (page == powerPage && (value == "on" || value == "off")) ? "yes" : "no";
    }

    if (field == "ble") {
      if (page != blePage) {
        return "invalid";
      }
      const std::string value = labelText(m_Diagnostics.ble);
      if (value == "No connected cameras") {
        return "no_cameras";
      }
      return (value.find("Profile: ") != std::string::npos
              && value.find("RSSI: ") != std::string::npos)
                 ? "camera"
                 : "invalid";
    }

    if (field == "nmea") {
      const std::string fix = labelText(m_NMEA.fix);
      const std::string counters = labelText(m_NMEA.counters);
      const std::string config = labelText(m_NMEA.config);
      const bool valid =
          fix.find(" sats, hdop ") != std::string::npos && fix.find(" ago, ") != std::string::npos
          && fix.find(" km/h") != std::string::npos && counters.find("rx ") == 0
          && counters.find("\nok ") != std::string::npos
          && counters.find(", bad ") != std::string::npos && config.find("cfg ") == 0;
      return (page == nmeaPage && valid) ? "yes" : "no";
    }

    // The refusal names the Raw NMEA page renders, as one comma separated
    // token, so a scenario can assert that a setting the part cannot take is
    // shown to the user and not only logged. "none" means the page is not open,
    // the label is missing, or nothing was refused.
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
    if (field == "nmea.refusals") {
      const std::string config = labelText(m_NMEA.config);
      const size_t start = config.find("refused: ");
      if (start == std::string::npos) {
        return "none";
      }
      const size_t begin = start + std::strlen("refused: ");
      const size_t end = config.find('\n', begin);
      const std::string list = config.substr(begin, (end == std::string::npos) ? end : end - begin);
      std::string out;
      for (const char c : list) {
        out += (c == ' ') ? ',' : c;
      }
      return out.empty() ? "none" : out;
    }
#endif

    return "";
  }

  if (query == "connect_box") {
    const bool hidden = m_ConnectContext.messageBox == nullptr
                        || lv_obj_has_flag(m_ConnectContext.messageBox, LV_OBJ_FLAG_HIDDEN);
    return hidden ? "hidden" : "visible";
  }

  // Count the physical navigation indicators that LVGL currently exposes.
  // This is deliberately a visibility query, not a pointer-existence check:
  // connect modals hide these objects while they own the screen.
  if (query == "indicators_visible") {
    uint8_t visible = 0;
    for (lv_obj_t *indicator : {m_Left, m_OK, m_Right}) {
      if (indicator != nullptr && lv_obj_is_valid(indicator) && lv_obj_is_visible(indicator)) {
        visible++;
      }
    }
    return std::to_string(visible);
  }

  // Whether any shutter button indicator currently latches LV_STATE_FOCUSED, the
  // green focus outline that must not survive a button press or release. The
  // indicators are pure hints, so this must always read "no".
  if (query == "indicators_focused") {
    for (lv_obj_t *indicator : {m_Left, m_OK, m_Right}) {
      if (indicator != nullptr && lv_obj_has_state(indicator, LV_STATE_FOCUSED)) {
        return "yes";
      }
    }
    return "no";
  }

  // Persisted bulb exposure duration in milliseconds. Lets a scenario confirm
  // that stepping the exposure preset picker snapped and saved Settings::BULB.
  if (query == "bulb_ms") {
    SpinValue::nvs_t nvs = Settings::load<Settings::BULB>();
    SpinValue value(nvs);
    return std::to_string(value.toMilliseconds());
  }

  if (query == "disconnect_calls") {
    return std::to_string(g_simDisconnectCalls);
  }

  // Whether the non-blocking mid-session reconnect indicator is showing. It must
  // appear while a live link is being reconnected and clear once it is back, all
  // without the connect progress box taking over the screen.
  if (query == "reconnecting") {
    const bool hidden = m_Status.reconnectingIcon == nullptr
                        || lv_obj_has_flag(m_Status.reconnectingIcon, LV_OBJ_FLAG_HIDDEN);
    return hidden ? "no" : "yes";
  }

  // Color state of the status-row Bluetooth symbol. It is hidden except during a
  // mid-session reconnect, where it must render red so the drop is unmistakable.
  // Reports "hidden" when it is not showing, "red" when the visible glyph is
  // recolored red, otherwise "other", so a scenario can assert the red state
  // tracks the reconnect and clears on recovery.
  if (query == "bt_color") {
    lv_obj_t *icon = m_Status.reconnectingIcon;
    if (icon == nullptr || lv_obj_has_flag(icon, LV_OBJ_FLAG_HIDDEN)) {
      return "hidden";
    }
    const lv_color_t recolor = lv_obj_get_style_image_recolor(icon, LV_PART_MAIN);
    const lv_color_t red = lv_palette_main(LV_PALETTE_RED);
    return lv_color_eq(recolor, red) ? "red" : "other";
  }

  // The current menu header title text. On the connected page it reads
  // "Connected" while active and "Reconnecting" (or "Reconnecting (i/n)") during
  // a mid-session reconnect, so a scenario can assert the text tracks the drop
  // and clears on recovery, independently of the reconnecting icon.
  if (query == "status_text") {
    if (m_Status.menuTitle == nullptr) {
      return "none";
    }
    const char *text = lv_label_get_text(m_Status.menuTitle);
    return (text != nullptr) ? std::string(text) : std::string("none");
  }

  // The reconnect count carried in the "Reconnecting (i/n)" title as a single
  // token "i/n": i cameras of the n in the session are currently down. Uses the
  // exact counts the title formats from, so a scenario can assert the per-device
  // count without matching a string that contains a space.
  if (query == "reconnect_count") {
    auto &control = Control::getInstance();
    const size_t total = control.getTargetCount();
    const size_t connected = control.getConnectedTargetCount();
    const size_t down = (total > connected) ? (total - connected) : 0;
    return std::to_string(down) + "/" + std::to_string(total);
  }

  // The Remote shutter page reconnect banner. Reports "hidden" when the banner
  // is not showing, otherwise its label text ("Reconnecting" or "Reconnecting
  // (i/n)"), so a scenario can assert the shutter page surfaces a mid-session
  // drop with the per-device count and clears it on recovery, independently of
  // the connected-page title. The label text is the full string regardless of
  // any wrap on the narrow panel, so the assertion holds on every board.
  if (query == "remote_status") {
    const bool hidden =
        m_RemoteReconnect == nullptr || lv_obj_has_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);
    if (hidden) {
      return "hidden";
    }
    if (m_RemoteReconnectLabel == nullptr) {
      return "shown";
    }
    const char *text = lv_label_get_text(m_RemoteReconnectLabel);
    return (text != nullptr) ? std::string(text) : std::string("shown");
  }

  // Token-safe visibility of the shutter page reconnect banner ("yes"/"no"), so
  // a multi-connect scenario can assert it is showing without matching the label
  // text that carries a space in "Reconnecting (i/n)". Pair with reconnect_count
  // for the per-device count.
  if (query == "remote_reconnecting") {
    const bool hidden =
        m_RemoteReconnect == nullptr || lv_obj_has_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);
    return hidden ? "no" : "yes";
  }

  // "yes" when the shutter banner reflects the dropped-camera name policy for
  // this panel: the name is shown when exactly one camera is down and the panel
  // is wide enough (135 px and up), and omitted otherwise (the 80 px StickC, or
  // when more than one is down). Comparing the actual banner text against the
  // expected policy lets a single scenario assert the naming on every board
  // width, and gives the assertion teeth: showing the name where it should not,
  // or dropping it where it should appear, both flip this to "no".
  if (query == "remote_named") {
    const bool hidden =
        m_RemoteReconnect == nullptr || lv_obj_has_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);
    if (hidden || m_RemoteReconnectLabel == nullptr) {
      return "no";
    }
    auto &control = Control::getInstance();
    const size_t total = control.getTargetCount();
    const size_t connected = control.getConnectedTargetCount();
    const size_t down = (total > connected) ? (total - connected) : 0;
    const std::string name = control.getDisconnectedName();
    const char *text = lv_label_get_text(m_RemoteReconnectLabel);
    const bool present =
        text != nullptr && !name.empty() && std::string(text).find(name) != std::string::npos;
    const bool expected = down == 1 && m_Width >= RECONNECT_NAME_MIN_WIDTH && !name.empty();
    return (present == expected) ? "yes" : "no";
  }

  // "yes" when the header battery block is anchored to the status row's right
  // edge, so it stays put regardless of which sibling status icons (GPS, the
  // reconnecting Bluetooth symbol) show or hide. A scenario asserts this across
  // connected and reconnecting states to prove the battery no longer reflows.
  if (query == "battery_pinned") {
    if (m_Header == nullptr || m_Status.batteryLabel == nullptr
        || m_Status.batteryIcon == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(m_Header);
    // The rightmost visible battery element: the percent label, or the icon when
    // the battery style hides the label.
    lv_obj_t *rightmost = m_Status.batteryLabel;
    if (lv_obj_has_flag(m_Status.batteryLabel, LV_OBJ_FLAG_HIDDEN)) {
      rightmost = m_Status.batteryIcon;
    }
    const int32_t elementRight = lv_obj_get_x2(rightmost);
    const int32_t padRight = lv_obj_get_style_pad_right(m_Header, LV_PART_MAIN);
    const int32_t headerRight = lv_obj_get_width(m_Header) - padRight - 1;
    return (headerRight - elementRight <= 4) ? "yes" : "no";
  }

  // The Bulb page reconnect banner, the counterpart of remote_status for the
  // other full-screen page shots are taken on. Reports "hidden" when the banner
  // is not showing, otherwise its label text, so a scenario can assert the Bulb
  // page surfaces a mid-session drop and clears it on recovery.
  if (query == "bulb_status") {
    const bool hidden =
        m_BulbReconnect == nullptr || lv_obj_has_flag(m_BulbReconnect, LV_OBJ_FLAG_HIDDEN);
    if (hidden) {
      return "hidden";
    }
    if (m_BulbReconnectLabel == nullptr) {
      return "shown";
    }
    const char *text = lv_label_get_text(m_BulbReconnectLabel);
    return (text != nullptr) ? std::string(text) : std::string("shown");
  }

  // Token-safe visibility of the Bulb page reconnect banner ("yes"/"no"), the
  // counterpart of remote_reconnecting. Pair with reconnect_count for the
  // per-device count.
  if (query == "bulb_reconnecting") {
    const bool hidden =
        m_BulbReconnect == nullptr || lv_obj_has_flag(m_BulbReconnect, LV_OBJ_FLAG_HIDDEN);
    return hidden ? "no" : "yes";
  }

  // The Bulb page counterpart of remote_named: "yes" when the Bulb banner text
  // matches the dropped-camera name policy for this panel. The Bulb banner shares
  // updatePageReconnectBanner with the shutter banner, so it names the dropped
  // camera under the same rule (exactly one down and the panel at least
  // RECONNECT_NAME_MIN_WIDTH wide) and omits it otherwise. Lets one scenario
  // assert the naming on every board width.
  if (query == "bulb_named") {
    const bool hidden =
        m_BulbReconnect == nullptr || lv_obj_has_flag(m_BulbReconnect, LV_OBJ_FLAG_HIDDEN);
    if (hidden || m_BulbReconnectLabel == nullptr) {
      return "no";
    }
    auto &control = Control::getInstance();
    const size_t total = control.getTargetCount();
    const size_t connected = control.getConnectedTargetCount();
    const size_t down = (total > connected) ? (total - connected) : 0;
    const std::string name = control.getDisconnectedName();
    const char *text = lv_label_get_text(m_BulbReconnectLabel);
    const bool present =
        text != nullptr && !name.empty() && std::string(text).find(name) != std::string::npos;
    const bool expected = down == 1 && m_Width >= RECONNECT_NAME_MIN_WIDTH && !name.empty();
    return (present == expected) ? "yes" : "no";
  }

  // Whether the connect liveness timer is parked. It must pause once the link is
  // fully down so it does not spin forever on a torn-down connection, and keep
  // running while active or reconnecting so a drop is observed.
  if (query == "connect_timer") {
    if (m_ConnectTimer == nullptr) {
      return "none";
    }
    return lv_timer_get_paused(m_ConnectTimer) ? "paused" : "running";
  }

  if (query == "connected") {
    // The UI only presents a connected camera once the progress box is gone,
    // the connected page is showing, and control reports an active link. A
    // stale-connected regression would fail at least one of these checks.
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    const bool onConnectedPage = (page == m_Menu.at(m_ConnectedStr).page);
    const bool boxHidden = m_ConnectContext.messageBox == nullptr
                           || lv_obj_has_flag(m_ConnectContext.messageBox, LV_OBJ_FLAG_HIDDEN);
    const bool active = Control::getInstance().getState() == Control::STATE_ACTIVE;
    return (onConnectedPage && boxHidden && active) ? "yes" : "no";
  }

  // Capability gating. These expose the intersection the UI applied to the
  // session, so a scenario can assert that a camera without a control sees it
  // disabled rather than silently ignored.
  if (query == "capability_focus") {
    return m_CapabilityFocus ? "yes" : "no";
  }
  if (query == "capability_bulb") {
    return m_CapabilityBulb ? "yes" : "no";
  }
  if (query == "capability_movie") {
    return m_CapabilityMovie ? "yes" : "no";
  }
  if (query == "focus_disabled") {
    return (m_Right != nullptr && lv_obj_has_state(m_Right, LV_STATE_DISABLED)) ? "yes" : "no";
  }
  if (query == "bulb_disabled") {
    lv_obj_t *bulbRow = m_Menu.at(m_RemoteBulb).button;
    return (bulbRow != nullptr && lv_obj_has_state(bulbRow, LV_STATE_DISABLED)) ? "yes" : "no";
  }

  // Low-battery policy state is simulator-only. It is derived from the real
  // message-box text so the scenario proves the policy reached the rendered
  // warning surface, not merely an internal counter.
  if (query == "low_battery") {
    if (m_LowBatteryMessageBox == nullptr || m_LowBatteryMessage == nullptr) {
      return "none";
    }
    const char *text = lv_label_get_text(m_LowBatteryMessage);
    if (text != nullptr && std::string(text) == m_LowBattCriticalText) {
      return "power_off_pending";
    }
    return "warn";
  }

#if defined(FURBLE_SIM)
  // Flush callbacks LVGL issued while the panel was in SLPIN. displayFlush()
  // returns before any swap or push in that state, so a non-zero count proves
  // the scenario exercised a redraw while off without paying for it.
  if (query == "flushes_suppressed_off") {
    return std::to_string(m_FlushedWhileOff);
  }
  if (query == "single_buffer") {
    return m_SingleBuffer ? "yes" : "no";
  }
  if (query == "flush_count") {
    return std::to_string(m_FlushCount);
  }
  if (query == "flush_wait_count") {
    return std::to_string(m_FlushWaitCount);
  }
  if (query == "scroll_labels") {
    return std::to_string(countScrollLabels(lv_menu_get_cur_main_page(m_MainMenu.main)));
  }
  if (query == "battery_label_writes") {
    return std::to_string(m_BatteryLabelWrites);
  }
#endif

  if (query == "disabled_rollers") {
    // How many rollers the current page holds in the disabled state. A setting
    // page whose controls a receiver capability must not remove stays at zero,
    // so a scenario can prove the control is still live on that receiver.
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "0";
    }
    uint32_t disabled = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(page); i++) {
      lv_obj_t *child = lv_obj_get_child(page, i);
      if ((child != nullptr) && lv_obj_check_type(child, &lv_roller_class)
          && lv_obj_has_state(child, LV_STATE_DISABLED)) {
        disabled++;
      }
    }
    return std::to_string(disabled);
  }
  if (query == "page") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == m_MainMenu.page) {
      return "main";
    }
    // Keep this map in lockstep with addMainMenu and the connected-session
    // sub-pages. The names are a FURBLE_SIM-only contract used by the page
    // matrix scenario, so adding a page cannot silently turn into "other" in
    // host coverage. Optional capability pages are looked up with find below
    // because their menu entries are not built when the capability is absent.
    const std::pair<const char *, const char *> pages[] = {
        {m_ConnectStr,           "connect"          },
        {m_ConnectedStr,         "connected"        },
        {m_ScanStr,              "scan"             },
        {m_DeleteStr,            "delete"           },
        {m_PowerOffStr,          "power_off"        },
        {m_IRStr,                "ir"               },
        {m_SettingsStr,          "settings"         },
        {m_RemoteShutter,        "shutter"          },
        {m_RemoteBulb,           "bulb"             },
        {m_BulbRunStr,           "bulb_run"         },
        {m_CamerasStr,           "cameras"          },
        {m_RemoteInterval,       "remote_timer"     },
        {m_RemoteGPSData,        "remote_gps"       },
        {m_RemoteDisconnect,     "remote_disconnect"},
        {m_IntervalometerStr,    "timer"            },
        {m_IntervalometerRunStr, "timer_run"        },
        {m_FeaturesStr,          "features"         },
        {m_SensorsStr,           "sensors"          },
        {m_GesturesStr,          "gestures"         },
        {m_DisplayStr,           "display"          },
        {m_TextSizeStr,          "text_size"        },
        {m_LegendStr,            "legend"           },
        {m_GPSStr,               "gps"              },
        {m_GPSDataStr,           "gps_data"         },
        {m_TimeStr,              "time"             },
        {m_GPSNMEAStr,           "nmea"             },
        {m_ThemeStr,             "theme"            },
        {m_GPSSatStr,            "gps_sats"         },
        {m_BluetoothStr,         "bluetooth"        },
        {m_TransmitPowerStr,     "tx_power"         },
        {m_AboutStr,             "about"            },
        {m_DiagnosticsStr,       "diagnostics"      },
        {m_DeviceInfoStr,        "device_info"      },
        {m_BatteryStr,           "battery"          },
        {m_PowerStateStr,        "power_state"      },
        {m_BLEStr,               "ble"              },
        {m_PowerStr,             "power"            },
        {m_FeedbackStr,          "feedback"         },
        {m_FeedbackEventsStr,    "feedback_events"  },
        {m_FeedbackVolumeStr,    "feedback_volume"  },
        {m_StorageStr,           "storage"          },
        {m_IRSettingsStr,        "infrared"         },
        {m_BulbDurationStr,      "bulb_duration"    },
        {m_GPSRateStr,           "gps_rate"         },
        {m_GPSSentencesStr,      "gps_sentences"    },
        {m_GPSConstellationStr,  "gps_constellation"},
        {m_GPSPowerStr,          "gps_power"        },
        {m_GPSAssistStr,         "gps_assist"       },
        {m_GPSHoldStr,           "gps_hold"         },
        {m_GPSBaudStr,           "gps_baud"         },
        {m_GPSPlatformStr,       "gps_platform"     },
        {m_IntervalCountStr,     "interval_count"   },
        {m_IntervalDelayStr,     "interval_delay"   },
        {m_IntervalShutterStr,   "interval_shutter" },
        {m_IntervalWaitStr,      "interval_wait"    },
        {m_LevelStr,             "level"            },
        {m_IMUDataStr,           "imu"              },
    };
    for (const auto &entry : pages) {
      const auto found = m_Menu.find(entry.first);
      if (found != m_Menu.end() && page == found->second.page) {
        return entry.second;
      }
    }
    return "other";
  }

  // State of the shared header back button. A page that leaves it "hidden" with
  // no other way out is a navigation dead end (task #34 class).
  if (query == "back") {
    lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
    if (back == nullptr) {
      return "none";
    }
    if (lv_obj_has_flag(back, LV_OBJ_FLAG_HIDDEN)) {
      return "hidden";
    }
    if (lv_obj_has_state(back, LV_STATE_DISABLED)) {
      return "disabled";
    }
    return "visible";
  }

  // Pairing modal presence for both camera and companion prompts. Keep this
  // generic query independent of which pairing path owns the visible dialog.
  if (query == "modal") {
    const bool cameraOpen = m_PairingDialog != nullptr && lv_obj_is_valid(m_PairingDialog);
    const bool companionOpen =
        m_CompanionPairingDialog != nullptr && lv_obj_is_valid(m_CompanionPairingDialog);
    const bool open = cameraOpen || companionOpen;
    return open ? "open" : "closed";
  }

  // Boot splash outcome. "shown" once the splash drew and advanced every stage
  // during boot; "off" when the toggle disabled it. Lets a scenario assert the
  // splash ran and then the main menu was reached.
  if (query == "boot_splash") {
    if (!BootScreen::wasShown()) {
      return "off";
    }
    return (BootScreen::stepsShown() >= 6) ? "shown" : "partial";
  }

  // Whether the companion pairing modal's Accept button is in the encoder group
  // and currently focused. This locks in the focus contract the modal relies on
  // (task #32 class). Note: in this LVGL build the msgbox footer buttons are
  // auto-added to the default group, so this alone does not go red against the
  // pre-fix code.
  if (query == "modal_focus") {
    if (m_CompanionPairingDialog == nullptr || !lv_obj_is_valid(m_CompanionPairingDialog)) {
      return "closed";
    }
    lv_obj_t *footer = lv_msgbox_get_footer(m_CompanionPairingDialog);
    lv_obj_t *accept = footer == nullptr ? nullptr : lv_obj_get_child(footer, 0);
    if (accept == nullptr) {
      return "no";
    }
    lv_group_t *group = activeInputGroup();
    const bool inGroup = lv_obj_get_group(accept) == group;
    const bool focused = lv_group_get_focused(group) == accept;
    return (inGroup && focused) ? "yes" : "no";
  }

  if (query == "modal_focus_control") {
    if (m_CompanionPairingDialog == nullptr || !lv_obj_is_valid(m_CompanionPairingDialog)) {
      return "closed";
    }
    lv_obj_t *footer = lv_msgbox_get_footer(m_CompanionPairingDialog);
    lv_obj_t *focused = lv_group_get_focused(activeInputGroup());
    if (footer != nullptr && focused == lv_obj_get_child(footer, 0)) {
      return "accept";
    }
    if (footer != nullptr && focused == lv_obj_get_child(footer, 1)) {
      return "reject";
    }
    return "other";
  }

  // The connect error box: "none" when nothing is up, otherwise its rendered
  // title as a single token ("already_saved", "pairing_lost",
  // "connect_failed"), so a scenario can tell a refused pairing from a failed
  // connect and from a camera that lost its pairing. Reading the label rather
  // than a flag is what proves the text actually reached the screen; the
  // scenario DSL takes one word per value, hence the lowercased token.
  if (query == "connect_error") {
    if (m_ConnectErrorDialog == nullptr || !lv_obj_is_valid(m_ConnectErrorDialog)) {
      return "none";
    }
    lv_obj_t *header = lv_msgbox_get_header(m_ConnectErrorDialog);
    if (header != nullptr) {
      for (uint32_t i = 0; i < lv_obj_get_child_count(header); i++) {
        lv_obj_t *child = lv_obj_get_child(header, i);
        if (!lv_obj_check_type(child, &lv_label_class)) {
          continue;
        }
        const char *text = lv_label_get_text(child);
        if (text == nullptr) {
          break;
        }
        std::string token(text);
        for (auto &c : token) {
          c = (c == ' ') ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return token;
      }
    }
    return "open";
  }

  // Number of live pairing message boxes on the top layer. A modal message box
  // built with lv_msgbox_create(nullptr) sits inside a backdrop that is a direct
  // child of the top layer. More than one means a re-entrancy stacked or
  // orphaned a dialog (task #32 class); the timer guard should keep this at one.
  if (query == "modal_count") {
    int count = 0;
    lv_obj_t *top = lv_layer_top();
    for (uint32_t i = 0; i < lv_obj_get_child_count(top); i++) {
      lv_obj_t *backdrop = lv_obj_get_child(top, i);
      for (uint32_t j = 0; j < lv_obj_get_child_count(backdrop); j++) {
        if (lv_obj_check_type(lv_obj_get_child(backdrop, j), &lv_msgbox_class)) {
          count++;
        }
      }
    }
    return std::to_string(count);
  }

  // Whether the encoder group currently has a valid focused object. After a
  // modal closes, a null or stale focus means the input group is trapped and no
  // button can be reached (task #32 class).
  if (query == "focus") {
    lv_obj_t *focused = lv_group_get_focused(activeInputGroup());
    if (focused == nullptr) {
      return "none";
    }
    if (!lv_obj_is_valid(focused)) {
      return "stale";
    }
    return "ok";
  }

  // Whether the focused object sits on the page that is currently displayed. A
  // "no" means the focus escaped the visible page and the encoder drives an
  // off-screen widget.
  if (query == "focus_on_page") {
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (focused == nullptr || !lv_obj_is_valid(focused)) {
      return "no";
    }
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    for (lv_obj_t *parent = focused; parent != nullptr; parent = lv_obj_get_parent(parent)) {
      if (parent == page) {
        return "yes";
      }
    }
    return "no";
  }

  // Whether the focused widget and its row label are fully visible within the
  // current page and every clipping ancestor. This keeps button navigation
  // assertions tied to the rendered focus target, including switch rows whose
  // label is a sibling of the focused widget.
  if (query == "focus_visible") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (page == nullptr || focused == nullptr || !lv_obj_is_valid(focused)) {
      return "no";
    }
    lv_obj_update_layout(page);
    lv_obj_t *label = simRowLabel(focused);
    if (label == nullptr || !lv_obj_is_valid(label)) {
      return "no";
    }

    const auto fullyVisibleInPage = [&](lv_obj_t *object) {
      lv_area_t clip;
      lv_obj_get_coords(page, &clip);
      bool reachedPage = false;
      for (lv_obj_t *ancestor = object; ancestor != nullptr;
           ancestor = lv_obj_get_parent(ancestor)) {
        if (!lv_obj_is_valid(ancestor) || lv_obj_has_flag(ancestor, LV_OBJ_FLAG_HIDDEN)) {
          return false;
        }
        if (ancestor != object && ancestor != page
            && !lv_obj_has_flag(ancestor, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) {
          lv_area_t area;
          lv_obj_get_coords(ancestor, &area);
          clip.x1 = std::max(clip.x1, area.x1);
          clip.y1 = std::max(clip.y1, area.y1);
          clip.x2 = std::min(clip.x2, area.x2);
          clip.y2 = std::min(clip.y2, area.y2);
        }
        if (ancestor == page) {
          reachedPage = true;
        }
      }
      if (!reachedPage) {
        return false;
      }
      lv_area_t objectArea;
      lv_obj_get_coords(object, &objectArea);
      return objectArea.x1 >= clip.x1 && objectArea.y1 >= clip.y1 && objectArea.x2 <= clip.x2
             && objectArea.y2 <= clip.y2;
    };
    return fullyVisibleInPage(focused) && fullyVisibleInPage(label) ? "yes" : "no";
  }

  // Text carried by the focused menu row. A camera list row renders the name
  // the vendor client derived, so a scenario can assert the rendered name
  // rather than trusting the model behind it. Spaces are reported as
  // underscores because the scenario DSL is whitespace separated and an
  // expected value is a single token, the same reason reconnect_count reports
  // "i/n" instead of the formatted title.
  if (query == "row_text") {
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (focused == nullptr || !lv_obj_is_valid(focused)) {
      return "none";
    }
    const char *text = nullptr;
    // A multi-connect row is a checkbox and carries its own text.
    if (lv_obj_check_type(focused, &lv_checkbox_class)) {
      text = lv_checkbox_get_text(focused);
    } else {
      lv_obj_t *label = simRowLabel(focused);
      if (label != nullptr) {
        text = lv_label_get_text(label);
      }
    }
    if (text == nullptr) {
      return "none";
    }
    std::string reported(text);
    for (char &character : reported) {
      if (std::isspace(static_cast<unsigned char>(character))) {
        character = '_';
      }
    }
    return reported.empty() ? std::string("none") : reported;
  }

  // Checked state of the focused multi-connect row. "none" means the focused
  // object is not a checkbox, which lets a scenario prove it really walked the
  // per-camera rows rather than a label or the Connect button.
  if (query == "row_checked") {
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (focused == nullptr || !lv_obj_is_valid(focused)
        || !lv_obj_check_type(focused, &lv_checkbox_class)) {
      return "none";
    }
    return lv_obj_has_state(focused, LV_STATE_CHECKED) ? "yes" : "no";
  }

  // Number of cameras selected on the multi-connect page. The Connect button
  // renders the same count; this integer form avoids asserting a label whose
  // spaces the scenario DSL would rewrite as underscores.
  if (query == "connect_count") {
    size_t selected = 0;
    for (size_t n = 0; n < CameraList::size(); n++) {
      if (CameraList::get(n)->isActive()) {
        selected++;
      }
    }
    return std::to_string(selected);
  }

  // Whether the focused menu row is running LVGL's scroll animation. A label in
  // LV_LABEL_LONG_SCROLL_CIRCULAR whose text is wider than the row scrolls
  // forever and invalidates the row on every frame, which is the redraw trap
  // the project guide names. Camera rows wrap instead, and a scenario asserts
  // that here rather than assuming a composed name fits.
  if (query == "row_scrolling") {
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (focused == nullptr || !lv_obj_is_valid(focused)) {
      return "none";
    }
    lv_obj_t *label = simRowLabel(focused);
    if (label == nullptr) {
      return "none";
    }
    return (lv_anim_get(label, nullptr) != nullptr) ? "yes" : "no";
  }

  // Is anything on the top layer unreadable: drawn outside the display, drawn
  // outside the box that clips it, or scrolled out of view?
  //
  // This exists because nothing else could see a clipped modal. `overflow`
  // below measures the current menu page's scroll extent, and a message box
  // lives on the top layer, outside any page. `connect_error` reads the title
  // label out of the widget tree, which proves the widget exists with the right
  // text and says nothing about where it was drawn. So three certified
  // scenarios passed while the instruction was cut off at both edges.
  //
  // Three shapes are reported, and the third is the one the first version of
  // this query missed. A descendant whose box leaves the display is the
  // LV_SIZE_CONTENT modal that started this. A descendant drawn outside its
  // parent's content box is the same failure one level down. And a scrollable
  // with a non-zero scroll extent is text that exists, fits its own label, and
  // is simply not on the panel: the 80x160 "Connect failed" box ended at the
  // last row of the display with six pixels of its instruction below the clip
  // box, and a size-only comparison called that fine.
  //
  // Position is compared, never size. Two stacked labels can each be smaller
  // than the room their parent has and still not fit together.
  if (query == "modal_overflow") {
    lv_obj_t *top = lv_layer_top();
    if (top == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(top);

    const int32_t width = lv_display_get_horizontal_resolution(m_Display);
    const int32_t height = lv_display_get_vertical_resolution(m_Display);

    // Iterative walk, so a deep widget tree cannot recurse the UI task's stack.
    std::vector<lv_obj_t *> pending;
    for (uint32_t i = 0; i < lv_obj_get_child_count(top); i++) {
      lv_obj_t *child = lv_obj_get_child(top, i);
      if ((child != nullptr) && lv_obj_is_valid(child)
          && !lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) {
        pending.push_back(child);
      }
    }

    // Nothing on the top layer is not the same answer as "measured and clean".
    // A scenario that forgets to raise its modal must not read a pass here.
    if (pending.empty()) {
      return "none";
    }

    while (!pending.empty()) {
      lv_obj_t *obj = pending.back();
      pending.pop_back();
      if (obj == nullptr || !lv_obj_is_valid(obj)) {
        continue;
      }
      if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        continue;
      }

      lv_area_t area;
      lv_obj_get_coords(obj, &area);
      if (area.x1 < 0 || area.y1 < 0 || area.x2 > (width - 1) || area.y2 > (height - 1)) {
        return "yes";
      }

      lv_obj_t *parent = lv_obj_get_parent(obj);
      if ((parent != nullptr) && (parent != top)) {
        // The parent's content box is what actually clips the glyphs.
        lv_area_t clip;
        lv_obj_get_content_coords(parent, &clip);
        if (area.x1 < clip.x1 || area.y1 < clip.y1 || area.x2 > clip.x2 || area.y2 > clip.y2) {
          return "yes";
        }
      }

      // Scrolled out of view is hidden just the same, and it is the shape the
      // fit pass produces when it runs out of room.
      if (lv_obj_has_flag(obj, LV_OBJ_FLAG_SCROLLABLE)) {
        if (lv_obj_get_scroll_bottom(obj) > 0 || lv_obj_get_scroll_top(obj) > 0
            || lv_obj_get_scroll_left(obj) > 0 || lv_obj_get_scroll_right(obj) > 0) {
          return "yes";
        }
      }

      for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        pending.push_back(lv_obj_get_child(obj, i));
      }
    }

    return "no";
  }

  // Report whether the current page's content is taller than its viewport, i.e.
  // it needs scrolling. Combined with a screenshot this flags layout overflow
  // on the narrow panels.
  if (query == "overflow") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(page);
    // Scrollable content that extends above or below the viewport means the
    // page does not fit and must be scrolled. On the narrow panels this flags
    // pages that overflow the display.
    const int32_t below = lv_obj_get_scroll_bottom(page);
    const int32_t above = lv_obj_get_scroll_top(page);
    return (below > 0 || above > 0) ? "yes" : "no";
  }

  // Which navigation layout the running build rendered. A board with a touch
  // panel gets the touch grid; a board without one gets the physical-button
  // layout with the floating indicators and the reserved navbar band. The
  // shipped Stick boards always report "buttons" on hardware, so a scenario
  // that means to measure their layout asserts this first and fails loudly if
  // the run silently fell back to the touch grid.
  // Which set of legends the three buttons are showing. "menu" is previous,
  // select and next; "shutter" is back, shutter and centre focus, which is what
  // the Remote page shows on the device. The two simulator entries into that
  // page disagreed on it, so the page was measured in a state the device never
  // renders.
  if (query == "control_mode") {
    switch (m_ControlMode) {
      case ControlMode::SHUTTER:
        return "shutter";
      case ControlMode::PRESET:
        return "preset";
      default:
        return "menu";
    }
  }

  if (query == "legend_visible") {
    if (m_Left == nullptr || m_OK == nullptr || m_Right == nullptr) {
      return "unknown";
    }
    const auto isRendered = [](lv_obj_t *indicator) {
      for (lv_obj_t *object = indicator; object != nullptr; object = lv_obj_get_parent(object)) {
        if (lv_obj_has_flag(object, LV_OBJ_FLAG_HIDDEN)
            || lv_obj_get_style_opa(object, LV_PART_MAIN) == LV_OPA_TRANSP) {
          return false;
        }
      }
      return true;
    };
    const unsigned visible =
        static_cast<unsigned>(isRendered(m_Left)) + static_cast<unsigned>(isRendered(m_OK))
        + static_cast<unsigned>(isRendered(m_Right))
        + static_cast<unsigned>(m_ShutterLockIcon != nullptr && isRendered(m_ShutterLockIcon))
        + static_cast<unsigned>(m_ShutterLegendLine != nullptr && isRendered(m_ShutterLegendLine));
    return visible != 0 ? "yes" : "no";
  }

  if (query == "legend_visible_count") {
    const auto isRendered = [](lv_obj_t *indicator) {
      for (lv_obj_t *object = indicator; object != nullptr; object = lv_obj_get_parent(object)) {
        if (lv_obj_has_flag(object, LV_OBJ_FLAG_HIDDEN)
            || lv_obj_get_style_opa(object, LV_PART_MAIN) == LV_OPA_TRANSP) {
          return false;
        }
      }
      return true;
    };
    if (m_Left == nullptr || m_OK == nullptr || m_Right == nullptr) {
      return "unknown";
    }
    return std::to_string(static_cast<unsigned>(isRendered(m_Left))
                          + static_cast<unsigned>(isRendered(m_OK))
                          + static_cast<unsigned>(isRendered(m_Right)));
  }

  if (query == "nav_layout") {
    return M5.Touch.isEnabled() ? "touch" : "buttons";
  }

  // Whether any visible label or icon on the current page sits under a floating
  // navigation indicator. The Left and OK indicators occupy the reserved navbar
  // band, but the Right indicator floats over the content area, so a wide
  // centred row can render beneath it. "clear" means nothing intersects,
  // "overlap" means at least one widget does, and "n/a" means this build has no
  // floating indicators. "indicator_overlaps" reports the count for diagnosis.
  // Pairs of content widgets drawn over each other, and labels that cannot draw
  // all of their own text. Both must read 0: a widget drawn through another and
  // a name that has lost characters are equally unreadable, and neither is
  // visible to a fit or a scroll query.
  if (query == "label_overlaps") {
    return std::to_string(countLabelOverlaps());
  }

  if (query == "focus_overlaps") {
    return std::to_string(countFocusOverlaps());
  }

  if (query == "cut_labels") {
    return std::to_string(countCutLabels());
  }

  // The spin rows prefer a setting name and value on one line, then wrap rather
  // than lose either on a narrow panel. "clipped_values" is how many values are
  // drawn outside the row that holds them and must always read 0: a value that
  // loses a digit or its unit reads as a different setting.
  // "min_name_chars" is the fewest characters any name on the page still shows
  // in full, and "cut_names" how many lost any. A page with no spin row reports
  // 0 and "n/a".
  if (query == "clipped_values" || query == "min_name_chars" || query == "cut_names") {
    const auto measured = measureSpinRows();
    if (query == "clipped_values") {
      return std::to_string(measured.clippedValues);
    }
    if (query == "cut_names") {
      return std::to_string(measured.cutNames);
    }
    return (measured.minNameChars == UINT32_MAX) ? "n/a" : std::to_string(measured.minNameChars);
  }

  if (query == "indicator_clearance" || query == "indicator_overlaps") {
    const uint32_t overlaps = countIndicatorOverlaps();
    if (query == "indicator_overlaps") {
      return std::to_string(overlaps);
    }
    if (M5.Touch.isEnabled() || (m_Left == nullptr && m_OK == nullptr && m_Right == nullptr)) {
      return "n/a";
    }
    return (overlaps > 0) ? "overlap" : "clear";
  }

  // The floating right legend's vertical band in display coordinates, and the
  // widths of the current page's visible direct non-floating children. The
  // reservation is scoped to that band, so a scenario can prove a row above it
  // keeps the full page width instead of accepting the wrap the old page-wide
  // reserve caused. `legend_band` reads the live legend box, not the cached copy
  // the production layout uses.
  if (query == "legend_band") {
    if (!hasFloatingLegendBand() || (m_Right == nullptr) || !lv_obj_is_valid(m_Right)) {
      return "none";
    }
    lv_obj_update_layout(m_Right);
    lv_area_t area;
    lv_obj_get_coords(m_Right, &area);
    return std::to_string(area.y1) + "-" + std::to_string(area.y2);
  }

  if ((query == "legend_band_rows") || (query == "legend_band_outside_narrowed")
      || (query == "legend_band_fit")) {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    const int32_t indicator = floatingIndicatorReserve();
    const int32_t reserve = indicator > 0 ? indicator + LEGEND_GAP : 0;
    if ((page == nullptr) || (reserve <= 0) || (m_LegendBandBottom < m_LegendBandTop)) {
      return (query == "legend_band_fit") ? "none" : "0";
    }
    lv_obj_update_layout(page);
    const int32_t fullWidth = lv_obj_get_content_width(page);
    unsigned inBand = 0;
    unsigned outsideNarrowed = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(page); i++) {
      lv_obj_t *row = lv_obj_get_child(page, i);
      if ((row == nullptr) || !lv_obj_is_valid(row) || lv_obj_has_flag(row, LV_OBJ_FLAG_FLOATING)
          || lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN)) {
        continue;
      }
      const bool banded = rowIntersectsLegendBand(row);
      if (banded) {
        inBand++;
      }
      const int32_t expected = banded ? (fullWidth - reserve) : fullWidth;
      if (lv_obj_get_width(row) != expected) {
        if (query == "legend_band_fit") {
          return "bad";
        }
        if (!banded) {
          outsideNarrowed++;
        }
      }
    }
    if (query == "legend_band_fit") {
      return "ok";
    }
    if (query == "legend_band_rows") {
      return std::to_string(inBand);
    }
    return std::to_string(outsideNarrowed);
  }

  if (query == "page_row_widths") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(page);
    std::string widths;
    for (uint32_t i = 0; i < lv_obj_get_child_count(page); i++) {
      lv_obj_t *row = lv_obj_get_child(page, i);
      if ((row == nullptr) || !lv_obj_is_valid(row) || lv_obj_has_flag(row, LV_OBJ_FLAG_FLOATING)
          || lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN)) {
        continue;
      }
      if (!widths.empty()) {
        widths += ',';
      }
      lv_area_t area;
      lv_obj_get_coords(row, &area);
      widths += std::to_string(area.y1) + "-" + std::to_string(area.y2) + ":"
                + std::to_string(lv_obj_get_width(row));
    }
    return widths.empty() ? "none" : widths;
  }

  // Pixels of content still below the current viewport, so a scroll scenario can
  // assert it reached the last row (0) after driving "scroll bottom" or a run of
  // "scroll next" steps. Clamped at 0 so a fully scrolled page never reads
  // negative.
  if (query == "scroll_bottom") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(page);
    const int32_t below = lv_obj_get_scroll_bottom(page);
    return std::to_string(below > 0 ? below : 0);
  }

  // Pixels of content scrolled above the current viewport, so a scenario can
  // assert "scroll top" returned the page to its first row (0).
  if (query == "scroll_top") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "unknown";
    }
    lv_obj_update_layout(page);
    const int32_t above = lv_obj_get_scroll_top(page);
    return std::to_string(above > 0 ? above : 0);
  }

  // Time zone observability. These read the production Timezone state, not the
  // roller text, so a scenario can prove the GPS-derived selection too.
  if ((query == "timezone") || (query == "timezone_selection") || (query == "timezone_source")
      || (query == "timezone_derived")) {
    if (query == "timezone") {
      return Timezone::name(Timezone::current());
    }
    if (query == "timezone_selection") {
      return Timezone::selection() == Timezone::Id::AUTO ? "auto"
                                                         : Timezone::name(Timezone::selection());
    }
    if (query == "timezone_source") {
      return timezoneSourceName(Timezone::source());
    }
    return Timezone::name(Timezone::derived());
  }

  // Report the Text size roller's current selection so scenarios can assert the
  // saved TEXT_SIZE setting was loaded and reflected in the widget on boot.
  // "text_size" reports the roller selection; "text_size_options" reports how
  // many sizes the roller offers, so a scenario can assert the small board drops
  // Large from the list.
  if (query == "text_size" || query == "text_size_options") {
    const auto entry = m_Menu.find(m_TextSizeStr);
    if (entry == m_Menu.end() || entry->second.page == nullptr) {
      return "unknown";
    }
    std::function<lv_obj_t *(lv_obj_t *)> findRoller = [&](lv_obj_t *obj) -> lv_obj_t * {
      if (lv_obj_check_type(obj, &lv_roller_class)) {
        return obj;
      }
      for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        if (lv_obj_t *found = findRoller(lv_obj_get_child(obj, i))) {
          return found;
        }
      }
      return nullptr;
    };
    lv_obj_t *roller = findRoller(entry->second.page);
    if (roller == nullptr) {
      return "unknown";
    }
    if (query == "text_size_options") {
      // The true option count, not the inflated string an infinite-mode roller
      // repeats internally to fake the wrap-around.
      return std::to_string(lv_roller_get_option_count(roller));
    }
    return std::to_string(lv_roller_get_selected(roller));
  }

  // Report the intervalometer run state so scenarios can assert a clean reset
  // after Stop.
  if (query == "interval_state") {
    return intervalStateName(m_Intervalometer.m_State);
  }
  if (query == "interval_remaining") {
    return std::to_string(m_IntervalometerRemaining.load());
  }

  // The bulb countdown is read from the label rendered by the real refresh
  // timer. This keeps the assertion tied to the visible UI rather than a test
  // copy of the timer deadline.
  if (query == "bulb_remaining") {
    if (m_Bulb.m_RemainingLabel == nullptr) {
      return "unknown";
    }
    const char *text = lv_label_get_text(m_Bulb.m_RemainingLabel);
    return text == nullptr ? std::string("unknown") : std::string(text);
  }

  if (query == "bulb_state") {
    return bulbStateName(m_Bulb.m_State);
  }

  // This is the same shutter lock used by the Remote page. The camera press
  // and release counters below prove the BLE commands, while this query proves
  // the UI held the lock throughout the exposure.
  if (query == "shutter_held") {
    return m_ShutterLock ? "yes" : "no";
  }

  // The interval timer writes the fired count into the displayed count label
  // as NNN/total. Return only NNN so the scenario can assert the real rendered
  // count without adding a second counter to the production timer.
  if (query == "interval_count_fired") {
    if (m_Intervalometer.m_CountLabel == nullptr) {
      return "0";
    }
    const char *text = lv_label_get_text(m_Intervalometer.m_CountLabel);
    if (text == nullptr) {
      return "0";
    }
    return std::to_string(std::strtoul(text, nullptr, 10));
  }

  // Read the rendered GPS Data page labels so scenarios can assert the speed
  // line and the five decimal place coordinates. The values come from the
  // actual label text, so a precision or missing line regression fails here.
  // Speed is returned without its "km/h" unit and coordinates without the
  // degree sign, keeping each result a single whitespace free token.
  if (query == "gps_speed" || query == "gps_lat" || query == "gps_lon"
      || query == "gps_satellites") {
    lv_obj_t *page = m_Menu.at(m_GPSDataStr).page;
    std::string speed, lat, lon, satellites;
    int coordinates = 0;
    for (uint32_t i = 0; page != nullptr && i < lv_obj_get_child_count(page); i++) {
      lv_obj_t *child = lv_obj_get_child(page, i);
      if (!lv_obj_check_type(child, &lv_label_class)) {
        continue;
      }
      const std::string text = lv_label_get_text(child);
      const size_t degree = text.find("°");
      if (text.find("km/h") != std::string::npos) {
        speed = text.substr(0, text.find(' '));
      } else if (text.find(" satellites") != std::string::npos) {
        satellites = text.substr(0, text.find(' '));
      } else if (degree != std::string::npos) {
        (coordinates++ == 0 ? lat : lon) = text.substr(0, degree);
      }
    }
    if (query == "gps_speed") {
      return speed;
    }
    if (query == "gps_satellites") {
      return satellites;
    }
    return query == "gps_lat" ? lat : lon;
  }

  // Is the Extrapolate switch reachable? It is greyed out until fix hold is set,
  // because it has nothing to project without a held fix, and a control that is
  // enabled when it cannot do anything is worse than one that is missing.
  if (query == "gps_extrap_enabled") {
    if ((m_Status.gpsExtrapolate == nullptr) || !lv_obj_is_valid(m_Status.gpsExtrapolate)) {
      return "none";
    }
    return lv_obj_has_state(m_Status.gpsExtrapolate, LV_STATE_DISABLED) ? "no" : "yes";
  }

  // Read the rendered fix hold row. "hidden" is the state a default build
  // must report: the row only means something once fix hold is armed, so a
  // regression that renders it unconditionally fails the defaults-off scenario
  // rather than quietly changing the page for every user.
  if (query == "gps_fix_state" || query == "gps_hold_remaining") {
    if ((m_GPSData.fix == nullptr) || !lv_obj_is_valid(m_GPSData.fix)) {
      return "none";
    }
    if (lv_obj_has_flag(m_GPSData.fix, LV_OBJ_FLAG_HIDDEN)) {
      return query == "gps_fix_state" ? "hidden" : "none";
    }
    const char *text = lv_label_get_text(m_GPSData.fix);
    if (text == nullptr) {
      return "none";
    }
    const std::string line = text;
    if (query == "gps_hold_remaining") {
      // "fix: held, 27s left" reports 27. Any other state has no remaining
      // time, so it reports "none" rather than a zero a scenario could misread.
      const size_t comma = line.find(", ");
      const size_t s = line.find("s left");
      if ((comma == std::string::npos) || (s == std::string::npos) || (s < comma)) {
        return "none";
      }
      return line.substr(comma + 2, s - comma - 2);
    }
    if (line.rfind("fix: live", 0) == 0) {
      return "live";
    }
    if (line.rfind("fix: held", 0) == 0) {
      return "held";
    }
    if (line.rfind("fix: searching", 0) == 0) {
      return "searching";
    }
    return "other";
  }

  // Read the rendered GPS Data page receiver detail rows. Each query returns one
  // whitespace free field taken from the real label text, so a missing row or a
  // format regression fails the assertion rather than passing silently. The rows
  // are "<source> nmea <age>" and "<cycle state>[ x<retries>]". The source is
  // the four character GPS::sourceShortName() form, not GPS::sourceName().
  if (query == "gps_source" || query == "gps_link_age" || query == "gps_cycle"
      || query == "gps_retries") {
    // Split one label into its space separated fields. An absent label reports
    // "none" so a scenario cannot mistake a missing row for a matching value.
    auto field = [](lv_obj_t *label, size_t index) -> std::string {
      if (label == nullptr || !lv_obj_is_valid(label)) {
        return "none";
      }
      const char *text = lv_label_get_text(label);
      if (text == nullptr) {
        return "none";
      }
      const std::string line = text;
      size_t start = 0;
      for (size_t i = 0;; i++) {
        start = line.find_first_not_of(' ', start);
        if (start == std::string::npos) {
          return "none";
        }
        const size_t end = line.find(' ', start);
        if (i == index) {
          return line.substr(start, end == std::string::npos ? end : end - start);
        }
        start = end;
      }
    };

    if (query == "gps_source") {
      return field(m_GPSData.source, 0);
    }
    if (query == "gps_link_age") {
      // the age token exactly as rendered, unit and all: "3s", "17m", the
      // saturating "99m+", or "n/a" before the first sentence. A scenario
      // asserts the rendered string, so a unit or clamp regression fails here.
      // It still parses as a leading integer, so assert_min and assert_max work
      // within one unit.
      return field(m_GPSData.source, 2);
    }
    if (query == "gps_cycle") {
      return field(m_GPSData.cycle, 0);
    }
    // the retry count is only rendered while degraded, so a present row without
    // one reports 0. An absent or dead row still reports "none", so a scenario
    // cannot read a missing page row as a healthy zero.
    if (m_GPSData.cycle == nullptr || !lv_obj_is_valid(m_GPSData.cycle)) {
      return "none";
    }
    const std::string retries = field(m_GPSData.cycle, 1);
    return retries.rfind('x', 0) == 0 ? retries.substr(1) : "0";
  }

  // Report the receiver's current fix status for the GPS Data page. The page
  // renders the individual fix fields, while this sim-only query exposes the
  // same source decision used by GPS::update() without changing the page.
  if (query == "gps_fix") {
    return GPS::getInstance().getSource() == GPS::SOURCE_NONE ? "no" : "yes";
  }

  // Count how many widgets in the focused item's subtree currently render a
  // focus outline. Menu rows set LV_OBJ_FLAG_STATE_TRICKLE, so a focused row
  // propagates LV_STATE_FOCUSED to its child icon and label. If the outline
  // style is attached to those children they each draw their own ring, so an
  // icon menu row would report three. The selected item must show a single ring
  // around the whole item, so this is exactly one.
  if (query == "focus_outline_count") {
    lv_obj_t *focused = lv_group_get_focused(m_Group);
    if (focused == nullptr || !lv_obj_is_valid(focused)) {
      return "none";
    }
    std::function<int(lv_obj_t *)> countOutlined = [&](lv_obj_t *obj) -> int {
      int count = lv_obj_get_style_outline_width(obj, LV_PART_MAIN) > 0 ? 1 : 0;
      for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        count += countOutlined(lv_obj_get_child(obj, i));
      }
      return count;
    };
    return std::to_string(countOutlined(focused));
  }

  // Effective focus outline width of the Remote page shutter lock, in its
  // current state. Pair with the focus-lock action to confirm the lock shows no
  // focus ring: the button is the only focusable control on the page, so the
  // ring was pure noise.
  if (query == "lock_outline") {
    if (m_ShutterLockIcon == nullptr || !lv_obj_is_valid(m_ShutterLockIcon)) {
      return "none";
    }
    return std::to_string(lv_obj_get_style_outline_width(m_ShutterLockIcon, LV_PART_MAIN));
  }

  // Is a mid-session link loss surfaced ANYWHERE on the page the user is looking
  // at right now? "yes" when the shared status-row reconnecting icon is showing,
  // or, on the full-screen Remote shutter page, when its dedicated banner is up.
  // This is the per-page coverage guard for the connection-state sweep: every
  // page reachable during a connected session must answer "yes" while a target
  // is down and "no" once it is back, so a drop is never silently swallowed on
  // the page in front of the user (the class of bug that left the shutter page
  // blank before PR #154).
  if (query == "link_alert") {
    const bool headerIcon = m_Status.reconnectingIcon != nullptr
                            && !lv_obj_has_flag(m_Status.reconnectingIcon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    const bool onShutter = (page == m_Menu.at(m_RemoteShutter).page);
    const bool banner = onShutter && m_RemoteReconnect != nullptr
                        && !lv_obj_has_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);
    return (headerIcon || banner) ? "yes" : "no";
  }

  // Whether the CURRENT page carries a dedicated in-page reconnect banner that is
  // showing. A full-screen page that hides the status row (the Remote shutter and
  // bulb pages) cannot rely on the shared header icon, so it needs its own banner
  // overlaid on the page. Reports:
  //   "none"  the page is not a full-screen remote page, so the header row serves
  //   "yes"   a dedicated banner is showing on this full-screen page
  //   "no"    this full-screen page has no dedicated banner showing
  // The shutter page got its banner in PR #154; the full-screen Bulb and Bulb-run
  // pages still have none, so the sweep marks their "yes" expectation WILL_FAIL
  // until a bulb-page reconnect banner lands.
  if (query == "page_banner") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    const bool onShutter = (page == m_Menu.at(m_RemoteShutter).page);
    const bool onBulb =
        (page == m_Menu.at(m_RemoteBulb).page) || (page == m_Menu.at(m_BulbRunStr).page);
    if (!onShutter && !onBulb) {
      return "none";
    }
    if (onShutter) {
      const bool shown =
          m_RemoteReconnect != nullptr && !lv_obj_has_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);
      return shown ? "yes" : "no";
    }
    // Bulb and Bulb-run have no dedicated banner object yet.
    return "no";
  }

  // Recolor state of the shared status-row Bluetooth icon that marks a mid-session
  // reconnect. Reports "hidden" when it is not showing, "red" when it is showing
  // recolored red (the on-screen "the link is down" cue), and "plain" when it is
  // showing in the default icon tint. The reconnect icon appears on a drop but is
  // not yet recolored red in the status row (only the shutter-page banner is), so
  // the status-bar matrix marks the "red" expectation WILL_FAIL until the red-BT
  // fix lands.
  if (query == "bt_icon") {
    lv_obj_t *icon = m_Status.reconnectingIcon;
    if (icon == nullptr || lv_obj_has_flag(icon, LV_OBJ_FLAG_HIDDEN)) {
      return "hidden";
    }
    const lv_color_t recolor = lv_obj_get_style_image_recolor(icon, LV_PART_MAIN);
    const lv_opa_t opa = lv_obj_get_style_image_recolor_opa(icon, LV_PART_MAIN);
    const lv_color_t red = lv_palette_main(LV_PALETTE_RED);
    return (opa >= LV_OPA_50 && lv_color_eq(recolor, red)) ? "red" : "plain";
  }

  // Header battery icon x position, for the status-bar layout-stability matrix.
  //   "battery_x"      the icon's current x within the header, absolute
  //   "battery_drift"  x minus the anchor captured on the FIRST battery_drift
  //                    read, so a scenario asserts 0 at its baseline state and
  //                    then 0 again across every connection and GPS state
  // The header row is end aligned, so the battery holds the right edge while
  // the icons fit. On 80x160 the shown title plus three icons still needs 2 px
  // more than the row, so those states stay board-varies xasserts. The
  // anchor is a function-local static: one sim process runs one scenario, so it
  // is established once per run and is FURBLE_SIM only.
  if (query == "battery_x" || query == "battery_drift") {
    if (m_Status.batteryIcon == nullptr) {
      return "none";
    }
    lv_obj_update_layout(m_Header);
    const int32_t x = lv_obj_get_x(m_Status.batteryIcon);
    if (query == "battery_x") {
      return std::to_string(x);
    }
    static int32_t anchor = INT32_MIN;
    if (anchor == INT32_MIN) {
      anchor = x;
    }
    return std::to_string(x - anchor);
  }

  // Spirit level bubble geometry, driven by the shared IMU injection action.
  // The circle bubble carries roll on X and pitch on Y, the side tube carries
  // roll only. A scenario asserts a small tilt produces a visible offset, so a
  // regression to the coarse sensitivity fails here.
  if (query == "level_bubble_x") {
    return std::to_string(m_Level.bubbleX);
  }
  if (query == "level_bubble_y") {
    return std::to_string(m_Level.bubbleY);
  }
  // Actual child coordinates verify that the widget remains centered and that
  // bubbleX/bubbleY are alignment offsets, not absolute top-left positions.
  if (query == "level_bubble_actual_x") {
    return m_Level.bubble != nullptr ? std::to_string(lv_obj_get_x(m_Level.bubble)) : "none";
  }
  if (query == "level_bubble_actual_y") {
    return m_Level.bubble != nullptr ? std::to_string(lv_obj_get_y(m_Level.bubble)) : "none";
  }
  if (query == "level_side_x") {
    return std::to_string(m_Level.sideBubbleX);
  }
  if (query == "level_side_actual_x") {
    return m_Level.sideBubble != nullptr ? std::to_string(lv_obj_get_x(m_Level.sideBubble))
                                         : "none";
  }
  if (query == "level_root_width") {
    return m_Level.root != nullptr ? std::to_string(lv_obj_get_width(m_Level.root)) : "none";
  }
  if (query == "level_root_height") {
    return m_Level.root != nullptr ? std::to_string(lv_obj_get_height(m_Level.root)) : "none";
  }
  if (query == "level_side_on_screen") {
    if (m_Level.sideBubble == nullptr || lv_obj_has_flag(m_Level.sideTube, LV_OBJ_FLAG_HIDDEN)) {
      return "no";
    }
    lv_area_t bubbleArea;
    lv_obj_get_coords(m_Level.sideBubble, &bubbleArea);
    lv_display_t *display = lv_display_get_default();
    if (display == nullptr) {
      return "no";
    }
    const int32_t width = lv_display_get_horizontal_resolution(display);
    const int32_t height = lv_display_get_vertical_resolution(display);
    return (bubbleArea.x1 >= 0 && bubbleArea.y1 >= 0 && bubbleArea.x2 < width
            && bubbleArea.y2 < height)
               ? "yes"
               : "no";
  }
  if (query == "level_has_side") {
    return m_Level.sideTube != nullptr ? "yes" : "no";
  }
  // Whether the circle bullseye is currently shown. It is the flat portrait
  // readout and hides when the page flips to a side orientation.
  if (query == "level_bubble_visible") {
    return (m_Level.surface != nullptr && !lv_obj_has_flag(m_Level.surface, LV_OBJ_FLAG_HIDDEN))
               ? "yes"
               : "no";
  }
  // Whether the fixed centre target ring is shown. It rides with the bullseye,
  // so it is only visible in the flat portrait view.
  if (query == "level_target_visible") {
    return (m_Level.target != nullptr && !lv_obj_has_flag(m_Level.target, LV_OBJ_FLAG_HIDDEN)
            && m_Level.surface != nullptr && !lv_obj_has_flag(m_Level.surface, LV_OBJ_FLAG_HIDDEN))
               ? "yes"
               : "no";
  }
  // Whether the side tube is currently shown. It only appears when the page is
  // flipped onto its side, so this reflects the auto-rotate state.
  if (query == "level_side_visible") {
    return (m_Level.sideTube != nullptr && !lv_obj_has_flag(m_Level.sideTube, LV_OBJ_FLAG_HIDDEN))
               ? "yes"
               : "no";
  }
  // Active LVGL rotation for the level page in degrees, one of 0, 90 or 270.
  if (query == "level_rotation") {
    return std::to_string(m_Level.rotation);
  }
  // Bullseye content diameter in pixels. Lets a scenario assert the circle is a
  // usable size and sits inside the panel.
  if (query == "level_diameter") {
    return std::to_string(m_Level.surface != nullptr ? lv_obj_get_content_width(m_Level.surface)
                                                     : 0);
  }
  // Absolute top edge of the bullseye. A positive value below the menu header
  // proves the circle is not jammed under the header bar.
  if (query == "level_surface_top") {
    if (m_Level.surface == nullptr) {
      return "0";
    }
    lv_area_t coords;
    lv_obj_get_coords(m_Level.surface, &coords);
    return std::to_string(coords.y1);
  }

  // Whether the encoder focus is on the header back button. A label-only page
  // that leaves focus elsewhere traps the short-press select, so this is the
  // teeth for the diagnostics back-navigation fix.
  if (query == "back_focused") {
    lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
    return (back != nullptr && lv_group_get_focused(m_Group) == back) ? "yes" : "no";
  }

  // Count the shown (not LV_OBJ_FLAG_HIDDEN) objects in the current main page
  // subtree. A page that failed to build reads 0, so a scenario asserts the
  // page actually rendered widgets rather than only checking the page name.
  if (query == "visible_objects") {
    lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
    if (page == nullptr) {
      return "0";
    }
    std::function<int(lv_obj_t *)> countShown = [&](lv_obj_t *obj) -> int {
      if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return 0;
      }
      int count = 1;
      for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        count += countShown(lv_obj_get_child(obj, i));
      }
      return count;
    };
    return std::to_string(countShown(page));
  }

  // Report the optional IMU entry visibility. This uses the same runtime gate
  // as the firmware pages, while the host seam supplies the sensor presence.
  // It lets a scenario prove a disabled sensor is not merely an unreadable
  // page that direct navigation can still reach.
  if (query == "imu_button_visible" || query == "level_button_visible") {
    const char *name = query == "imu_button_visible" ? m_IMUDataStr : m_LevelStr;
    const auto entry = m_Menu.find(name);
    if (entry == m_Menu.end() || entry->second.button == nullptr) {
      return "no";
    }
    return lv_obj_has_flag(entry->second.button, LV_OBJ_FLAG_HIDDEN) ? "no" : "yes";
  }

  // The Settings > GPS motion-adaptive row carries two gates: it hides with the
  // rest of the GPS rows when the receiver is off, and it is disabled when the
  // IMU is off. Reporting the row directly lets a scenario prove both gates on
  // every panel without counting focus steps down a list whose length varies.
  if (query == "gps_motion_row") {
    const auto entry = g_simSettingSwitches.find(static_cast<int>(Settings::GPS_MOTION));
    if ((entry == g_simSettingSwitches.end()) || (entry->second == nullptr)) {
      return "absent";
    }
    lv_obj_t *sw = entry->second;
    lv_obj_t *row = lv_obj_get_parent(sw);
    if ((row != nullptr) && lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN)) {
      return "hidden";
    }
    return lv_obj_has_state(sw, LV_STATE_DISABLED) ? "disabled" : "enabled";
  }

  // The main menu Level entry sits outside m_Menu, so it gets its own probe.
  // Scenarios use it to prove the standalone tool entry follows the IMU gate.
  if (query == "level_main_button_visible") {
    if (m_LevelMainButton == nullptr) {
      return "no";
    }
    return lv_obj_has_flag(m_LevelMainButton, LV_OBJ_FLAG_HIDDEN) ? "no" : "yes";
  }

  if (query == "gesture_timer") {
    return m_GestureTimer != nullptr ? "yes" : "no";
  }

  if (query == "gesture_period_ms") {
    return m_GestureTimer == nullptr ? "0" : std::to_string(GESTURE_POLL_MS);
  }

  // Gestures accepted by handleGesture(), which is distinct from shutter
  // frames: a wake-only or swallowed gesture is counted here and nowhere else.
  if (query == "gesture_events") {
    return std::to_string(m_GestureEvents);
  }

  // Shutter commands the gesture path queued. Distinct from the camera's own
  // counters, which cannot observe a command blocked before it is sent.
  if (query == "gesture_shutter_sends") {
    return std::to_string(m_GestureShutterSends);
  }

  if (query == "gesture_last") {
    return m_GestureLast;
  }

  // The value production already feeds profilerSetDisplayState(). Reporting it
  // keeps the wake scenarios on the real display state machine.
  if (query == "display_state") {
    if (m_DisplayOff) {
      return "off";
    }
    return m_DisplayState == DisplayState::DIM ? "dim" : "on";
  }

  if (query == "imu_gesture_controls_enabled") {
    if (m_IMUGestureWidgets.empty()) {
      return "no";
    }
    for (const auto *widget : m_IMUGestureWidgets) {
      if (lv_obj_has_state(widget, LV_STATE_DISABLED)) {
        return "no";
      }
    }
    return "yes";
  }

  // Number of LVGL invalidation events since the last invalidate.reset action.
  // A scenario resets it, holds a page steady over a wait and asserts the count
  // stays low, so an unguarded per-tick setter that redraws every frame (the
  // LVGL invalidation trap) is caught headlessly.
  if (query == "invalidate_count") {
    return std::to_string(Furble::Sim::profilerInvalidationProbeCount());
  }

  // Rendered IMU diagnostics accelerometer readout, parsed back from the live
  // label text so a scenario confirms the page actually drew the injected
  // sample rather than only that the read path ran. Each axis is one %.3f
  // token, matching the label format.
  if (query == "imu_accel_x" || query == "imu_accel_y" || query == "imu_accel_z") {
    if (m_Diagnostics.imuAccel == nullptr) {
      return "none";
    }
    const char *text = lv_label_get_text(m_Diagnostics.imuAccel);
    if (text == nullptr) {
      return "none";
    }
    const char axis = query.back() == 'x' ? 'X' : (query.back() == 'y' ? 'Y' : 'Z');
    const char *at = std::strchr(text, axis);
    if (at == nullptr) {
      return "none";
    }
    float value = 0.0f;
    if (std::sscanf(at + 1, "%f", &value) != 1) {
      return "none";
    }
    char formatted[16];
    std::snprintf(formatted, sizeof(formatted), "%.3f", value);
    return formatted;
  }
  if (query == "imu_accel_updates") {
    return std::to_string(m_Diagnostics.imuAccelUpdates);
  }
  if (query == "imu_gyro_updates") {
    return std::to_string(m_Diagnostics.imuGyroUpdates);
  }

  // Motion source state, read from the source rather than from the diagnostics
  // labels, so a scenario asserts which engine actually armed and what it
  // reported even when the IMU live page was never opened.
  if (query == "motion_backend") {
    return IMU::MotionSource::getInstance().backendName();
  }
  if (query == "motion_state") {
    auto &motion = IMU::MotionSource::getInstance();
    if (!motion.isArmed()) {
      return "inactive";
    }
    return motion.state() == IMU::MotionState::STATIONARY ? "stationary" : "moving";
  }
  // Panel sleep state. Motion wake has no other observable, and the inactivity
  // timeout is the only thing that turns the panel off, so a scenario asserts
  // both halves of that pair here.
  if (query == "display") {
    return m_DisplayOff ? "off" : "on";
  }
  if (query == "motion_wake") {
    return IMU::MotionSource::getInstance().usesInterrupt() ? "yes" : "no";
  }
  if (query == "motion_interrupts") {
    return std::to_string(IMU::MotionSource::getInstance().interruptCount());
  }

  return "";
}
#endif

void UI::setPresetPicker(bool enabled) {
  m_Bulb.m_Duration.setPresetPicker(enabled);
}

void UI::updateCapabilityGating(void) {
  const Camera::Capability capability = Control::getInstance().getActiveCapability();
  m_CapabilityFocus = capability.focus;
  m_CapabilityBulb = capability.bulb;
  m_CapabilityMovie = capability.movie;
  applyCapabilityGating();
}

void UI::resetCapabilityGating(void) {
  m_CapabilityFocus = true;
  m_CapabilityBulb = true;
  m_CapabilityMovie = true;
  applyCapabilityGating();
}

void UI::applyCapabilityGating(void) {
  // The focus control and the Bulb menu row are the two controls Furble shows
  // that some camera classes cannot honour: Ricoh has no half-press primitive
  // and no way to end a bulb hold, and LUMIX has no focus opcode. Disable them
  // instead of letting the user press something that does nothing.
  if (m_Right != nullptr) {
    // Only Shutter mode uses this widget as focus. Menu, Slider, and Preset
    // reuse it for navigation or the plus step, and a capability refresh on
    // reconnect must not disable those.
    if ((m_ControlMode == ControlMode::SHUTTER) && !m_CapabilityFocus && !m_ShutterLock) {
      lv_obj_add_state(m_Right, LV_STATE_DISABLED);
    } else if (!m_ShutterLock) {
      lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
    }
  }
  lv_obj_t *bulbRow = m_Menu.at(m_RemoteBulb).button;
  if (bulbRow != nullptr) {
    if (m_CapabilityBulb) {
      lv_obj_remove_state(bulbRow, LV_STATE_DISABLED);
    } else {
      lv_obj_add_state(bulbRow, LV_STATE_DISABLED);
    }
  }
  // Shutter lock is a held exposure too: no release primitive, no lock.
  if (m_ShutterLockIcon != nullptr) {
    if (m_CapabilityBulb) {
      lv_obj_remove_state(m_ShutterLockIcon, LV_STATE_DISABLED);
    } else {
      lv_obj_add_state(m_ShutterLockIcon, LV_STATE_DISABLED);
    }
  }
}

void UI::configShutterControl(void) {
  if (!M5.Touch.isEnabled()) {
    lv_obj_set_style_bg_image_src(m_Left, &icon_arrow_back_24, 0);
    lv_obj_set_style_bg_image_src(m_Right, &icon_center_focus_strong_24, 0);
    lv_obj_set_style_bg_image_src(m_OK, &icon_camera_24, 0);

    lv_indev_set_type(m_ButtonL, LV_INDEV_TYPE_BUTTON);
    lv_indev_set_type(m_ButtonO, LV_INDEV_TYPE_BUTTON);
    lv_indev_set_type(m_ButtonR, LV_INDEV_TYPE_BUTTON);

    // map indev to button coords
    lv_area_t left;
    lv_area_t ok;
    lv_area_t right;

    lv_obj_get_coords(m_Left, &left);
    lv_obj_get_coords(m_OK, &ok);
    lv_obj_get_coords(m_Right, &right);

    static const lv_point_t leftPoint[] = {
        {(left.x1 + left.x2) / 2, (left.y1 + left.y2) / 2}
    };
    static const lv_point_t okPoint[] = {
        {(ok.x1 + ok.x2) / 2, (ok.y1 + ok.y2) / 2}
    };
    static const lv_point_t rightPoint[] = {
        {(right.x1 + right.x2) / 2, (right.y1 + right.y2) / 2}
    };

    lv_indev_set_button_points(m_ButtonL, leftPoint);
    lv_indev_set_button_points(m_ButtonO, okPoint);
    lv_indev_set_button_points(m_ButtonR, rightPoint);
  }
  applyLegendVisibility();

  // The focus control must never look usable on a camera class with no
  // half-press primitive. Preset mode reuses this button for the plus step, so
  // it is gated only in the shutter mode proper.
  if (m_Right != nullptr && m_ControlMode != ControlMode::PRESET) {
    if (!m_CapabilityFocus) {
      lv_obj_add_state(m_Right, LV_STATE_DISABLED);
    } else if (!m_ShutterLock) {
      lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
    }
  }
}

void UI::configMenuControl(void) {
  lv_group_set_editing(m_Group, false);
  if (!M5.Touch.isEnabled()) {
    lv_obj_set_style_bg_image_src(m_Left, &icon_arrow_upward_24, 0);
    lv_obj_set_style_bg_image_src(m_OK, &icon_check_24, 0);
    lv_obj_set_style_bg_image_src(m_Right, &icon_arrow_downward_24, 0);

    // LVGL 9.4 retains an encoder indev's last_pressed object when that object
    // is deleted. Reset through the public pointer path before changing back
    // to an encoder so a later button-mode click cannot notify freed memory.
    for (lv_indev_t *indev : {m_ButtonL, m_ButtonO, m_ButtonR}) {
      if (lv_indev_get_type(indev) == LV_INDEV_TYPE_BUTTON) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_reset(indev, nullptr);
      }
      lv_indev_set_type(indev, LV_INDEV_TYPE_ENCODER);
    }
  }
  applyLegendVisibility();
  // The right indicator is a menu navigation control here, not the focus
  // control. Clear the focus gate unconditionally: returning from a session
  // that had no focus would otherwise leave Down disabled forever.
  if (m_Right != nullptr && !m_ShutterLock) {
    lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
  }
}

void UI::configSliderControl(void) {
  if (!M5.Touch.isEnabled()) {
    lv_obj_set_style_bg_image_src(m_Left, &icon_arrow_back_24, 0);
    lv_obj_set_style_bg_image_src(m_OK, &icon_check_24, 0);
    lv_obj_set_style_bg_image_src(m_Right, &icon_arrow_forward_24, 0);
  }
  applyLegendVisibility();
  // Right is a navigation control on a slider page, never the focus control.
  if (m_Right != nullptr && !m_ShutterLock) {
    lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
  }
}

void UI::configPresetControl(void) {
  if (!M5.Touch.isEnabled()) {
    configShutterControl();
    lv_obj_set_style_bg_image_src(m_Left, LV_SYMBOL_MINUS, 0);
    lv_obj_set_style_bg_image_src(m_OK, &icon_check_24, 0);
    lv_obj_set_style_bg_image_src(m_Right, LV_SYMBOL_PLUS, 0);
  }
  // configShutterControl() applies the session's focus gate, which disables the
  // right button for a camera without a half-press. Preset mode reuses that
  // button as Plus, so a gated session could not increase the duration.
  if (m_Right != nullptr && !m_ShutterLock) {
    lv_obj_remove_state(m_Right, LV_STATE_DISABLED);
  }
  applyLegendVisibility();
}

void UI::presetStep(int direction) {
  auto *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == m_Menu.at(m_BulbDurationStr).page) {
    m_Bulb.m_Duration.stepPreset(direction);
  }
}

void UI::presetConfirm(void) {
  auto *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page == m_Menu.at(m_BulbDurationStr).page) {
    lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
    lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
    configureControl(ControlMode::MENU);
  }
}

void UI::showShutterIntervalometer(bool show) {
  if (show) {
    lv_obj_clear_flag(m_IntervalStart, LV_OBJ_FLAG_HIDDEN);
    lv_group_focus_obj(m_IntervalStart);
  } else {
    lv_obj_add_flag(m_IntervalStart, LV_OBJ_FLAG_HIDDEN);
  }
}

void UI::updateReconnectTitle(bool reconnecting) {
  lv_obj_t *label = m_Status.menuTitle;
  if (label == nullptr) {
    return;
  }

  // Only rewrite the title while the connected page owns the header. On any sub
  // page (Shutter, Intervalometer, GPS Data, ...) the header shows that page's
  // own name and must be left untouched; the reconnecting icon still signals the
  // retry from the status row regardless of page.
  lv_obj_t *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if (page != m_Menu.at(m_ConnectedStr).page) {
    return;
  }

  if (!reconnecting) {
    setLabelTextIfChanged(label, m_ConnectedStr);
    return;
  }

  auto &control = Control::getInstance();
  const size_t total = control.getTargetCount();
  const size_t connected = control.getConnectedTargetCount();
  const size_t down = (total > connected) ? (total - connected) : 0;
  if (total > 1) {
    // "Reconnecting (i/n)": i cameras of the n in the session are currently down
    // and reconnecting. The survivors keep their links and stay usable.
    setLabelTextFmtIfChanged(label, "Reconnecting (%u/%u)", static_cast<unsigned>(down),
                             static_cast<unsigned>(total));
  } else {
    setLabelTextIfChanged(label, "Reconnecting");
  }
}

void UI::updatePageReconnectBanner(lv_obj_t *banner, lv_obj_t *label, bool reconnecting) {
  if (banner == nullptr) {
    return;
  }

  if (!reconnecting) {
    // Guarded inside showStatusIcon: the hidden flag is only toggled when it
    // actually changes, so a per-tick liveness poll never re-invalidates.
    showStatusIcon(banner, false);
    return;
  }

  // Reuse the same per-target connection state that drives updateReconnectTitle
  // so the full-screen page banners and the connected-page title never disagree.
  auto &control = Control::getInstance();
  const size_t total = control.getTargetCount();
  const size_t connected = control.getConnectedTargetCount();
  const size_t down = (total > connected) ? (total - connected) : 0;
  // Name the dropped camera when exactly one target is down and the panel is
  // wide enough to carry it. With more than one down the name is ambiguous, so
  // fall back to the bare count. The label wraps within its capped width, so a
  // long name never overflows the panel.
  std::string name;
  if (down == 1 && m_Width >= RECONNECT_NAME_MIN_WIDTH) {
    name = control.getDisconnectedName();
  }
  if (total > 1) {
    if (name.empty()) {
      setLabelTextFmtIfChanged(label, "Reconnecting (%u/%u)", static_cast<unsigned>(down),
                               static_cast<unsigned>(total));
    } else {
      setLabelTextFmtIfChanged(label, "Reconnecting (%u/%u): %s", static_cast<unsigned>(down),
                               static_cast<unsigned>(total), name.c_str());
    }
  } else if (name.empty()) {
    setLabelTextIfChanged(label, "Reconnecting");
  } else {
    setLabelTextFmtIfChanged(label, "Reconnecting %s", name.c_str());
  }
  showStatusIcon(banner, true);
}

void UI::updateRemoteReconnect(bool reconnecting) {
  // Drive the shutter page and the Bulb page from one call so their banners
  // always agree: both are full-screen operational pages that hide the header
  // status row, and both read the same connection state. Each helper call is a
  // no-op when its banner has not been built (for example a board panel that
  // omits a page), and each floating banner only renders while its page is on
  // screen.
  updatePageReconnectBanner(m_RemoteReconnect, m_RemoteReconnectLabel, reconnecting);
  updatePageReconnectBanner(m_BulbReconnect, m_BulbReconnectLabel, reconnecting);
}

void UI::connectTimerHandler(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("connect_timer");
  // Fast cadence while a connect is in progress so the progress bar animates
  // smoothly. Slow liveness cadence once active: the timer keeps running to
  // observe a mid-session drop, but polls gently instead of busy spinning.
  static constexpr uint32_t CONNECT_POLL_PERIOD_MS = 50;
  static constexpr uint32_t LIVENESS_POLL_PERIOD_MS = 500;
  // How long the timer keeps polling an idle control state after a connect was
  // requested. The control task publishes STATE_CONNECT within one 50 ms queue
  // tick, so this is two orders of magnitude of headroom; it exists only so a
  // request that never reaches the control task cannot spin the timer forever.
  static constexpr uint32_t CONNECT_REQUEST_GRACE_MS = 5000;
  auto *ctx = static_cast<ConnectContext_t *>(lv_timer_get_user_data(timer));
  auto &control = Control::getInstance();
  std::shared_ptr<Camera> camera;
  auto state = control.getState();

  // A drop out of the active state is a disconnect no matter which state
  // follows: with infinite reconnect the control re-enters connecting without
  // ever passing through idle. Clearing the flag here also re-arms the
  // connected signal for a successful reconnect, and guards against double
  // signaling with doDisconnect().
  if ((state != Control::STATE_ACTIVE) && ctx->feedbackConnected) {
    Feedback::getInstance().signal(Feedback::DISCONNECTED);
    ctx->feedbackConnected = false;
  }

  // The control task has acted on the queued connect, so the idle branch below
  // is free to park the timer again.
  if (state != Control::STATE_IDLE) {
    ctx->connectRequested = false;
  }
  if ((state != Control::STATE_CONNECT) && (state != Control::STATE_CONNECTING)) {
    // The strong snapshot exists only for the connecting branch. Keeping it
    // past that point pins the Camera and its vendor queues after Control and
    // CameraList have released both.
    ctx->connectingCamera.reset();
    ctx->connectingGeneration = control.getConnectingCameraGeneration();
  }

  switch (state) {
    case Control::STATE_CONNECT:
    case Control::STATE_CONNECTING:
    {
      lv_timer_set_period(m_ConnectTimer, CONNECT_POLL_PERIOD_MS);
      // Read the lock-free generation first and snapshot only when it moved.
      // Taking m_Mutex on every 50 ms tick put the LVGL task behind the control
      // task's radio work.
      const uint32_t generation = control.getConnectingCameraGeneration();
      if (generation != ctx->connectingGeneration) {
        ctx->connectingGeneration = generation;
        ctx->connectingCamera = control.getConnectingCamera();
      }
      camera = ctx->connectingCamera;

      if (ctx->sessionEstablished) {
        // Mid-session reconnect. A live session already owns the screen, so do
        // not take it over with the progress box. Surface a non-blocking
        // indicator in the status row instead, keeping the connected view and
        // its trigger usable for any cameras still connected (task #54, and the
        // multi-connect hardware feedback).
        showStatusIcon(ctx->ui->m_Status.reconnectingIcon, true);
        // Match the on-screen text to the icon: the connected page title reads
        // "Reconnecting" (or "Reconnecting (i/n)" for a multi-connect session)
        // instead of still claiming the link is up.
        ctx->ui->updateReconnectTitle(true);
        // Same state on the Remote shutter page, the other place shots are
        // taken: a red Bluetooth icon plus the matching "Reconnecting" text.
        ctx->ui->updateRemoteReconnect(true);
      } else {
        // Initial connect: nothing is on screen yet, so present the progress
        // box that owns the connect flow until the first link goes active.
        if (lv_obj_has_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN)) {
          // hide menu, unhide message box
          lv_obj_add_flag(m_MainMenu.main, LV_OBJ_FLAG_HIDDEN);
          lv_obj_clear_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN);
          ctx->ui->displayNavigationBar(false);
          ctx->ui->configureControl(ControlMode::MENU, false);

          // Camera::connect() can hold Camera::m_Mutex for the whole attempt,
          // so stop the Cameras page polling isConnected() until this box hides
          lv_timer_pause(m_CamerasTimer);

          // A pairing prompt can be serviced before this first connecting
          // tick. Its footer owns the input group then, and focusing Cancel
          // would make BtnA abandon the connection instead of answering the
          // code on screen.
          if ((ctx->ui->m_PairingDialog == nullptr)
              && (ctx->ui->m_CompanionPairingDialog == nullptr)) {
            lv_group_focus_obj(ctx->cancel);
          }
        }

        if (camera != nullptr) {
          // This runs every 50 ms while connecting. Only touch the widgets when
          // their value actually changes: an unconditional set relabels and
          // redraws the progress box on every tick even when nothing moved.
          const std::string &name = camera->getName();
          if (ctx->connectingName != name) {
            ctx->connectingName = name;
            lv_label_set_text(ctx->label, name.c_str());
          }
          const int32_t progress = camera->getConnectProgress();
          if (ctx->connectProgress != progress) {
            ctx->connectProgress = progress;
            lv_bar_set_value(ctx->bar, progress, LV_ANIM_ON);
          }
        }
      }
    } break;

    case Control::STATE_CONNECT_FAILED:
    {
      // Read both before doDisconnect() clears the targets.
      //
      // Some connect failures cannot be fixed by trying again: the camera
      // dropped its side of the pairing, so the stale-bond recovery deleted
      // the local bond and stopped the cycle. Those carry a reason. Every
      // other failure gets the generic text. Either way the box has to be
      // dismissed: dropping silently back to the menu left the user unable to
      // tell an out-of-range camera from one that had lost its pairing.
      //
      // doDisconnect() ends the whole session, including any camera that
      // connected earlier in the same multi-connect cycle. That is deliberate.
      // Control stops the cycle on the first camera that cannot be recovered
      // and leaves the healthy link up, but this state is terminal, so the
      // alternative is a half connected session sitting behind a modal with no
      // way to resume the cycle. Ending it in one place and telling the user
      // which camera lost its pairing is the simpler contract. The reason names
      // only the camera that actually failed; see the multi-connect scenario in
      // tests/host/fujifilm_repair_needed_test.cpp.
      const bool resume = ctx->ui->m_Intervalometer.hasResume();
      const std::string reason = control.getConnectFailReason();
      const std::string name = control.getDisconnectedName();
      ESP_LOGE("ui", "Connection failed. %s", reason.c_str());
      doDisconnect();
      if (resume) {
        ctx->ui->showIntervalometerResumeError();
      } else if (!reason.empty()) {
        ctx->ui->showConnectError("Pairing lost", reason.c_str());
      } else {
        char text[160];
        // "<camera>: <instruction>", the shape showConnectError() splits on so
        // the name never costs the instruction its room on a narrow panel.
        // This path has a name string rather than a Camera, so it repeats the
        // substitution against the same constant.
        std::snprintf(text, sizeof(text), "%s: not responding. Check it is on and in range.",
                      name.empty() ? Camera::DISPLAY_NAME_FALLBACK : name.c_str());
        ctx->ui->showConnectError("Connect failed", text);
      }
      break;
    }

    case Control::STATE_ACTIVE:
      if (!ctx->feedbackConnected) {
        Feedback::getInstance().signal(Feedback::CONNECTED);
        ctx->feedbackConnected = true;
        // A fresh or restored session may be a different camera mix, so the
        // capability gate is recomputed on every transition into active.
        ctx->ui->updateCapabilityGating();
      }

      if (!lv_obj_has_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN)) {
        // if from scan, save the connection
        if (ctx->menuName == m_ScanStr) {
          for (const auto &camera : control.getTargetCameras()) {
            CameraList::save(camera);
          }
          ctx->menuName = NULL;
        }

        // everything connected, display menu, hide connection message box
        lv_obj_add_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(m_MainMenu.main, LV_OBJ_FLAG_HIDDEN);
        ctx->ui->displayNavigationBar(true);
        ctx->ui->configureControl(ControlMode::REVERT);
        lv_group_focus_next(lv_group_get_default());

        // resume the Cameras page refresh if it is the visible page
        if (lv_menu_get_cur_main_page(m_MainMenu.main) == m_Menu.at(m_CamerasStr).page) {
          rebuildCamerasPage(m_Menu.at(m_CamerasStr));
          lv_timer_resume(m_CamerasTimer);
        }
        if (ctx->ui->m_Intervalometer.hasResume()) {
          const uint8_t resumeId = ctx->ui->m_Intervalometer.resumeCameraId();
          bool resumeTarget = false;
          for (const auto &camera : control.getTargetCameras()) {
            if (CameraList::getCameraId(camera.get()) == resumeId) {
              resumeTarget = true;
              break;
            }
          }
          if (resumeTarget) {
            ctx->ui->startIntervalometerResume();
          } else {
            ESP_LOGW(LOG_TAG, "Intervalometer resume target is no longer connected");
            ctx->ui->m_Intervalometer.clearResume();
          }
        }
      }
      // The link is live: remember the session so a later drop shows the
      // non-blocking indicator instead of taking over the screen, and clear
      // that indicator now the link is back.
      ctx->sessionEstablished = true;
      showStatusIcon(ctx->ui->m_Status.reconnectingIcon, false);
      // Link is back: restore the connected page title from "Reconnecting".
      ctx->ui->updateReconnectTitle(false);
      // Link is back: clear the Remote shutter page banner too.
      ctx->ui->updateRemoteReconnect(false);
      // Do not pause. A paused timer never observes a mid-session link drop, so
      // the screen would keep showing connected while control drops and retries
      // (task #54). Keep polling liveness at a gentle cadence: a drop re-enters
      // the connecting branch above and shows the reconnecting indicator, and a
      // successful reconnect restores this connected view.
      lv_timer_set_period(m_ConnectTimer, LIVENESS_POLL_PERIOD_MS);
      break;

    case Control::STATE_IDLE:
    case Control::STATE_DISCONNECTING:
      // Remember whether this idle came from a live session before the flag is
      // cleared. A terminal pairing cancellation after ACTIVE leaves the
      // progress box hidden but still needs the navigation reset.
      const bool wasEstablished = ctx->sessionEstablished;
      // The disconnect feedback fired above on leaving the active state. The
      // session is fully down: forget it and drop the reconnecting indicator.
      ctx->sessionEstablished = false;
      // Session fully down: no control stays disabled once the camera that
      // could not honour it is gone.
      ctx->ui->resetCapabilityGating();
      showStatusIcon(ctx->ui->m_Status.reconnectingIcon, false);
      // Session fully down: clear any lingering "Reconnecting" title back to the
      // default so a later connect starts from the normal "Connected" label.
      ctx->ui->updateReconnectTitle(false);
      // Session fully down: clear the Remote shutter page banner too.
      ctx->ui->updateRemoteReconnect(false);
      // Do not park a timer that was just resumed for a connect the control
      // task has not picked up yet. doConnect() only queues CMD_CONNECT, so the
      // state is legitimately still idle for up to one control tick. Parking
      // here left the timer stopped for the rest of the session: the progress
      // box was never dismissed on a failed connect, and no later link drop was
      // ever surfaced. The grace bound keeps a request the control task never
      // receives from spinning the timer forever.
      if (ctx->connectRequested) {
        const uint32_t waited = lv_tick_elaps(ctx->connectRequestedAt);
        if (waited < CONNECT_REQUEST_GRACE_MS) {
          lv_timer_set_period(m_ConnectTimer, CONNECT_POLL_PERIOD_MS);
          break;
        }
        ESP_LOGW("ui", "Connect request not picked up after %lu ms.",
                 static_cast<unsigned long>(waited));
        ctx->connectRequested = false;
      }
      // Control returned to idle without publishing ACTIVE or CONNECT_FAILED,
      // and the initial-connect overlay is still up. That is the terminal
      // pairing-cancel path: every remaining target declined, so there is no
      // session to keep and nothing to report as an error. Dismiss the overlay
      // and return to the main page; doDisconnect() is deliberately not called
      // because Control already retired the cancelled targets and any healthy
      // link in the session was left alone.
      if ((wasEstablished) || !lv_obj_has_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN)) {
        ctx->ui->m_ControlMode = ControlMode::MENU;
        lv_obj_add_flag(ctx->messageBox, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(m_MainMenu.main, LV_OBJ_FLAG_HIDDEN);
        ctx->ui->displayNavigationBar(true);
        ctx->ui->configureControl(ControlMode::MENU);
        lv_menu_clear_history(m_MainMenu.main);
        lv_menu_set_page(m_MainMenu.main, m_MainMenu.page);
        lv_group_focus_obj(m_Menu.at(m_ConnectStr).button);
        dropSessionImages();
        if ((m_CamerasTimer != nullptr)
            && (lv_menu_get_cur_main_page(m_MainMenu.main) == m_Menu.at(m_CamerasStr).page)) {
          rebuildCamerasPage(m_Menu.at(m_CamerasStr));
          lv_timer_resume(m_CamerasTimer);
        }
      }
      // Defensive: doDisconnect() already pauses on the interactive path, and a
      // legitimate reconnect passes through STATE_CONNECT/CONNECTING, not idle.
      // If Control ever drops straight from active to idle, pause here too so
      // the liveness poll self-heals instead of spinning on a torn-down link.
      lv_timer_pause(m_ConnectTimer);
      break;
  }
}

namespace {

/**
 * Arm the intervalometer timer so its next state transition is due on the next
 * UI pass.
 *
 * "Now" has to be expressed this way, not as a period of 0. LVGL computes
 * lv_timer_time_remaining() from the period, so a zero period leaves the timer
 * permanently due: it would run on every pass and tell the run-page countdown
 * that a real deadline exists. lv_timer_ready() clears the remaining time once,
 * which is the shortest wait this UI loop can honour, and leaves the period
 * meaning "a deadline".
 */
void armIntervalTimer(lv_timer_t *timer) {
  lv_timer_resume(timer);
  lv_timer_ready(timer);
}

}  // namespace

void UI::startIntervalometerResume(void) {
  if (!m_Intervalometer.startResume()) {
    return;
  }

  lv_obj_add_flag(m_IntervalStart, LV_OBJ_FLAG_HIDDEN);
  lv_menu_set_page(m_MainMenu.main, m_Menu.at(m_IntervalometerRunStr).page);
  // A resumed run continues now, not at the period the timer carried over from
  // before the power-off.
  armIntervalTimer(m_IntervalTimer);
  lv_timer_resume(m_IntervalPageRefresh);
  lv_timer_ready(m_IntervalPageRefresh);
  ESP_LOGI(LOG_TAG, "Intervalometer resumed");
}

void UI::showIntervalometerResumeError(void) {
  m_Intervalometer.clearResume();
  m_Intervalometer.m_State = Intervalometer::STATE_FINISHED;
  lv_label_set_text(m_Intervalometer.m_StateLabel, "RESUME FAILED");
  lv_menu_set_page(m_MainMenu.main, m_Menu.at(m_IntervalometerRunStr).page);
  ESP_LOGE(LOG_TAG, "Intervalometer resume stopped after connection failure");
}

uint8_t UI::getIntervalometerState(void) {
  // Keep the protocol values explicit even if the private enum changes later.
  switch (m_IntervalometerState.load()) {
    case 0:  // STATE_IDLE
      return 0;
    case 1:  // STATE_WAIT
      return 1;
    case 2:  // STATE_SHUTTER_OPEN
      return 2;
    case 3:  // STATE_DELAY
      return 3;
    case 4:  // STATE_FINISHED
      return 4;
    default:
      return 0;
  }
}

uint16_t UI::getIntervalometerRemaining(void) {
  return m_IntervalometerRemaining.load();
}

void UI::intervalometer(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("intervalometer_timer");
  auto &control = Control::getInstance();
  auto *interval = static_cast<Intervalometer *>(lv_timer_get_user_data(timer));
  uint32_t next = 0;
  // Whether the state machine has a next transition at all. Only FINISHED does
  // not: 0 is a legal configured duration and means "due now".
  bool transition_pending = true;

  m_IntervalometerState.store(static_cast<uint8_t>(interval->m_State));

  if (interval->m_Count.m_SpinValue.m_Unit == SpinValue::UNIT_INF) {
    setLabelTextFmtIfChanged(interval->m_CountLabel, "%09lu",
                             static_cast<unsigned long>(interval->m_CountShots));
  } else {
    setLabelTextFmtIfChanged(interval->m_CountLabel, "%03lu/%03u",
                             static_cast<unsigned long>(interval->m_CountShots),
                             interval->m_Count.m_SpinValue.m_Value);
  }

  switch (interval->m_State) {
    case Intervalometer::STATE_IDLE:
      interval->m_CountShots = 0;
      m_IntervalCountdownActive = false;
      setLabelTextIfChanged(interval->m_StateLabel, "IDLE");
      // IDLE hands off to WAIT with no delay, which the schedule tail below
      // expresses as a pending transition with no duration.
      interval->m_State = Intervalometer::STATE_WAIT;
      m_IntervalometerState.store(static_cast<uint8_t>(interval->m_State));
      break;

    case Intervalometer::STATE_WAIT:
      setLabelTextIfChanged(interval->m_StateLabel, "WAIT");
      next = interval->m_ResumeWaitMs > 0 ? interval->m_ResumeWaitMs
                                          : interval->m_Wait.m_SpinValue.toMilliseconds();
      m_IntervalCountdownActive = next > 0;
      m_IntervalLastAnnouncedSecond = 0;
      interval->m_ResumeWaitMs = 0;
      interval->m_State = Intervalometer::STATE_SHUTTER_OPEN;
      break;

    case Intervalometer::STATE_SHUTTER_OPEN:
      m_IntervalCountdownActive = false;
      m_IntervalLastAnnouncedSecond = 0;
      interval->m_CountShots++;
      setLabelTextIfChanged(interval->m_StateLabel, "SHUTTER");
      control.sendCommand(Control::CMD_SHUTTER_PRESS);
      Feedback::getInstance().signal(Feedback::SHUTTER_FIRED);
      next = interval->m_Shutter.m_SpinValue.toMilliseconds();
      interval->m_State = Intervalometer::STATE_DELAY;
      break;

    case Intervalometer::STATE_DELAY:
      setLabelTextIfChanged(interval->m_StateLabel, "DELAY");
      control.sendCommand(Control::CMD_SHUTTER_RELEASE);
      next = interval->m_Delay.m_SpinValue.toMilliseconds();
      m_IntervalLastAnnouncedSecond = 0;
      if (interval->m_CountShots >= interval->m_Count.m_SpinValue.m_Value) {
        m_IntervalCountdownActive = false;
        interval->m_State = Intervalometer::STATE_FINISHED;
      } else {
        // The delay precedes the next frame, so the countdown announces
        // before every frame, not only the first.
        m_IntervalCountdownActive = next > 0;
        interval->m_State = Intervalometer::STATE_SHUTTER_OPEN;

        const uint64_t threshold_ms =
            static_cast<uint64_t>(Settings::load<Settings::IVL_SLEEP_THR>()) * 1000ULL;
        if (Settings::load<Settings::IVL_SLEEP>() && (static_cast<uint64_t>(next) >= threshold_ms)
            && Platform::getInstance().canTimedWake()
            && ((next / 1000) > Intervalometer::RESUME_WAKE_MARGIN_S)
            && (control.getTargetCount() == 1)) {
          auto camera = control.getTargetCameras().front();
          const uint8_t camera_id = CameraList::getCameraId(camera.get());
          const bool camera_found = (camera_id != CameraListProtocol::INDEX_ID_INVALID)
                                    && (camera_id != CameraListProtocol::INDEX_ID_ALL);

          if (camera_found) {
            const uint32_t sleep_seconds = (next / 1000) - Intervalometer::RESUME_WAKE_MARGIN_S;
            if (!control.waitForCameraCommands(Control::RESUME_RELEASE_WAIT_MS)) {
              ESP_LOGW(LOG_TAG, "Shutter release did not complete before sleep, staying awake");
            } else if (interval->saveResume(next, camera_id)) {
              const std::time_t wake_time =
                  std::time(nullptr) + static_cast<std::time_t>(sleep_seconds);
              std::tm wake_tm = {};
              if (localtime_r(&wake_time, &wake_tm) != nullptr) {
                lv_label_set_text_fmt(interval->m_StateLabel, "SLEEPING UNTIL %02d:%02d:%02d",
                                      wake_tm.tm_hour, wake_tm.tm_min, wake_tm.tm_sec);
              } else {
                lv_label_set_text(interval->m_StateLabel, "SLEEPING");
              }
              ESP_LOGI(LOG_TAG, "Intervalometer sleeping for %lu seconds",
                       static_cast<unsigned long>(sleep_seconds));
              if (!Platform::getInstance().powerOffUntil(sleep_seconds)) {
                interval->clearResume();
                ESP_LOGW(LOG_TAG, "Timed power off failed, continuing awake");
              }
            }
          } else {
            ESP_LOGW(LOG_TAG, "Intervalometer camera is not in the saved camera list");
          }
        }
      }
      break;

    case Intervalometer::STATE_FINISHED:
      m_IntervalCountdownActive = false;
      setLabelTextIfChanged(interval->m_StateLabel, "FINISHED");
      interval->clearResume();
      // The run is over, so there is no next transition and the timer is
      // paused. This is a different thing from a transition that is due now.
      transition_pending = false;
      lv_timer_pause(timer);
      break;
  }

  // The configured Wait, Shutter and Delay are durations, and 0 is legal for
  // all three. 0 means the transition is due now. Folding that into
  // "next > 0" made a 0 reuse whatever period the timer already had, so after a
  // frame a configured Shutter of 0 released at the Delay: a 15 s delay became
  // a 15 s shutter hold. This is the one place that schedules a transition, so
  // it is the one place that has to tell the two apart.
  if (transition_pending) {
    if (next > 0) {
      lv_timer_set_period(timer, next);
      m_IntervalNext = tick() + next;
    } else {
      armIntervalTimer(timer);
      m_IntervalNext = tick();
    }
  }

  m_IntervalometerState.store(static_cast<uint8_t>(interval->m_State));
  if (interval->m_Count.m_SpinValue.m_Unit == SpinValue::UNIT_INF) {
    m_IntervalometerRemaining.store(0xffff);
  } else {
    const uint32_t total = interval->m_Count.m_SpinValue.m_Value;
    m_IntervalometerRemaining.store(static_cast<uint16_t>(
        interval->m_CountShots >= total ? 0 : total - interval->m_CountShots));
  }
}

QueueHandle_t UI::m_RequestQueue = NULL;
bool UI::m_ScanListLive = false;
const char *UI::m_ConsoleResult = nullptr;

#if defined(FURBLE_SIM)
namespace {
// Last 'key: value' line of each kind the console request handlers printed.
// The simulator has no console transport, so this is how a scenario reads the
// answer a request produced.
std::unordered_map<std::string, std::string> g_ConsoleFields;
}  // namespace
#endif

void UI::consolePrint(const char *format, ...) {
  char line[192];
  va_list args;

  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);

  fputs(line, stdout);

#if defined(FURBLE_SIM)
  // Split on the first colon, which is exactly the contract a host script
  // parses these lines with.
  std::string text(line);
  while (!text.empty() && ((text.back() == '\n') || (text.back() == '\r'))) {
    text.pop_back();
  }
  const size_t colon = text.find(": ");
  if (colon != std::string::npos) {
    g_ConsoleFields[text.substr(0, colon)] = text.substr(colon + 2);
  }
#endif
}

#if defined(FURBLE_SIM)
std::string UI::simConsoleField(const char *name) {
  const auto entry = g_ConsoleFields.find(name);
  return entry == g_ConsoleFields.end() ? std::string() : entry->second;
}
#endif

bool UI::sendRequest(Request request, int32_t arg, Camera *camera) {
  if (m_RequestQueue == NULL) {
    return false;
  }

  auto item = std::make_unique<request_t>(request_t {request, arg, camera,
#if defined(FURBLE_CONSOLE)
                                                     nullptr
#endif
  });
  request_t *queued = item.release();  // the queue owns it once sent
  if (xQueueSend(m_RequestQueue, static_cast<void *>(&queued), 0) != pdTRUE) {
    item.reset(queued);
    return false;
  }
  return true;
}

#if defined(FURBLE_CONSOLE)
bool UI::sendRequest(Request request, int32_t arg, RequestResult *result) {
  if (m_RequestQueue == NULL || result == nullptr || result->state == nullptr) {
    return false;
  }
  result->state->retain();
  auto item = std::make_unique<request_t>(request_t {request, arg, nullptr, result->state});
  request_t *queued = item.release();  // the queue owns it once sent
  if (xQueueSend(m_RequestQueue, static_cast<void *>(&queued), 0) != pdTRUE) {
    item.reset(queued);
    result->state->release();
    return false;
  }
  return true;
}
#endif

void UI::serviceRequests(void) {
  request_t *queued = nullptr;

  while (xQueueReceive(m_RequestQueue, static_cast<void *>(&queued), 0) == pdTRUE) {
    std::unique_ptr<request_t> owned(queued);
    request_t &item = *owned;
#if defined(FURBLE_SIM)
    g_ConsoleFields.clear();
#endif
    // The workflow verbs end with one machine readable outcome line, so a host
    // script never has to match on prose. The requests which predate it leave
    // this null and print nothing extra.
    m_ConsoleResult = nullptr;

    switch (item.request) {
      case Request::CONNECT:
        reloadCameraList();
        if ((item.arg < 0) && Settings::load<Settings::MULTICONNECT>()
            && (lv_menu_get_cur_main_page(m_MainMenu.main) != m_Menu.at(m_ConnectStr).page)) {
          // A bare connect uses the remembered selection. CameraList::load()
          // clears the active flags, so seed them unless the visible Connect
          // page holds live edits of its own.
          seedMultiConnectSelection();
        }
        if (item.arg >= 0) {
          // An index replaces whatever the multi-connect selection holds.
          for (size_t n = 0; n < CameraList::size(); n++) {
            CameraList::get(n)->setActive(false);
          }
          if (static_cast<size_t>(item.arg) >= CameraList::size()) {
            ESP_LOGE(LOG_TAG, "console: no camera at index %ld", item.arg);
            break;
          }
          CameraList::get(item.arg)->setActive(true);
        }
        doConnect(NULL);
        break;

      case Request::CONNECT_SAVED:
      {
        auto &control = Control::getInstance();
        if (Scan::getInstance().isActive() || (control.getState() != Control::STATE_IDLE)
            || (control.getTargetCount() != 0)) {
          ESP_LOGW(LOG_TAG, "companion: connect request is busy");
          break;
        }

        const uint8_t cameraId = static_cast<uint8_t>(item.arg);
        const auto saved = CameraList::savedSnapshot();
        if (cameraId != CameraListProtocol::INDEX_ID_ALL) {
          const auto found =
              std::find_if(saved.begin(), saved.end(), [cameraId](const auto &camera) {
                return CameraList::getCameraId(camera.get()) == cameraId;
              });
          if (found == saved.end()) {
            ESP_LOGW(LOG_TAG, "companion: no saved camera id %u", static_cast<unsigned>(cameraId));
            break;
          }
        }

        reloadCameraList();
        if (cameraId != CameraListProtocol::INDEX_ID_ALL) {
          for (size_t n = 0; n < CameraList::size(); n++) {
            const auto camera = CameraList::get(n);
            camera->setActive(CameraList::getCameraId(camera.get()) == cameraId);
          }
        }
        doConnect(NULL);
        break;
      }

      case Request::DISCONNECT:
        doDisconnect();
        break;

      case Request::SCAN:
        if (item.arg) {
          menu_t &menu = m_Menu.at(m_ScanStr);
          auto &scan = Scan::getInstance();

          lv_obj_clean(menu.page);
          CameraList::clear();

          if (Settings::load<Settings::FAUXNY>()) {
            CameraList::addFauxNY();
            updateItems(menu);
          }

          // Apply the same duty and timeout settings startScan() applies.
          // Without them a console scan inherited whatever the last UI scan
          // left behind, so its results could outlive it by an arbitrary
          // amount and 'pair' had no way to know.
          scan.setMode(static_cast<Scan::Mode>(Settings::scanModeEffective()));
          scan.setTimeout(Settings::load<Settings::SCAN_TIMEOUT>());
          m_ScanListLive = true;

          scan.clear();
#if defined(FURBLE_SIM)
          // Strictly seed gated. The probe is the one simulator hook that is
          // not purely observational: it runs a callback-shaped thread and
          // waits up to 100 ms of wall clock inside Scan::start(). Only a
          // scenario that asks for it pays that cost.
          if (Sim::scenarioSettingIsTrue("scan_start_probe")) {
            scan.setStartProbe([]() {
              m_Mutex.lock();
              m_Mutex.unlock();
            });
          }
#endif

          // NimBLEScan::start() is asynchronous on the usual NimBLE build,
          // but some controller/library combinations wait while bringing the
          // scan up. Scan callbacks enqueue immutable events. The UI task
          // drains and applies them below, so no LVGL access occurs on the
          // NimBLE task.
          m_Mutex.unlock();
          scan.start(
              [](void *param) {
                auto *menu = static_cast<menu_t *>(param);
                updateItems(*menu);
              },
              &menu);
          m_Mutex.lock();
        } else {
          Scan::getInstance().stop();
        }
        break;

      case Request::CAMERAS:
      {
        // CameraList is only ever touched from this task, so the console reads
        // it from here rather than racing the menus that rebuild it.
        if (item.arg) {
          // load() rebuilds every Camera, which resets the active flags. If the
          // Connect page is visible, keep its live checkbox edits instead of
          // overwriting them with the last persisted selection.
          const bool connectVisible =
              lv_menu_get_cur_main_page(m_MainMenu.main) == m_Menu.at(m_ConnectStr).page;
          std::vector<size_t> active;
          if (connectVisible) {
            for (size_t n = 0; n < CameraList::size(); n++) {
              if (CameraList::get(n)->isActive()) {
                active.push_back(n);
              }
            }
          }
          reloadCameraList();
          if (Settings::load<Settings::MULTICONNECT>()) {
            if (connectVisible) {
              for (size_t n : active) {
                if (n < CameraList::size()) {
                  CameraList::get(n)->setActive(true);
                }
              }
            } else {
              seedMultiConnectSelection();
            }
          }
        }
        consolePrint("saved: %u\n", static_cast<unsigned>(CameraList::getSaveCount()));
        consolePrint("count: %u\n", static_cast<unsigned>(CameraList::size()));
        for (size_t n = 0; n < CameraList::size(); n++) {
          const auto camera = CameraList::get(n);
          consolePrint("camera%u.name: %s\n", static_cast<unsigned>(n), camera->getName().c_str());
          consolePrint("camera%u.type: %lu\n", static_cast<unsigned>(n),
                       static_cast<unsigned long>(camera->getType()));
          // The same list carries saved cameras and scan results, and a scan
          // can rediscover a saved camera. Say which each row is, so a script
          // knows whether 'connect' or 'pair' is the verb for it.
          const bool saved = CameraList::isSaved(camera.get());
          consolePrint("camera%u.saved: %s\n", static_cast<unsigned>(n), saved ? "true" : "false");
          // 'connect' resolves a saved-catalog index, which is not the scan
          // list index. Report the mapping so a script does not pair or
          // connect a different body than the one it just listed.
          const int32_t savedIndex = CameraList::savedIndex(camera.get());
          consolePrint("camera%u.saved_index: %ld\n", static_cast<unsigned>(n),
                       static_cast<long>(savedIndex));
          consolePrint("camera%u.selected: %s\n", static_cast<unsigned>(n),
                       camera->isActive() ? "true" : "false");
        }
      } break;

      case Request::PAIR:
        // The Scan page row click, reached from the console. The row handler
        // activates the scan result and calls doConnect(); the save on a
        // successful registration is gated on the Scan menu name, which the
        // console scan never set because it never entered the page.
        //
        // The refusal prints rather than logs. It is the answer to a command a
        // script just typed, so it has to reach the console stream whatever the
        // log level is.
        if (!m_ScanListLive || (item.arg < 0)
            || (static_cast<size_t>(item.arg) >= CameraList::size())) {
          m_ConsoleResult = "no_scan_result";
          consolePrint("error: no scan result at index %ld\n", static_cast<long>(item.arg));
          break;
        }
        for (size_t n = 0; n < CameraList::size(); n++) {
          CameraList::get(n)->setActive(false);
        }
        m_ConnectContext.menuName = m_ScanStr;
        if (!beginPairing(static_cast<size_t>(item.arg), nullptr)) {
          // beginPairing refuses a camera that is already saved and opens the
          // same "Already saved" box the Scan row shows.
          m_ConsoleResult = "already_saved";
          consolePrint("error: camera is already saved\n");
          break;
        }
        m_ConsoleResult = "ok";
        consolePrint("pairing: %s\n", CameraList::get(item.arg)->getName().c_str());
        break;

      case Request::DELETE:
      {
        // The Delete page row click. CameraList::remove() also drops the BLE
        // bond, so this is the only correct way to forget a camera. remove()
        // rewrites the store but leaves the loaded list alone, so a whole
        // sweep needs one load and one refresh.
        reloadCameraList();
        if ((item.arg >= 0) && (static_cast<size_t>(item.arg) >= CameraList::size())) {
          m_ConsoleResult = "no_saved_camera";
          consolePrint("error: no saved camera at index %ld\n", static_cast<long>(item.arg));
          break;
        }

        unsigned deleted = 0;
        bool persisted = true;
        const auto snapshot = CameraList::savedSnapshot();
        for (size_t n = 0; n < snapshot.size(); n++) {
          if ((item.arg >= 0) && (n != static_cast<size_t>(item.arg))) {
            continue;
          }
          if (CameraList::remove(snapshot[n].get())) {
            consolePrint("deleted: %s\n", snapshot[n]->getName().c_str());
            deleted++;
          } else {
            persisted = false;
          }
        }
        m_ConsoleResult = persisted ? "ok" : "persistence_failed";
        consolePrint("count: %u\n", deleted);
        refreshDelete();
      } break;

      case Request::MULTI_SELECT:
      case Request::MULTI_DESELECT:
      {
        // The multi-connect checkbox followed by the Connect button, reached
        // from the console. saveMultiConnectSelection() serialises every active
        // flag and CameraList::load() clears them all, so the remembered set
        // has to be seeded back onto the list first or this drops the rest.
        reloadCameraList();
        if ((item.arg < 0) || (static_cast<size_t>(item.arg) >= CameraList::size())) {
          m_ConsoleResult = "no_saved_camera";
          consolePrint("error: no saved camera at index %ld\n", static_cast<long>(item.arg));
          break;
        }

        const bool select = item.request == Request::MULTI_SELECT;
        seedMultiConnectSelection();
        auto camera = CameraList::get(item.arg);
        if (select && (strlen(camera->getName().c_str()) >= Settings::MULTISELECT_NAME_MAX)) {
          m_ConsoleResult = "name_too_long";
          consolePrint("error: camera name is too long to store in a multi-connect selection\n");
          break;
        }
        if (select && !camera->isActive()) {
          // Reject before changing any flag. Noting it was full only after the
          // save lets the serializer keep the first MULTISELECT_MAX rows and
          // silently drop a different, already-selected camera.
          size_t selected = 0;
          for (size_t n = 0; n < CameraList::size(); n++) {
            if (CameraList::get(n)->isActive()) {
              selected++;
            }
          }
          if (selected >= Settings::MULTISELECT_MAX) {
            m_ConsoleResult = "selection_full";
            consolePrint("error: multi-connect selection is full, max %u\n",
                         static_cast<unsigned>(Settings::MULTISELECT_MAX));
            break;
          }
        }
        camera->setActive(select);
        const bool saved = saveMultiConnectSelection();
        if (!saved) {
          // The store did not take the edit. Put the live flags back on the
          // persisted set so the page and a later Connect agree with NVS.
          seedMultiConnectSelection();
        }
        const Settings::multiselect_t stored = Settings::load<Settings::MULTISELECT>();
        const bool persisted = multiConnectSelectionHas(stored, item.arg);
        m_ConsoleResult = saved ? "ok" : "persistence_failed";
        consolePrint("camera: %s\n", camera->getName().c_str());
        consolePrint("selected: %s\n", persisted ? "true" : "false");
        refreshMultiConnectPage();
      } break;

      case Request::MULTI_CLEAR:
      {
        // Clearing on the console task would leave the loaded active flags and
        // the drawn checkboxes set, and the next Connect press would write the
        // whole set straight back. Clear the flags here, then let the same
        // serialiser persist the empty result.
        reloadCameraList();
        for (size_t n = 0; n < CameraList::size(); n++) {
          CameraList::get(n)->setActive(false);
        }
        const bool saved = saveMultiConnectSelection();
        if (!saved) {
          seedMultiConnectSelection();
        }
        m_ConsoleResult = saved ? "ok" : "persistence_failed";
        refreshMultiConnectPage();
        size_t active = 0;
        for (size_t n = 0; n < CameraList::size(); n++) {
          if (CameraList::get(n)->isActive()) {
            active++;
          }
        }
        consolePrint("count: %u\n", static_cast<unsigned>(active));
      } break;

      case Request::PAGE:
      {
        // Read only. Page navigation by name exists only in the simulator
        // build, and this deliberately adds no second navigation mechanism.
        const lv_obj_t *current = lv_menu_get_cur_main_page(m_MainMenu.main);
        const char *name = (current == m_MainMenu.page) ? "Main" : "unknown";
        for (const auto &entry : m_Menu) {
          if (entry.second.page == current) {
            name = entry.first;
            break;
          }
        }
        m_ConsoleResult = "ok";
        consolePrint("page: %s\n", name);
      } break;

      case Request::INTERVAL:
        if (item.arg < 0) {
          const uint32_t now = tick();
          m_ConsoleResult = "ok";
          consolePrint("state: %s\n", intervalStateName(m_Intervalometer.m_State));
          consolePrint("remaining: %u\n", static_cast<unsigned>(m_IntervalometerRemaining.load()));
          // The deadline is a wrapping tick, so a frame that is already due
          // must read zero rather than the wrapped difference.
          consolePrint("next_ms: %lu\n",
                       static_cast<unsigned long>((m_IntervalCountdownActive
                                                   && !Time::deadlineReached(now, m_IntervalNext))
                                                      ? m_IntervalNext - now
                                                      : 0));
          // The live spinner values, not the stored ones. The UI reads the
          // Settings::INTERVAL struct once at construction, so a console read
          // of the store could disagree with what a Start would actually run.
          consolePrint("count: %u\n",
                       static_cast<unsigned>(m_Intervalometer.m_Count.m_SpinValue.m_Value));
          consolePrint("count_unit: %s\n", m_Intervalometer.m_Count.m_SpinValue.getUnitString());
          consolePrint(
              "delay_ms: %lu\n",
              static_cast<unsigned long>(m_Intervalometer.m_Delay.m_SpinValue.toMilliseconds()));
          consolePrint(
              "shutter_ms: %lu\n",
              static_cast<unsigned long>(m_Intervalometer.m_Shutter.m_SpinValue.toMilliseconds()));
          consolePrint("wait_ms: %lu\n", static_cast<unsigned long>(
                                             m_Intervalometer.m_Wait.m_SpinValue.toMilliseconds()));
          break;
        }
        // Stop synthesizes a click, and that click sends CMD_SHUTTER_RELEASE
        // and navigates off the run page. Neither is harmless when no run is
        // in progress: it would release a shutter a script is deliberately
        // holding and move the UI out from under it.
        if (!item.arg && (m_IntervalometerState.load() == Intervalometer::STATE_IDLE)) {
          m_ConsoleResult = "not_running";
          consolePrint("error: not running\n");
          break;
        }
        if (item.arg) {
          if (m_DisplayConsole) {
            m_ConsoleResult = "console_mode";
            consolePrint("error: intervalometer needs the GUI display mode\n");
            break;
          }
          // The published state is set to WAIT by the Start click before the
          // first timer tick, so this also covers a second Start queued behind
          // the first one.
          const uint8_t state = m_IntervalometerState.load();
          if ((state == Intervalometer::STATE_WAIT) || (state == Intervalometer::STATE_SHUTTER_OPEN)
              || (state == Intervalometer::STATE_DELAY)) {
            m_ConsoleResult = "already_running";
            consolePrint("error: intervalometer is already running\n");
            break;
          }
        }
        // Send the real button event rather than reproducing its body. The
        // load-page callback is registered after the click callback, so one
        // synthetic click starts the run and then navigates to the run page,
        // in that order.
        if ((item.arg ? m_IntervalStart : m_IntervalStop) == nullptr) {
          m_ConsoleResult = "no_button";
          consolePrint("error: no intervalometer button\n");
          break;
        }
        lv_obj_send_event(item.arg ? m_IntervalStart : m_IntervalStop, LV_EVENT_CLICKED, nullptr);
        m_ConsoleResult = "ok";
        consolePrint("interval: %s\n", item.arg ? "started" : "stopped");
        break;

      case Request::BULB:
        if (item.arg > 0) {
          if (m_DisplayConsole) {
            m_ConsoleResult = "console_mode";
            consolePrint("error: bulb exposure needs the GUI display mode\n");
            break;
          }
          const uint8_t state = m_IntervalometerState.load();
          if ((state == Intervalometer::STATE_WAIT) || (state == Intervalometer::STATE_SHUTTER_OPEN)
              || (state == Intervalometer::STATE_DELAY)) {
            m_ConsoleResult = "interval_running";
            consolePrint("error: stop the intervalometer before starting a bulb exposure\n");
            break;
          }
        }
        if (item.arg < 0) {
          const uint32_t now = tick();
          const bool running = m_Bulb.m_State == Bulb::STATE_RUNNING;
          m_ConsoleResult = "ok";
          consolePrint("state: %s\n", bulbStateName(m_Bulb.m_State));
          // bulbRefresh() clamps the same wrapping deadline the same way.
          consolePrint(
              "remaining_ms: %lu\n",
              static_cast<unsigned long>(
                  (running && !Time::deadlineReached(now, m_BulbEnd)) ? m_BulbEnd - now : 0));
          consolePrint("duration_ms: %lu\n",
                       static_cast<unsigned long>(m_Bulb.m_Duration.m_SpinValue.toMilliseconds()));
          break;
        }
        // Both buttons carry behaviour beyond the start and stop helpers: Start
        // is followed by the load-page callback that navigates to the run page,
        // and Stop restarts a finished exposure, releases the shutter and
        // clicks the header back button. Send the real events so neither is a
        // second implementation.
        //
        // The Stop button restarting on STATE_DONE is exactly why stop needs a
        // state gate: a synthetic click on a finished exposure would start a
        // new one.
        if (!item.arg && (m_Bulb.m_State != Bulb::STATE_RUNNING)) {
          m_ConsoleResult = "not_running";
          consolePrint("error: not running\n");
          break;
        }
        if ((item.arg ? m_BulbStart : m_BulbStop) == nullptr) {
          m_ConsoleResult = "no_button";
          consolePrint("error: no bulb button\n");
          break;
        }
        lv_obj_send_event(item.arg ? m_BulbStart : m_BulbStop, LV_EVENT_CLICKED, nullptr);
        m_ConsoleResult = "ok";
        consolePrint("bulb: %s\n", item.arg ? "started" : "stopped");
        break;

      case Request::DISPLAY_BRIGHTNESS:
      {
        // The Display page slider spans m_MinimumBrightness to 240 in steps of
        // m_BrightnessSteps, and those bounds are a board fact the console task
        // cannot see. Below the minimum the panel is black and a persisted
        // black panel needs a reflash to undo, so refuse rather than clamp
        // silently, and report the range so a script can read it.
        const uint8_t maximum = m_BrightnessSteps * (m_BrightnessSteps - 1);
        if (item.arg < 0) {
          m_ConsoleResult = "ok";
          consolePrint("mode: %s\n", m_DisplayConsole ? "console" : "gui");
          consolePrint("brightness: %u\n", Settings::load<Settings::BRIGHTNESS>());
          consolePrint("brightness_min: %u\n", m_MinimumBrightness);
          consolePrint("brightness_max: %u\n", maximum);
          consolePrint("inactivity: %u\n", Settings::load<Settings::INACTIVITY>());
          consolePrint("display_off: %u\n", Settings::load<Settings::DISPLAY_OFF>());
          break;
        }
        if ((item.arg < m_MinimumBrightness) || (item.arg > maximum)) {
          m_ConsoleResult = "range";
          consolePrint("error: expected %u-%u\n", m_MinimumBrightness, maximum);
          break;
        }
        // Same pair of calls the slider makes: apply live, then persist. A
        // plain 'settings set brightness' only persists.
        Display::setBrightness(static_cast<uint8_t>(item.arg));
        Settings::save<Settings::BRIGHTNESS>(static_cast<uint8_t>(item.arg));
        const bool persisted =
            Settings::load<Settings::BRIGHTNESS>() == static_cast<uint8_t>(item.arg);
        m_ConsoleResult = persisted ? "ok" : "persistence_failed";
        consolePrint("brightness: %ld\n", static_cast<long>(item.arg));
      } break;

      case Request::BACK:
      {
        // The Timer Run page deliberately disables its back button: leaving it
        // does not pause the intervalometer. navigateBack() force-enables the
        // button, so a scripted Back would hide a running run and its Stop
        // control. Refuse instead and make the script stop the run first.
        const uint8_t state = m_IntervalometerState.load();
        const bool running = (state == Intervalometer::STATE_WAIT)
                             || (state == Intervalometer::STATE_SHUTTER_OPEN)
                             || (state == Intervalometer::STATE_DELAY);
        if (running
            && (lv_menu_get_cur_main_page(m_MainMenu.main)
                == m_Menu.at(m_IntervalometerRunStr).page)) {
          m_ConsoleResult = "interval_running";
          consolePrint("error: stop the intervalometer before leaving\n");
          break;
        }
        // navigateBack() is the header back button plus the two things the
        // button press implies on a real device: it force-enables the button
        // and returns the input to MENU mode.
        navigateBack();
        m_ConsoleResult = "ok";
        consolePrint("page: back\n");
      } break;

      case Request::POWER_OFF:
        m_ConsoleResult = "ok";
        doPowerOff();
        break;

      case Request::GPS_RELOAD:
        GPS::getInstance().reloadSetting();
        if (m_Status.gpsExtrapolate != nullptr) {
          const uint8_t hold = Settings::load<Settings::GPS_HOLD>();
          if ((hold == 0) || (hold > GPS::HOLD_MAX)) {
            lv_obj_add_state(m_Status.gpsExtrapolate, LV_STATE_DISABLED);
          } else {
            lv_obj_remove_state(m_Status.gpsExtrapolate, LV_STATE_DISABLED);
          }
        }
        break;

      case Request::SD_RELOAD:
        GPS::getInstance().reloadLogSettings();
        SD::getInstance().request(SD::request_t::RELOAD);
        break;

      case Request::GPS_POWER:
        if (item.arg == 0) {
          Platform::getInstance().waitGpsRailHold();
        }
        GPS::setRailPower(item.arg != 0);
        break;

      case Request::IR_RELOAD:
        updateIRMenuVisibility();
        break;

      case Request::FEEDBACK_RELOAD:
        Feedback::getInstance().reload();
        break;

      case Request::FEEDBACK_TEST:
        // Runs here because signal() touches the LVGL feedback timer.
        Feedback::getInstance().signal(static_cast<Feedback::event_t>(item.arg), true);
        break;

      case Request::CAMERA_PAIRING:
        m_ConnectContext.ui->startPairingTimer();
        m_ConnectContext.ui->showCameraPairing(item.camera);
        break;

#if defined(FURBLE_CONSOLE)
      case Request::PERF:
#if defined(CONFIG_LV_USE_PERF_MONITOR)
      {
        lv_display_t *display = lv_display_get_default();
        if (display == nullptr) {
          printf("error: no LVGL display\n");
          break;
        }

        if (item.arg < 0) {
          lv_sysmon_performance_dump(display);
          const auto &perf = display->perf_sysmon_info.calculated;
          printf("lvgl.fps: %lu\n", static_cast<unsigned long>(perf.fps));
          printf("lvgl.cpu_pct: %lu\n", static_cast<unsigned long>(perf.cpu));
          printf("lvgl.render_avg_ms: %lu\n", static_cast<unsigned long>(perf.render_avg_time));
          printf("lvgl.flush_avg_ms: %lu\n", static_cast<unsigned long>(perf.flush_avg_time));
        } else if (item.arg != 0) {
          lv_sysmon_show_performance(display);
          printf("lvgl.overlay: on\n");
        } else {
          lv_sysmon_hide_performance(display);
          printf("lvgl.overlay: off\n");
        }
        break;
      }
#else
        printf("error: LVGL performance monitor is not enabled\n");
        break;
#endif
      case Request::AUDIT:
        UIAudit::dump(lv_screen_active());
        break;
#endif

      case Request::POWER_RELOAD:
        m_ConnectContext.ui->reloadPowerPolicies();
        break;
#if !defined(FURBLE_NO_DISPLAY)
      case Request::DISPLAY_MODE:
        setDisplayMode(static_cast<uint8_t>(item.arg));
        break;
#endif
    }

    if (m_ConsoleResult != nullptr) {
      consolePrint("result: %s\n", m_ConsoleResult);
    }
#if defined(FURBLE_CONSOLE)
    if (item.state != nullptr) {
      item.state->token = m_ConsoleResult;
      xSemaphoreGive(item.state->done);
      item.state->release();
    }
#endif
    queued = nullptr;
  }
}

void UI::drainRequests(void) {
  request_t *queued = nullptr;
  while (xQueueReceive(m_RequestQueue, static_cast<void *>(&queued), 0) == pdTRUE) {
    const std::unique_ptr<request_t> owned(queued);
#if defined(FURBLE_CONSOLE)
    if (owned->state != nullptr) {
      owned->state->token = "cancelled";
      xSemaphoreGive(owned->state->done);
      owned->state->release();
    }
#endif
  }
}

void UI::shutdown(void) {
  if (m_RequestQueue == nullptr) {
    return;
  }
  drainRequests();
  vQueueDelete(m_RequestQueue);
  m_RequestQueue = nullptr;
}

bool UI::beginPairing(size_t index, lv_event_t *e) {
  if (index >= CameraList::size()) {
    return false;
  }

  auto camera = CameraList::get(index);
  if (camera == nullptr) {
    return false;
  }

  if (CameraList::isSaved(camera.get())) {
    // Pairing a camera that is already saved cannot replace its entry when the
    // body advertises a resolvable private address: the address moved, so a
    // second record appears for one camera and the saved reconnect picks
    // whichever the index happens to hold. Refuse and say why, rather than
    // starting a connect that quietly makes the list worse.
    ESP_LOGW(LOG_TAG, "'%s' is already saved, refusing to pair it again",
             camera->getName().c_str());
    char text[160];
    // Same "<camera>: <instruction>" shape as the other two boxes, and the same
    // stand-in for a camera that advertised no name: the split gives the name a
    // line of its own, so a raw empty name opens the box with a blank line.
    std::snprintf(text, sizeof(text), "%s: already saved. Connect it, or delete it to pair again.",
                  camera->getDisplayName().c_str());
    m_ConnectContext.ui->showConnectError("Already saved", text);
    return false;
  }

  camera->setActive(true);
  doConnect(e);
  return true;
}

void UI::doConnect(lv_event_t *e) {
  auto &control = Control::getInstance();

  m_ConnectContext.feedbackConnected = false;
  // A fresh connect starts without a session, so the initial progress box owns
  // the screen until the first link goes active.
  m_ConnectContext.sessionEstablished = false;

  // Force the progress box to relabel on the first tick of this connect: the
  // widgets are reused across connects, so clear the guard cache.
  m_ConnectContext.connectingName.clear();
  m_ConnectContext.connectProgress = -1;

  // activate selected cameras. addActive() admits each new target to the
  // memory governor before allocating it.
  for (size_t n = 0; n < CameraList::size(); n++) {
    auto camera = CameraList::get(n);
    if (camera->isActive()) {
      control.addActive(camera);
    }
  }

  const bool resume = m_ConnectContext.ui->m_Intervalometer.hasResume();
  control.connectAll(resume ? false : Settings::load<Settings::RECONNECT>(),
                     resume ? Control::RESUME_RETRY_GAP_MS : 0);
  // Mark the request before the timer can run: the control task publishes
  // STATE_CONNECT asynchronously, so the first tick may still see idle.
  m_ConnectContext.connectRequested = true;
  m_ConnectContext.connectRequestedAt = lv_tick_get();
  lv_timer_ready(m_ConnectTimer);
  lv_timer_resume(m_ConnectTimer);

  menu_t &menu = m_Menu.at(m_ConnectedStr);
  lv_menu_set_page(m_MainMenu.main, menu.page);
}

void UI::doDisconnect(void) {
#if defined(FURBLE_SIM)
  g_simDisconnectCalls++;
#endif
  // The user is tearing the session down, so any queued connect request is moot
  // and must not hold the timer open.
  m_ConnectContext.connectRequested = false;
  lv_timer_pause(m_ConnectTimer);
  if (m_CamerasTimer != nullptr) {
    lv_timer_pause(m_CamerasTimer);
  }

  // The session is being torn down: forget it and drop the reconnecting
  // indicator so it never lingers on the next connect.
  m_ConnectContext.sessionEstablished = false;
  showStatusIcon(m_ConnectContext.ui->m_Status.reconnectingIcon, false);
  m_ConnectContext.ui->updateRemoteReconnect(false);

  if (m_ConnectContext.feedbackConnected) {
    Feedback::getInstance().signal(Feedback::DISCONNECTED);
    m_ConnectContext.feedbackConnected = false;
  }

  // release a held bulb exposure before the connection goes away
  m_ConnectContext.ui->bulbStop();

  Scan::getInstance().stop();
  Control::getInstance().disconnect();
  m_ConnectContext.connectingCamera.reset();
  m_ConnectContext.connectingGeneration = Control::getInstance().getConnectingCameraGeneration();

  // The shutter page is gone, drop blind remote so buttons wake the screen.
  m_ConnectContext.ui->m_ControlMode = ControlMode::MENU;

  lv_obj_add_flag(m_ConnectContext.messageBox, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(m_MainMenu.main, LV_OBJ_FLAG_HIDDEN);

  // Every teardown returns to Main, including Cancel and terminal connect
  // failure. Restore the physical-button indicators hidden by the modal.
  m_ConnectContext.ui->displayNavigationBar(true);

  lv_menu_clear_history(m_MainMenu.main);
  lv_menu_set_page(m_MainMenu.main, m_MainMenu.page);
  menu_t &connect = m_Menu.at(m_ConnectStr);
  lv_group_focus_obj(connect.button);
  dropSessionImages();
}

void UI::updateCameraRow(lv_obj_t *label, Camera *camera, Control::state_t state) {
  const bool connected = camera->isConnected();
  char status[32];

  switch (state) {
    case Control::STATE_CONNECTING:
      if (connected) {
        snprintf(status, sizeof(status), "connected");
      } else {
        snprintf(status, sizeof(status), "reconnecting %u%%",
                 static_cast<unsigned>(camera->getConnectProgress()));
      }
      break;
    case Control::STATE_CONNECT:
      snprintf(status, sizeof(status), connected ? "connected" : "reconnecting");
      break;
    case Control::STATE_CONNECT_FAILED:
      snprintf(status, sizeof(status), connected ? "connected" : "lost");
      break;
    case Control::STATE_ACTIVE:
      snprintf(status, sizeof(status), connected ? "connected" : "reconnecting");
      break;
    case Control::STATE_DISCONNECTING:
      snprintf(status, sizeof(status), "disconnecting");
      break;
    case Control::STATE_IDLE:
      snprintf(status, sizeof(status), "idle");
      break;
  }

  // No live RSSI here. NimBLEClient::getRssi() is a blocking HCI round trip
  // and must not run on the render task. RSSI returns via the cached
  // connection statistics snapshot from PR #24 once that merges.
  char text[128];
  snprintf(text, sizeof(text), "%s   %s", camera->getName().c_str(), status);

  if (strcmp(lv_label_get_text(label), text) != 0) {
    lv_label_set_text(label, text);
  }
}

void UI::rebuildCamerasPage(menu_t &menu) {
  // Deliberately unlocked. Every caller (the page-change dispatch and the
  // camerasUpdate timer) already runs inside lv_task_handler() with m_Mutex
  // held by UI::task, and std::mutex is not recursive. Scan events are drained
  // on this task before they reach updateItems.
  lv_obj_clean(menu.page);

  auto &control = Control::getInstance();
  // Strong camera references, not raw Target pointers: a pairing cancellation
  // can retire a target on the control task between the snapshot and this
  // render pass, and the next drain would free it.
  const auto cameras = control.getTargetCameras();
  const auto state = control.getState();
  for (const auto &camera : cameras) {
    lv_obj_t *label = lv_label_create(menu.page);
    lv_obj_set_width(label, LV_PCT(100));
    // Not a circular scroll, which would invalidate the row on every tick.
    // With the default content height LVGL adds dots only when the text is
    // taller than the label, which never happens here, so the name wraps in
    // full; ui.cut_labels proves no row is cut.
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    updateCameraRow(label, camera.get(), state);
  }
  // The composed camera name plus the status word wraps onto a second line,
  // which can reach the right indicator the Stick boards float over the page.
  // The shared band reservation narrows only the rows level with it. Do not
  // also pad the label: that reserved the column twice and left the 80 px
  // panel a text box too narrow for one word. The timer rebuild needs this call
  // too, because it does not pass through the page load event.
  reserveLegendColumns(menu.page);
}

void UI::camerasUpdate(lv_timer_t *timer) {
  auto *menu = static_cast<menu_t *>(lv_timer_get_user_data(timer));
  auto &control = Control::getInstance();

  // Self-pause outside STATE_ACTIVE. Camera::connect() holds the Camera
  // mutex for the whole attempt, so isConnected() below would block the
  // render task if a tick lands between a drop and connectTimerHandler
  // noticing. getState() only takes the state mutex and never blocks.
  if (control.getState() != Control::STATE_ACTIVE) {
    lv_timer_pause(timer);
    return;
  }

  const auto cameras = control.getTargetCameras();

  if (lv_obj_get_child_count(menu->page) != cameras.size()) {
    rebuildCamerasPage(*menu);
    return;
  }

  const auto state = control.getState();
  size_t n = 0;
  for (const auto &camera : cameras) {
    lv_obj_t *label = lv_obj_get_child(menu->page, n);
    updateCameraRow(label, camera.get(), state);
    n++;
  }
}

void UI::addCamerasMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_CamerasStr, &icon_linked_camera, true, parent);

  // The timer only runs while the page is visible. The page-change dispatch
  // in addMainMenu resumes and pauses it, following m_DiagnosticsTimer.
  m_CamerasTimer = lv_timer_create(camerasUpdate, 1000, &menu);
  lv_timer_pause(m_CamerasTimer);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addLevelMenu(const menu_t &parent) {
  // The bullseye icon matches the spirit level's centre target, so the Level
  // entry reads at a glance and is no longer the only iconless Connected item.
  menu_t &menu = addMenu(m_LevelStr, &icon_adjust, true, parent);

  m_Level.root = m_Root;

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(cont, 4, LV_PART_MAIN);
  lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);

  // Base panel size, portrait. applyLevelRotation reflows the widgets from these.
  m_Level.baseWidth = m_Width;
  m_Level.baseHeight = m_Height;
  m_Level.rotation = 0;

  // One row of numeric readouts at the very top, split left and right: roll in
  // the left half, pitch in the right half, both in the compact 12 px font with
  // a degree glyph. A single row keeps the text to one line height so the circle
  // below gets the rest of the panel. The older stacked rows pushed the circle
  // up under the header where it was clipped.
  lv_obj_t *values = lv_obj_create(cont);
  lv_obj_set_width(values, LV_PCT(100));
  lv_obj_set_height(values, LV_SIZE_CONTENT);
  lv_obj_set_layout(values, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(values, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(values, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(values, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_column(values, 2, LV_PART_MAIN);
  lv_obj_clear_flag(values, LV_OBJ_FLAG_SCROLLABLE);

  m_Level.roll = lv_label_create(values);
  lv_obj_set_width(m_Level.roll, LV_PCT(50));
  lv_obj_set_style_text_font(m_Level.roll, &lv_font_montserrat_12, LV_PART_MAIN);
  lv_obj_set_style_text_align(m_Level.roll, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_label_set_long_mode(m_Level.roll, LV_LABEL_LONG_WRAP);
  lv_label_set_text(m_Level.roll, "R: --");
  m_Level.pitch = lv_label_create(values);
  lv_obj_set_width(m_Level.pitch, LV_PCT(50));
  lv_obj_set_style_text_font(m_Level.pitch, &lv_font_montserrat_12, LV_PART_MAIN);
  lv_obj_set_style_text_align(m_Level.pitch, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_label_set_long_mode(m_Level.pitch, LV_LABEL_LONG_WRAP);
  lv_label_set_text(m_Level.pitch, "P: --");

  // The circle and the side tube live in a container that grows to fill the
  // space under the readout row. Centring the visible readout in this container
  // leaves a symmetric margin, so the bullseye is never jammed under the header.
  lv_obj_t *middle = lv_obj_create(cont);
  lv_obj_set_width(middle, LV_PCT(100));
  lv_obj_set_flex_grow(middle, 1);
  lv_obj_set_layout(middle, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(middle, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(middle, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(middle, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(middle, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(middle, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_clear_flag(middle, LV_OBJ_FLAG_SCROLLABLE);

  // The circle bubble is the primary flat readout. Its diameter is settled by
  // applyLevelRotation, which fits it inside the middle container.
  m_Level.surface = lv_obj_create(middle);
  lv_obj_clear_flag(m_Level.surface, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(m_Level.surface, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(m_Level.surface, LV_OPA_10, LV_PART_MAIN);
  lv_obj_set_style_border_width(m_Level.surface, 2, LV_PART_MAIN);
  lv_obj_set_style_border_color(m_Level.surface, lv_palette_main(LV_PALETTE_GREY), LV_PART_MAIN);

  // Fixed centre target ring, the "level" mark. It is hollow and never moves, so
  // the moving bubble is read against it and the two are always distinct. The
  // filled bubble nests inside the ring when the device is level.
  m_Level.target = lv_obj_create(m_Level.surface);
  lv_obj_set_size(m_Level.target, 22, 22);
  lv_obj_set_style_radius(m_Level.target, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(m_Level.target, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(m_Level.target, 2, LV_PART_MAIN);
  lv_obj_set_style_border_color(m_Level.target, lv_palette_main(LV_PALETTE_GREEN), LV_PART_MAIN);
  lv_obj_clear_flag(m_Level.target, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_center(m_Level.target);

  m_Level.bubble = lv_obj_create(m_Level.surface);
  lv_obj_set_size(m_Level.bubble, 16, 16);
  lv_obj_set_style_radius(m_Level.bubble, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_color(m_Level.bubble, lv_palette_main(LV_PALETTE_BLUE), LV_PART_MAIN);
  lv_obj_set_style_border_width(m_Level.bubble, 0, LV_PART_MAIN);
  lv_obj_center(m_Level.bubble);

  // Side view bubble tube: a classic linear spirit level held against a wall.
  // The bubble slides left and right with roll only. It is only shown when the
  // page is flipped onto its side, so it stays hidden in the flat portrait view.
  m_Level.sideTube = lv_obj_create(middle);
  lv_obj_set_size(m_Level.sideTube, 48, 20);
  lv_obj_clear_flag(m_Level.sideTube, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(m_Level.sideTube, 10, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(m_Level.sideTube, LV_OPA_10, LV_PART_MAIN);
  lv_obj_set_style_border_width(m_Level.sideTube, 2, LV_PART_MAIN);
  lv_obj_set_style_border_color(m_Level.sideTube, lv_palette_main(LV_PALETTE_GREY), LV_PART_MAIN);
  lv_obj_set_style_pad_all(m_Level.sideTube, 0, LV_PART_MAIN);

  m_Level.sideBubble = lv_obj_create(m_Level.sideTube);
  lv_obj_set_size(m_Level.sideBubble, 14, 14);
  lv_obj_set_style_radius(m_Level.sideBubble, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_color(m_Level.sideBubble, lv_palette_main(LV_PALETTE_BLUE), LV_PART_MAIN);
  lv_obj_set_style_border_width(m_Level.sideBubble, 0, LV_PART_MAIN);
  lv_obj_center(m_Level.sideBubble);

  // Gesture hint for the auto-rotate behaviour, pinned at the bottom. It is not
  // focusable, so the encoder never lands on it. It is only shown in the flat
  // portrait view.
  m_Level.hint = lv_label_create(cont);
  lv_obj_set_width(m_Level.hint, LV_PCT(100));
  lv_obj_set_style_text_font(m_Level.hint, &lv_font_montserrat_12, LV_PART_MAIN);
  lv_obj_set_style_text_align(m_Level.hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_label_set_long_mode(m_Level.hint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(m_Level.hint, "Tilt on side to rotate");

  // Settle the portrait layout: size the circle, hide the side tube, show hint.
  applyLevelRotation(&m_Level, 0);

  // the main menu page dispatch resumes and pauses this timer
  m_LevelTimer = lv_timer_create(levelUpdate, 50, &m_Level);
  lv_timer_pause(m_LevelTimer);

  if (!imuEnabledForUI()) {
    lv_obj_add_flag(menu.button, LV_OBJ_FLAG_HIDDEN);
  }
}

void UI::levelUpdate(lv_timer_t *timer) {
  auto *level = static_cast<level_t *>(lv_timer_get_user_data(timer));

  // Keep the display awake while the level page is open. The inactivity dim is
  // gated on LVGL activity, so resetting it every tick holds the screen on. The
  // level timer only runs while the page is shown, so leaving the page stops the
  // resets and normal dim resumes with no extra bookkeeping.
  lv_display_trigger_activity(NULL);

  float accel[3];
  std::lock_guard<imu_mutex_t> imuLock(g_IMUMutex);
#if defined(FURBLE_SIM)
  // The simulator has no sensor, so read the injected IMU state through the same
  // enabled, update and getAccel surface the firmware uses. A scenario drives
  // the orientation and the real filter, sensitivity and rotation logic below
  // runs unchanged.
  if (!Furble::Sim::imuEnabled()) {
    return;
  }
  Furble::Sim::imuUpdate();
  if (!Furble::Sim::imuGetAccel(&accel[0], &accel[1], &accel[2])) {
    return;
  }
#else
  if (!imuSensorEnabledForUI()) {
    return;
  }

  M5.Imu.update();
  if (!M5.Imu.getAccel(&accel[0], &accel[1], &accel[2])) {
    return;
  }
#endif

  applyLevelSample(level, accel);
}

int32_t UI::levelDiameter(int32_t width, int32_t height) {
  // Reserve vertical room for the two stacked value labels and the gesture hint
  // so the circle never pushes them off a narrow panel. The circle stays square.
  constexpr int32_t verticalReserve = 96;
  int32_t diameter = std::min(width - 16, height - verticalReserve);
  return std::max<int32_t>(40, diameter);
}

void UI::applyLevelRotation(level_t *level, int32_t rotation) {
  lv_display_t *display = lv_display_get_default();
  // Capture this before the widget reflow below overwrites level->rotation. The
  // panel rotation and the forced full repaint only run when the orientation
  // actually changes.
  const bool orientationChanged = (rotation != level->rotation);
  // On the real StickS3 the LVGL software rotation path corrupts the screen: it
  // rotates pixels in the draw buffer but does not coordinate with the panel DMA
  // flush, so a rotated frame tears against the old stride and only recovers when
  // the device is held flat again. Rotate the panel controller instead and swap
  // the LVGL logical resolution, which keeps the DMA engine writing a
  // consistently oriented framebuffer. Drain any in-flight flush first.
  //
  // The full invalidate and synchronous repaint do NOT happen here. They run at
  // the end of this function, after the widgets and the button overlay have been
  // reflowed to the new geometry. Repainting here (the earlier bug) forced the
  // one guaranteed full-screen pass while the level container and the screen
  // children were still laid out at the portrait width, so only the left ~135 px
  // of the 240 px landscape panel was ever written and the far side kept its
  // pre-rotation pixels. The periodic bubble updates that follow only invalidate
  // small regions, so the right half never recovered.
  //
  // The SDL M5GFX framebuffer implements the same panel-rotation API. Keep the
  // simulator on this path too: LVGL software rotation previously let its
  // logical width grow to 240 while the simulated panel remained 135 pixels
  // wide. Captures silently cropped the far half, including the moving bubble.
  // Matching the firmware path makes panel geometry and complete rotated-frame
  // capture testable on the host. Physical DMA still needs an on-device check.
  if (display != nullptr && orientationChanged) {
    if (Display::ready()) {
      // Captured once at build time while the panel is in its portrait default.
      static const uint8_t baseRotation = Display::screen().getRotation();
      Display::screen().waitDMA();
      if (rotation == 0) {
        Display::screen().setRotation(baseRotation);
      } else {
        const uint8_t step = (rotation == 90) ? 1 : 3;
        Display::screen().setRotation((baseRotation + step) & 0x03);
      }
    }
    if (rotation == 0) {
      lv_display_set_resolution(display, level->baseWidth, level->baseHeight);
    } else {
      lv_display_set_resolution(display, level->baseHeight, level->baseWidth);
    }
  }

  // Landscape swaps the panel width and height. The value labels stay on both
  // orientations, the circle is the flat readout, the tube is the side readout.
  const bool landscape = (rotation != 0);
  const int32_t effWidth = landscape ? level->baseHeight : level->baseWidth;
  const int32_t effHeight = landscape ? level->baseWidth : level->baseHeight;

  // lv_win_create snapshots its parent's pixel dimensions instead of using
  // percentages. Resize the root window whenever the level changes the display
  // resolution. Without this, the panel becomes 240x135 but every page remains
  // 135 pixels wide, clipping the landscape tube and its moving bubble.
  if (level->root != nullptr) {
    lv_obj_set_size(level->root, effWidth, effHeight);
  }

  if (landscape) {
    lv_obj_add_flag(level->surface, LV_OBJ_FLAG_HIDDEN);
    if (level->hint != nullptr) {
      lv_obj_add_flag(level->hint, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(level->sideTube, LV_OBJ_FLAG_HIDDEN);
    int32_t tubeWidth = std::clamp<int32_t>(effWidth - 24, 48, effWidth);
    lv_obj_set_size(level->sideTube, tubeWidth, 20);
  } else {
    lv_obj_remove_flag(level->surface, LV_OBJ_FLAG_HIDDEN);
    if (level->hint != nullptr) {
      lv_obj_remove_flag(level->hint, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_add_flag(level->sideTube, LV_OBJ_FLAG_HIDDEN);
    int32_t diameter = levelDiameter(effWidth, effHeight);
    lv_obj_set_size(level->surface, diameter, diameter);
  }

  level->rotation = rotation;

  // Settle the whole screen to the new geometry before any repaint. The panel
  // rotation swapped the LVGL resolution, which resized the active screen, but
  // the descendant layout is only recomputed on demand. Force it now so every
  // widget, the menu header and the level container describe the rotated width
  // when the forced repaint below runs.
  lv_obj_t *screen = lv_screen_active();
  if (screen != nullptr) {
    lv_obj_update_layout(screen);
  }

  // Re-anchor the floating physical-button indicators to the rotated screen
  // edges. They align against the screen, whose size just changed, so without a
  // fresh align they stay pinned to the old portrait corners and sit in the
  // wrong place in landscape. Re-applying the alignment reads the live rotated
  // resolution and lands them on the correct edges.
  if (level->navLeft != nullptr) {
    lv_obj_align(level->navLeft, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_align(level->navOK, LV_ALIGN_BOTTOM_MID, 0, 0);
    // Same placement rule as the boot alignment in UI::UI().
    if (legendPlacement() == Settings::LEGEND_BOTTOM) {
      lv_obj_align(level->navRight, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    } else {
      lv_obj_align(level->navRight, LV_ALIGN_RIGHT_MID, 0, level->navRightYOffset);
    }
  }

  // Settle the level page container so the next sample reads real bubble
  // geometry. The circle sits inside the growing middle container, so reflow
  // from the outer menu container (the middle's parent) to size every widget.
  lv_obj_t *middle = lv_obj_get_parent(level->surface);
  lv_obj_t *cont = (middle != nullptr) ? lv_obj_get_parent(middle) : nullptr;
  if (cont != nullptr) {
    lv_obj_update_layout(cont);
  }

  // The floating legend was re-anchored against the swapped resolution above.
  // Its cached band is in panel coordinates, so refresh it before the repaint
  // and before any later page uses the band for row widths.
  measureLegendBand(level->navRight);

  // The panel, the LVGL resolution, every widget and the button overlay now all
  // describe the new orientation. Force one synchronous full repaint so the
  // entire rotated width is written in a single pass, then drain the DMA so the
  // resynchronised framebuffer is fully out before the page continues.
  if (display != nullptr && orientationChanged) {
    lv_obj_invalidate(screen);
    lv_refr_now(display);
    Display::waitDMA();
  }
}

void UI::applyLevelSample(level_t *level, const float accel[3]) {
  constexpr float alpha = 0.2f;
  if (!level->filterReady) {
    std::copy(accel, accel + 3, std::begin(level->accel));
    level->filterReady = true;
  } else {
    for (size_t index = 0; index < 3; index++) {
      level->accel[index] = (alpha * accel[index]) + ((1.0f - alpha) * level->accel[index]);
    }
  }

  constexpr float radiansToDegrees = 57.2957795f;
  float roll = std::atan2(level->accel[1], level->accel[2]) * radiansToDegrees;
  float pitch = std::atan2(-level->accel[0], std::sqrt((level->accel[1] * level->accel[1])
                                                       + (level->accel[2] * level->accel[2])))
                * radiansToDegrees;

  // Sensitivity. The circle is for finding exact level, so a small tilt must
  // move the bubble a lot. A tilt of +/-fullScaleTilt reaches the rim, far
  // tighter than the old +/-45 deg, and a sub-unity exponent adds extra gain
  // close to centre so tiny deviations from level stay clearly visible.
  constexpr float fullScaleTilt = 15.0f;
  constexpr float responseExponent = 0.6f;
  auto shape = [](float degrees) -> float {
    float normalized = std::clamp(degrees / fullScaleTilt, -1.0f, 1.0f);
    float magnitude = std::pow(std::fabs(normalized), responseExponent);
    return std::copysign(magnitude, normalized);
  };
  float rollShaped = shape(roll);
  float pitchShaped = shape(pitch);

  // Auto-rotate. When the device is laid on its side the page flips to landscape
  // and shows the linear tube instead of the circle. Hysteresis stops it flapping
  // at the boundary: enter a side past 60 deg, return to flat below 45 deg, hold
  // the current orientation in the band between. The sign of the roll picks the
  // side. The rotation is scoped to this page and reset to 0 on page exit.
  constexpr float rotateEnter = 60.0f;
  constexpr float rotateExit = 45.0f;
  float rollMagnitude = std::fabs(roll);
  int32_t desiredRotation = level->rotation;
  if (rollMagnitude >= rotateEnter) {
    desiredRotation = (roll > 0.0f) ? 90 : 270;
  } else if (rollMagnitude < rotateExit) {
    desiredRotation = 0;
  }
  if (desiredRotation != level->rotation) {
    applyLevelRotation(level, desiredRotation);
  }

  // content width excludes the surface border and padding
  int32_t contentDiameter = lv_obj_get_content_width(level->surface);
  int32_t bubbleDiameter = lv_obj_get_width(level->bubble);
  int32_t maxOffset = std::max<int32_t>(0, ((contentDiameter - bubbleDiameter) / 2) - 4);
  // the bubble keeps its centre alignment, the position is a delta from centre
  int32_t bubbleX = static_cast<int32_t>(std::round(rollShaped * maxOffset));
  int32_t bubbleY = static_cast<int32_t>(std::round(pitchShaped * maxOffset));

  if ((level->bubbleX != bubbleX) || (level->bubbleY != bubbleY)) {
    level->bubbleX = bubbleX;
    level->bubbleY = bubbleY;
    // Preserve the center anchor and use the computed values as offsets.
    lv_obj_align(level->bubble, LV_ALIGN_CENTER, bubbleX, bubbleY);
  }

  // Side view tube tracks roll only, with the same sensitivity curve.
  if (level->sideTube != nullptr) {
    int32_t tubeWidth = lv_obj_get_content_width(level->sideTube);
    int32_t sideBubbleWidth = lv_obj_get_width(level->sideBubble);
    int32_t sideMax = std::max<int32_t>(0, ((tubeWidth - sideBubbleWidth) / 2) - 2);
    // In side mode the useful reference is the selected wall orientation,
    // not flat (0 degrees). This keeps a perfectly vertical device centered
    // and makes small deviations readable on either side of the tube.
    const float sideReference = level->rotation == 90 ? 90.0f : -90.0f;
    const float sideShaped = shape(roll - sideReference);
    int32_t sideX = static_cast<int32_t>(std::round(sideShaped * sideMax));
    if (level->sideBubbleX != sideX) {
      level->sideBubbleX = sideX;
      lv_obj_align(level->sideBubble, LV_ALIGN_CENTER, sideX, 0);
    }
  }

  if (!level->displayReady || std::fabs(level->displayRoll - roll) >= 0.1f) {
    level->displayRoll = roll;
    lv_label_set_text_fmt(level->roll, "R: %.1f\xC2\xB0", roll);
  }
  if (!level->displayReady || std::fabs(level->displayPitch - pitch) >= 0.1f) {
    level->displayPitch = pitch;
    lv_label_set_text_fmt(level->pitch, "P: %.1f\xC2\xB0", pitch);
  }
  level->displayReady = true;
}

UI::menu_t &UI::addConnectedMenu(void) {
  menu_t &menuConnected = addMenu(m_ConnectedStr, NULL, false);

#if FURBLE_PANEL_320X240
  // three by two suits the landscape screens, Cameras fills the last open cell
  static int32_t column_dsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1),
                                 LV_GRID_TEMPLATE_LAST};
  // Four by two, not three by two. Eight entries in six cells put Infrared with
  // GPS data and Cameras with Level, so one of each pair drew over the other and
  // could not be opened. A fourth column gives each entry a cell without adding
  // a row. Content-sized rows keep every wrapped name above the cell edge;
  // equal-height slices clipped the second line of the longer names.
  static int32_t row_dsc_content[] = {LV_GRID_CONTENT, LV_GRID_CONTENT, LV_GRID_TEMPLATE_LAST};
  lv_obj_set_grid_dsc_array(menuConnected.page, column_dsc, row_dsc_content);
  lv_obj_center(menuConnected.page);
  lv_obj_set_layout(menuConnected.page, LV_LAYOUT_GRID);
#endif

  menu_t &menuShutter = addMenu(m_RemoteShutter, &icon_remote_gen, true, menuConnected);
  menu_t &menuIR = m_Menu.at(m_IRStr);
  m_IRConnectedButton = addMenuItem(menuConnected, &icon_remote_gen, m_IRStr, false, 3, 0);
  lv_menu_set_load_page_event(menuIR.main, m_IRConnectedButton, menuIR.page);
  addCamerasMenu(menuConnected);
  addBulbMenu(menuConnected);
  menu_t &menuInterval = addMenu(m_RemoteInterval, &icon_timer, true, menuConnected);
  addLevelMenu(menuConnected);
  menu_t &menuGPSData = addMenu(m_RemoteGPSData, &icon_location_searching, true, menuConnected);
  menu_t &disconnect = addMenu(m_RemoteDisconnect, &icon_no_photography, true, menuConnected);

  if (M5.Touch.isEnabled()) {
    // add remote shutter control for touch screens
    lv_obj_t *cont = lv_menu_cont_create(menuShutter.page);

    // Keep the 64 px touch controls intact. Native row wrapping uses each
    // content-sized control and places all three on one row when they fit;
    // narrower panels wrap as needed and use the page scroll area.
    lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(cont, 0, 0);
    lv_obj_set_style_pad_right(cont, 0, 0);
    lv_obj_set_style_pad_column(cont, 0, 0);
    lv_obj_set_style_pad_row(cont, 4, 0);
    lv_obj_center(cont);

    static std::array<std::tuple<lv_obj_t *, lv_obj_t *, const char *, const lv_image_dsc_t *,
                                 const int32_t, const int32_t>,
                      3>
        buttons = {
            {
             {nullptr, nullptr, "Shutter\n", &icon_camera, 0, 0},
             {nullptr, nullptr, "Focus\n", &icon_center_focus_strong, 1, 0},
             {nullptr, nullptr, "Shutter\nLock", &icon_lock_open_right, 2, 0},
             }
    };

    for (auto &i : buttons) {
      auto &buttonCont = std::get<0>(i);

      buttonCont = lv_obj_create(cont);
#if FURBLE_PANEL_320X240
      // The plain wrapper inherits the card's horizontal PAD_DEF on the
      // 320x240 theme. That padding is not part of the touch control, and at
      // Large it makes the content-sized wrappers wrap before all three 64 px
      // buttons can share one row. Keep the full button, font and vertical
      // spacing; only the wrapper's horizontal inset is removed on Core touch.
      lv_obj_set_style_pad_left(buttonCont, 0, LV_PART_MAIN);
      lv_obj_set_style_pad_right(buttonCont, 0, LV_PART_MAIN);
#endif
      lv_obj_set_layout(buttonCont, LV_LAYOUT_FLEX);
      lv_obj_set_flex_flow(buttonCont, LV_FLEX_FLOW_COLUMN);
      lv_obj_set_flex_align(buttonCont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                            LV_FLEX_ALIGN_CENTER);
      lv_obj_clear_flag(buttonCont, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_set_size(buttonCont, LV_SIZE_CONTENT, LV_SIZE_CONTENT);

      auto &button = std::get<1>(i);
      button = lv_button_create(buttonCont);
      lv_obj_set_style_bg_image_src(button, std::get<3>(i), 0);
      lv_obj_set_size(button, 64, 64);

      lv_obj_t *label = lv_label_create(buttonCont);
      lv_label_set_text(label, std::get<2>(i));
      lv_obj_set_style_text_font(label, fontForIconMenu(Settings::load<Settings::TEXT_SIZE>()), 0);
      lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    }

    m_OK = std::get<1>(buttons[0]);
    m_Right = std::get<1>(buttons[1]);
    m_ShutterLockIcon = std::get<1>(buttons[2]);

    lv_obj_add_event_cb(m_OK, handleButtonMode, LV_EVENT_ALL, this);
    lv_obj_add_event_cb(m_Right, handleFocus, LV_EVENT_ALL, this);
    lv_obj_add_event_cb(m_ShutterLockIcon, handleShutterLock, LV_EVENT_ALL, this);
  } else {
    // add remote shutter text for buttons
    lv_area_t a;
    lv_obj_update_layout(menuShutter.page);
    lv_obj_get_coords(menuShutter.page, &a);
    lv_obj_clear_flag(menuShutter.page, LV_OBJ_FLAG_SCROLLABLE);

    m_ShutterLockIcon = lv_button_create(menuShutter.page);
    lv_obj_set_style_bg_image_src(m_ShutterLockIcon, &icon_lock_open_right_24, 0);
    lv_obj_set_style_radius(m_ShutterLockIcon, 0, LV_PART_MAIN);
    lv_obj_add_flag(m_ShutterLockIcon, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(m_ShutterLockIcon, ICON_HEADER_SIZE, ICON_HEADER_SIZE);

    const bool legendBottom = legendPlacement() == Settings::LEGEND_BOTTOM;
    // @todo Clean up the plethora of hardcoded values here
#if defined(FURBLE_M5STICKC)
    const size_t n = 3;
    int32_t x1 = lv_obj_get_x(m_OK) - 2;
    int32_t y1 =
        legendBottom ? (a.y2 - a.y1 - ICON_HEADER_SIZE - 6) : (lv_obj_get_y(m_Right) - a.y1 - 10);
    static lv_point_precise_t points[] = {
        {x1 + 40, y1 + 12},
        {x1 + 6,  y1 + 12},
        {x1 + 6,  y1 + 64}
    };
#elif defined(FURBLE_M5STACK_CORE)
    const size_t n = 4;
    const int32_t x1 = 188;
    const int32_t y1 = 80;
    static lv_point_precise_t points[] = {
        {164, 153},
        {164, 92 },
        {82,  92 },
        {82,  153}
    };
#else
    const size_t n = 3;
    int32_t x1 = lv_obj_get_x(m_OK) - 2;
    int32_t y1 =
        legendBottom ? (a.y2 - a.y1 - ICON_HEADER_SIZE - 6) : (lv_obj_get_y(m_Right) - a.y1 - 7);
    static lv_point_precise_t points[] = {
        {x1 + 50, y1 + 12 },
        {x1 - 1,  y1 + 12 },
        {x1 - 1,  y1 + 103}
    };
#endif

    lv_obj_set_pos(m_ShutterLockIcon, x1, y1);

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_line_width(&style, 2);
    lv_style_set_line_color(&style, lv_palette_main(LV_PALETTE_GREY));
    lv_style_set_line_opa(&style, LV_OPA_50);

    if (!legendSelectable() || !legendBottom) {
      lv_obj_t *line = lv_line_create(menuShutter.page);
      m_ShutterLegendLine = line;
      lv_obj_add_flag(line, LV_OBJ_FLAG_FLOATING);
      lv_line_set_points(line, points, n);
      lv_obj_add_style(line, &style, 0);
    }
    applyLegendVisibility();

    lv_obj_move_foreground(m_ShutterLockIcon);
  }

  // Non-blocking reconnect banner overlaid on the Remote shutter page. The
  // header status row also carries the plain reconnecting icon, but the
  // full-screen shutter view is where shots are taken, so a mid-session drop is
  // surfaced here too with a clearer red Bluetooth icon plus "Reconnecting"
  // (or "Reconnecting (i/n)") text. Floating so it never joins the page layout
  // or its scroll extent, and hidden until updateRemoteReconnect shows it.
  m_RemoteReconnect = lv_obj_create(menuShutter.page);
  lv_obj_remove_style_all(m_RemoteReconnect);
  lv_obj_set_size(m_RemoteReconnect, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_layout(m_RemoteReconnect, LV_LAYOUT_FLEX);
  // Stack the icon over the text: the badge width is then the wider of the two
  // (the text), which keeps "Reconnecting (i/n)" inside the narrow 135 px panel
  // instead of clipping off the right edge as a single icon+text row would.
  lv_obj_set_flex_flow(m_RemoteReconnect, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(m_RemoteReconnect, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(m_RemoteReconnect, 2, 0);
  lv_obj_set_style_pad_row(m_RemoteReconnect, 0, 0);
  lv_obj_set_style_radius(m_RemoteReconnect, 4, 0);
  lv_obj_set_style_bg_opa(m_RemoteReconnect, LV_OPA_70, 0);
  lv_obj_set_style_bg_color(m_RemoteReconnect, lv_color_black(), 0);
  lv_obj_clear_flag(m_RemoteReconnect, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(m_RemoteReconnect, LV_OBJ_FLAG_FLOATING);
  lv_obj_align(m_RemoteReconnect, LV_ALIGN_TOP_LEFT, 1, 1);
  lv_obj_add_flag(m_RemoteReconnect, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *reconnectIcon = lv_image_create(m_RemoteReconnect);
  lv_image_set_src(reconnectIcon, &icon_bluetooth);
  // Recolor the shared Bluetooth glyph red rather than shipping a new
  // compressed asset, so there is no extra decompress cost.
  lv_obj_set_style_image_recolor(reconnectIcon, lv_palette_main(LV_PALETTE_RED), 0);
  lv_obj_set_style_image_recolor_opa(reconnectIcon, LV_OPA_COVER, 0);

  m_RemoteReconnectLabel = lv_label_create(m_RemoteReconnect);
  lv_obj_set_style_text_color(m_RemoteReconnectLabel, lv_palette_main(LV_PALETTE_RED), 0);
  // The board's Small font keeps "Reconnecting (i/n)" within even the 135 px
  // panel width.
  lv_obj_set_style_text_font(m_RemoteReconnectLabel, fontForTextSize(Settings::TEXT_SIZE_SMALL), 0);
  // Wrap within a width capped to the panel so a long dropped-camera name (the
  // banner appends it when one of several cameras is down) wraps onto more lines
  // instead of overflowing the right edge. The chip still hugs the short
  // "Reconnecting" text until a name widens it, and it stays floating top-left
  // clear of the shutter, focus and lock controls.
  lv_label_set_long_mode(m_RemoteReconnectLabel, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_max_width(m_RemoteReconnectLabel, m_Width > 8 ? m_Width - 8 : 0, 0);
  lv_obj_set_style_text_align(m_RemoteReconnectLabel, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(m_RemoteReconnectLabel, "Reconnecting");

  // The 80 px StickC panel is too narrow to fit the text even at the Small font,
  // so drop the label there and keep just the red Bluetooth icon (the connected
  // page title still carries the wording).
  if (m_Width < 110) {
    lv_obj_add_flag(m_RemoteReconnectLabel, LV_OBJ_FLAG_HIDDEN);
  }

  // The shutter lock is the only focusable control on the Remote page, so its
  // focus is never ambiguous. Suppress the shared focus outline on it: the ring
  // drew a box around the lock icon that read as noise, the same over-outlining
  // the menu rows carried. A local style overrides the theme's added style for
  // these states.
  lv_obj_set_style_outline_width(m_ShutterLockIcon, 0, LV_STATE_FOCUSED);
  lv_obj_set_style_outline_width(m_ShutterLockIcon, 0, LV_STATE_FOCUS_KEY);

  lv_obj_add_event_cb(
      menuShutter.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->configureControl(ControlMode::SHUTTER);
      },
      LV_EVENT_CLICKED, this);

  // add intervalometer control
  menu_t &menuIntervalometer = m_Menu.at(m_IntervalometerStr);
  lv_menu_set_load_page_event(menuIntervalometer.main, menuInterval.button,
                              menuIntervalometer.page);

  lv_obj_add_event_cb(
      menuInterval.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->showShutterIntervalometer(true);
      },
      LV_EVENT_CLICKED, this);

  // add GPS data control, the page is shared with the settings menu
  menu_t &menuGPSDataPage = m_Menu.at(m_GPSDataStr);
  lv_menu_set_load_page_event(menuGPSDataPage.main, menuGPSData.button, menuGPSDataPage.page);
  lv_obj_add_event_cb(menuGPSData.button, gpsDataStart, LV_EVENT_CLICKED, m_GPSDataTimer);

  // add spirit level control
  menu_t &menuLevel = m_Menu.at(m_LevelStr);
  lv_menu_set_load_page_event(menuLevel.main, menuLevel.button, menuLevel.page);

  // add disconnect control
  lv_obj_add_event_cb(
      disconnect.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        doDisconnect();
        ui->showShutterIntervalometer(false);
      },
      LV_EVENT_CLICKED, this);

  lv_menu_set_load_page_event(menuShutter.main, menuShutter.button, menuShutter.page);

  updateIRMenuVisibility();

  return menuConnected;
}

void UI::addConnectMenu(void) {
  menu_t &menu = addMenu(m_ConnectStr, &icon_linked_camera);

  // refresh connection list every time
  lv_obj_add_event_cb(
      menu.button,
      [](lv_event_t *e) {
        auto &menu = m_Menu.at(m_ConnectStr);
        bool multiconnect = Settings::load<Settings::MULTICONNECT>();

        lv_obj_clean(menu.page);

        reloadCameraList();
        lv_obj_t *multibutton = nullptr;
        Settings::multiselect_t selection = {};

        if (multiconnect) {
          multibutton = lv_button_create(menu.page);
          lv_obj_t *label = lv_label_create(multibutton);
          lv_label_set_text(label, "Connect 0");
          lv_obj_center(label);
          lv_obj_set_width(multibutton, LV_PCT(100));
          lv_obj_add_flag(multibutton, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
          lv_group_add_obj(menu.group, multibutton);
          selection = Settings::load<Settings::MULTISELECT>();
        }

        for (size_t n = 0; n < CameraList::size(); n++) {
          auto camera = CameraList::get(n);
          if (multiconnect) {
            const bool selected = multiConnectSelectionHas(selection, n);

            camera->setActive(selected);
            lv_obj_t *item = addCameraItem(n, menu, MODE_MULTICONNECT);
            if (selected && item != nullptr) {
              lv_obj_add_state(item, LV_STATE_CHECKED);
            }

          } else {
            addCameraItem(n, menu, MODE_CONNECT);
          }
        }

        if (multiconnect) {
          updateMultiConnectButton(multibutton);
          // only the multi-select flow persists the remembered set: single
          // connect, boot autoconnect and console connect must not clobber it
          lv_obj_add_event_cb(
              multibutton,
              [](lv_event_t *e) {
                saveMultiConnectSelection();
                doConnect(e);
              },
              LV_EVENT_CLICKED, nullptr);
        }

        m_ConnectContext.menuName = NULL;
      },
      LV_EVENT_CLICKED, NULL);

  // create, but immediately hide the connect message box
  m_ConnectContext.messageBox = lv_msgbox_create(m_Screen);
  lv_msgbox_add_title(m_ConnectContext.messageBox, "Connecting");
  lv_obj_set_width(m_ConnectContext.messageBox, LV_PCT(100));
  lv_obj_update_layout(m_ConnectContext.messageBox);
  lv_obj_t *c = lv_msgbox_get_content(m_ConnectContext.messageBox);
  lv_obj_set_flex_align(c, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
  m_ConnectContext.label = lv_label_create(c);
  lv_label_set_long_mode(m_ConnectContext.label, LV_LABEL_LONG_DOT);
  lv_obj_set_width(m_ConnectContext.label, LV_PCT(80));

  m_ConnectContext.bar = lv_bar_create(c);
  lv_obj_set_width(m_ConnectContext.bar, LV_PCT(80));
  lv_bar_set_value(m_ConnectContext.bar, 0, LV_ANIM_ON);

  m_ConnectContext.cancel = lv_msgbox_add_footer_button(m_ConnectContext.messageBox, "Cancel");
  // Register the Cancel handler once here, not per connect attempt. Adding it in
  // doConnect stacked one callback per attempt, so after N attempts a single
  // Cancel click fired N disconnects.
  lv_obj_add_event_cb(
      m_ConnectContext.cancel,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        if (ui != nullptr) {
          // An explicit cancel ends the resumed run. Without this the next
          // connect could start the old interval on a different camera.
          ui->m_Intervalometer.clearResume();
        }
        doDisconnect();
      },
      LV_EVENT_CLICKED, this);
  lv_obj_t *footer = lv_msgbox_get_footer(m_ConnectContext.messageBox);
  lv_obj_update_layout(footer);
  // @todo cancel button bottom is clipped, weird
  // lv_obj_set_height(m_ConnectContext.cancel, LV_SIZE_CONTENT);
  // lv_obj_set_height(footer, lv_obj_get_height(m_ConnectContext.cancel) * 1.2f);

  lv_obj_add_flag(m_ConnectContext.messageBox, LV_OBJ_FLAG_HIDDEN);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addScanMenu(void) {
  menu_t &menu = addMenu(m_ScanStr, &icon_add_a_photo);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::startScan(void) {
  menu_t &menu = m_Menu.at(m_ScanStr);
  auto &scan = Scan::getInstance();

  lv_obj_clean(menu.page);
  CameraList::clear();
  // The list is about to hold scan results, so a console 'pair' index names
  // one of them whether the scan was started from here or from the console.
  m_ScanListLive = true;

  // hidden until the scan ends by itself, a finite scan that ends silently
  // looks like a hang
  m_ScanFinished = lv_menu_cont_create(menu.page);
  lv_obj_set_flex_flow(m_ScanFinished, LV_FLEX_FLOW_COLUMN);
  lv_obj_add_flag(m_ScanFinished, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *label = lv_label_create(m_ScanFinished);
  lv_label_set_text(label, "Scan finished");
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  lv_obj_t *rescan = lv_button_create(m_ScanFinished);
  lv_obj_t *rescanLabel = lv_label_create(rescan);
  lv_label_set_text(rescanLabel, "Rescan");
  addToInputGroup(menu.group, rescan);

  lv_obj_add_event_cb(
      rescan,
      [](lv_event_t *) {
        // deferred, the restart deletes the button we are called from
        lv_async_call([](void *) { startScan(); }, NULL);
      },
      LV_EVENT_CLICKED, NULL);

  if (Settings::load<Settings::FAUXNY>()) {
    CameraList::addFauxNY();
    updateItems(menu);
  }

  scan.setMode(static_cast<Scan::Mode>(Settings::scanModeEffective()));
  scan.setTimeout(Settings::load<Settings::SCAN_TIMEOUT>());

  scan.clear();
#if defined(FURBLE_SIM)
  // Keep the same unlock/relock hand-off as firmware. The simulator's scan
  // start probe acquires this mutex, proving the start path cannot deadlock.
  // Strictly seed gated: it is the one simulator hook that is not purely
  // observational, because it runs a callback-shaped thread and waits up to
  // 100 ms of wall clock inside Scan::start().
  if (Sim::scenarioSettingIsTrue("scan_start_probe")) {
    scan.setStartProbe([]() {
      m_Mutex.lock();
      m_Mutex.unlock();
    });
  }
#endif

  // Keep the UI mutex out of the scan-start call. NimBLE normally returns
  // immediately, but controller startup can block on some IDF/library
  // combinations. Scan callbacks only enqueue immutable events; the UI task
  // drains and applies them below.
  m_Mutex.unlock();
  scan.start(
      [](void *param) {
        auto *menu = static_cast<menu_t *>(param);
        updateItems(*menu);
      },
      &menu, [](void *) { lv_obj_remove_flag(m_ScanFinished, LV_OBJ_FLAG_HIDDEN); });
  m_Mutex.lock();

  m_ConnectContext.menuName = m_ScanStr;
}

void UI::refreshDelete(void) {
  auto &menu = m_Menu.at(m_DeleteStr);
  lv_obj_clean(menu.page);

  reloadCameraList();
  for (size_t n = 0; n < CameraList::size(); n++) {
    addCameraItem(n, menu, MODE_DELETE);
  }
}

void UI::addDeleteMenu(void) {
  menu_t &menu = addMenu(m_DeleteStr, &icon_delete);

  // refresh connection list every time
  lv_obj_add_event_cb(menu.button, [](lv_event_t *e) { refreshDelete(); }, LV_EVENT_CLICKED, NULL);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::showGPSWidgets(status_t *status, bool show) {
  for (auto *widget : status->gpsWidgets) {
    if (show) {
      lv_obj_clear_flag(widget, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(widget, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void UI::showIMUWidgets(bool show) {
  for (const auto *name : {m_LevelStr, m_IMUDataStr}) {
    auto &menu = m_Menu.at(name);
    if (show) {
      lv_obj_clear_flag(menu.button, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(menu.button, LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (m_LevelMainButton != nullptr) {
    if (show) {
      lv_obj_clear_flag(m_LevelMainButton, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(m_LevelMainButton, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void UI::showIMUGestureWidgets(bool show) {
  for (auto *widget : m_IMUGestureWidgets) {
    if (show) {
      lv_obj_remove_state(widget, LV_STATE_DISABLED);
    } else {
      lv_obj_add_state(widget, LV_STATE_DISABLED);
    }
  }
}

void UI::addGPSMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_GPSStr, &icon_location_searching, true, parent);

  addSettingItem(menu.page, NULL, Settings::GPS);
  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);

  // add GPS baud control as a roller: Auto detects the receiver, or pin a rate
  const uint32_t storedBaud = Settings::load<Settings::GPS_BAUD>();
  uint32_t baudIndex = 0;
  if (storedBaud == Settings::BAUD_9600) {
    baudIndex = 1;
  } else if (storedBaud == Settings::BAUD_115200) {
    baudIndex = 2;
  }
  addGPSOptionMenu(menu, m_GPSBaudStr, m_GPSBaudOptions, baudIndex, [](lv_event_t *e) {
    auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
    auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
    uint32_t baud = Settings::BAUD_AUTO;
    switch (lv_roller_get_selected(roller)) {
      case 1:
        baud = Settings::BAUD_9600;
        break;
      case 2:
        baud = Settings::BAUD_115200;
        break;
      default:
        baud = Settings::BAUD_AUTO;
        break;
    }
    Settings::save<Settings::GPS_BAUD>(baud);
    status->gps->reloadSetting();
  });

  // add the receiver configuration pages
  addGPSOptionMenu(
      menu, m_GPSRateStr, m_GPSRateOptions, Settings::load<Settings::GPS_RATE>(),
      [](lv_event_t *e) {
        auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

        Settings::save<Settings::GPS_RATE>(static_cast<uint8_t>(lv_roller_get_selected(roller)));
        status->gps->reloadSetting();
      });

  addGPSOptionMenu(menu, m_GPSSentencesStr, m_GPSSentencesOptions,
                   Settings::load<Settings::GPS_NMEA>() ? 1 : 0, [](lv_event_t *e) {
                     auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
                     auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

                     Settings::save<Settings::GPS_NMEA>(lv_roller_get_selected(roller) > 0);
                     status->gps->reloadSetting();
                   });

  addGPSOptionMenu(
      menu, m_GPSConstellationStr, m_GPSConstellationOptions,
      Settings::load<Settings::GPS_CONSTEL>(), [](lv_event_t *e) {
        auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

        Settings::save<Settings::GPS_CONSTEL>(static_cast<uint8_t>(lv_roller_get_selected(roller)));
        status->gps->reloadSetting();
      });

  addGPSPowerMenu(menu);
  addGPSOptionMenu(
      menu, m_GPSAssistStr, m_GPSAssistOptions, Settings::load<Settings::GPS_ASSIST>(),
      [](lv_event_t *e) {
        auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

        Settings::save<Settings::GPS_ASSIST>(static_cast<uint8_t>(lv_roller_get_selected(roller)));
        status->gps->reloadSetting();
      });
  addSettingItem(menu.page, NULL, Settings::GPS_MOTION);

  const uint8_t savedHold = Settings::load<Settings::GPS_HOLD>();
  addGPSOptionMenu(menu, m_GPSHoldStr, m_GPSHoldOptions, savedHold <= GPS::HOLD_MAX ? savedHold : 0,
                   [](lv_event_t *e) {
                     auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
                     auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
                     const uint8_t hold = static_cast<uint8_t>(lv_roller_get_selected(roller));

                     Settings::save<Settings::GPS_HOLD>(hold);
                     status->gps->reloadSetting();
                     if (status->gpsExtrapolate != nullptr) {
                       if (hold == 0) {
                         lv_obj_add_state(status->gpsExtrapolate, LV_STATE_DISABLED);
                       } else {
                         lv_obj_remove_state(status->gpsExtrapolate, LV_STATE_DISABLED);
                       }
                     }
                   });

  m_Status.gpsExtrapolate = addSettingItem(menu.page, NULL, Settings::GPS_EXTRAP);
  if ((savedHold == 0) || (savedHold > GPS::HOLD_MAX)) {
    lv_obj_add_state(m_Status.gpsExtrapolate, LV_STATE_DISABLED);
  }

  addGPSOptionMenu(menu, m_GPSPlatformStr, m_GPSPlatformOptions,
                   Settings::load<Settings::GPS_PLATFORM>(), [](lv_event_t *e) {
                     auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
                     auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

                     Settings::save<Settings::GPS_PLATFORM>(
                         static_cast<uint8_t>(lv_roller_get_selected(roller)));
                     status->gps->reloadSetting();
                   });

  addGPSDataMenu(menu);
  addGPSNMEAMenu(menu);
  addGPSSatMenu(menu);

  showGPSWidgets(&m_Status, gpsEnabledForUI());
}

void UI::addGPSPowerMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_GPSPowerStr, NULL, true, parent);
  m_Status.gpsWidgets.push_back(menu.button);

  auto addRoller = [&](const char *name, const char *options, uint32_t selected,
                       lv_event_cb_t handler) {
    lv_obj_t *row = lv_menu_cont_create(menu.page);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(row, LV_PCT(100));

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, name);
    setStaticLabelMode(label);

    lv_obj_t *roller = lv_roller_create(row);
#if !FURBLE_PANEL_320X240
    lv_obj_set_width(roller, LV_PCT(90));
#endif
    lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    addToInputGroup(m_Group, roller);
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(roller, 2);
    lv_roller_set_selected(roller, selected, LV_ANIM_OFF);
    lv_obj_add_event_cb(roller, handler, LV_EVENT_VALUE_CHANGED, &m_Status);
  };

  const uint8_t policy = Settings::load<Settings::GPS_POWER>();
  const uint8_t selectedPolicy = policy <= GPS::POWER_RAIL_CYCLE ? policy : GPS::POWER_ALWAYS_ON;
  addRoller("Receiver", m_GPSPowerOptions, selectedPolicy, [](lv_event_t *e) {
    auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
    auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));

    Settings::save<Settings::GPS_POWER>(static_cast<uint8_t>(lv_roller_get_selected(roller)));
    status->gps->reloadSetting();
  });

  const uint8_t duty = Settings::load<Settings::GPS_DUTY>();
  addRoller("Sleep between fixes", m_GPSDutyOptions, gpsDutyIndex(duty), [](lv_event_t *e) {
    auto *status = static_cast<status_t *>(lv_event_get_user_data(e));
    auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
    const uint32_t selected = lv_roller_get_selected(roller);

    Settings::save<Settings::GPS_DUTY>(
        GPS::DUTY_SECONDS[std::min<size_t>(selected, GPS::DUTY_SECONDS.size() - 1)]);
    status->gps->reloadSetting();
  });

  lv_obj_t *help = lv_label_create(menu.page);
  lv_obj_set_width(help, LV_PCT(100));
  lv_label_set_long_mode(help, LV_LABEL_LONG_WRAP);
  lv_label_set_text(help,
                    "Use 5 to 15 s to keep fixes fresh. Rail cycling is experimental. GPS unit "
                    "v1.1 has no backup supply, a rail cut costs a ~108 s cold refix, so the "
                    "cycle never completes and the receiver stays always on.");

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addSensorsMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_SensorsStr, &icon_settings_remote, true, parent);

  addSettingItem(menu.page, NULL, Settings::IMU);
  addGesturesMenu(menu);

  // The caption and the button said the same thing in two rows. One row does
  // it, and the row this buys keeps the page's content readable now that the
  // Motion Engine entry has joined it; the 80x160 physical layout may scroll.
  lv_obj_t *restart = lv_button_create(menu.page);
  // Give the parent a real width before the percentage-sized label is laid out.
  // Without this, the button and label shrink-wrap each other to zero width.
  lv_obj_set_width(restart, LV_PCT(100));
  lv_obj_t *label = lv_label_create(restart);
  lv_label_set_text(label, "Restart to apply");
  lv_obj_set_width(label, LV_PCT(100));
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_center(label);
  lv_obj_add_event_cb(
      restart, [](lv_event_t *) { Platform::getInstance().restart(); }, LV_EVENT_CLICKED, NULL);

  showIMUGestureWidgets(imuEnabledForUI());
  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addGesturesMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_GesturesStr, NULL, true, parent);
  m_IMUGestureWidgets.push_back(menu.button);

  lv_obj_t *roller = addRollerItem(menu.page, m_WakeGestureStr, m_WakeGestureOptions);
  m_IMUGestureWidgets.push_back(roller);
  uint8_t wake = Settings::load<Settings::IMU_WAKE>();
  if (wake > 3) {
    wake = 0;
  }
  lv_roller_set_selected(roller, wake, LV_ANIM_OFF);
  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<Settings::IMU_WAKE>(static_cast<uint8_t>(lv_roller_get_selected(target)));
        notifyGestureSettingsChanged();
        ui->updateGestureTimer();
      },
      LV_EVENT_VALUE_CHANGED, this);

  addSettingItem(menu.page, NULL, Settings::IMU_TRIG);

  lv_obj_t *warning = lv_label_create(menu.page);
  lv_obj_set_width(warning, LV_PCT(100));
  lv_label_set_long_mode(warning, LV_LABEL_LONG_WRAP);
  lv_label_set_text(warning, "A knock can trigger a frame.");

  // Motion Engine lives on this page rather than as its own row on Sensors.
  // Sensors had no slack left after the IMU switch, this entry and the Restart
  // button: one more row there overflows the 135x240 non-touch layout and puts
  // content under the floating indicators. This page is the IMU behaviour page
  // and has room.
  //
  // ponytail: the page is titled "Gestures" and a detection backend is not a
  // gesture. Renaming it touches PR45's page identity, its sim vocabularies and
  // its scenarios, so it is a follow-up, not a silent edit here.
  lv_obj_t *motionEngine = addRollerItem(menu.page, m_MotionEngineStr, m_MotionEngineOptions);
  m_IMUGestureWidgets.push_back(motionEngine);
  uint8_t motionMode = Settings::load<Settings::HW_MOTION>();
  if (motionMode > Settings::HW_MOTION_HARDWARE) {
    motionMode = Settings::HW_MOTION_SOFTWARE;
  }
  lv_roller_set_selected(motionEngine, motionMode, LV_ANIM_OFF);
  lv_obj_add_event_cb(
      motionEngine,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        const uint32_t selected = lv_roller_get_selected(roller);
        if (selected > Settings::HW_MOTION_HARDWARE) {
          return;
        }
        Settings::save<Settings::HW_MOTION>(static_cast<uint8_t>(selected));
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  // The roller applies at boot, and the Restart button that does it lives on
  // the parent Sensors page, so say so here rather than leaving the user to
  // find it.
  lv_obj_t *motionHint = lv_label_create(menu.page);
  lv_obj_set_width(motionHint, LV_PCT(100));
  lv_label_set_long_mode(motionHint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(motionHint, "Applies after restart.");

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addGPSOptionMenu(const menu_t &parent,
                          const char *name,
                          const char *options,
                          uint32_t selected,
                          lv_event_cb_t handler) {
  menu_t &menu = addOptionMenu(parent, name, options, selected, handler, &m_Status);
  m_Status.gpsWidgets.push_back(menu.button);
}

/**
 * A submenu holding one roller. Used where a multi-choice setting would
 * overflow the page that owns it, which on the 80x160 and 135x240 panels is
 * any page that already carries a control and a button.
 */
UI::menu_t &UI::addOptionMenu(const menu_t &parent,
                              const char *name,
                              const char *options,
                              uint32_t selected,
                              lv_event_cb_t handler,
                              void *userData) {
  menu_t &menu = addMenu(name, NULL, true, parent);

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  lv_obj_t *roller = lv_roller_create(cont);
#if !FURBLE_PANEL_320X240
  lv_obj_set_width(roller, LV_PCT(90));
#endif
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, roller);
  lv_roller_set_options(roller, options, LV_ROLLER_MODE_NORMAL);
  lv_roller_set_visible_row_count(roller, 2);
  lv_roller_set_selected(roller, selected, LV_ANIM_OFF);

  lv_obj_add_event_cb(roller, handler, LV_EVENT_VALUE_CHANGED, userData);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
  return menu;
}

void UI::addGPSDataMenu(const menu_t &parent) {
  menu_t &gpsData = addMenu(m_GPSDataStr, NULL, true, parent);
  m_Status.gpsWidgets.push_back(gpsData.button);

  m_GPSDataTimer = lv_timer_create(
      [](lv_timer_t *t) {
        FURBLE_SIM_TIMER_FIRE("gps_data_timer");
        auto *gpsData = static_cast<menu_t *>(lv_timer_get_user_data(t));
        const auto status = GPS::getInstance().getStatusSnapshot();

        // The fix row only means something while fix hold is armed, so it stays
        // hidden otherwise and the page renders exactly as it did before the
        // hold feature existed.
        if (m_GPSData.fix == nullptr) {
          m_GPSData.fix = lv_label_create(gpsData->page);
        }
        lv_obj_t *fixState = m_GPSData.fix;
        const bool holdArmed = GPS::getInstance().getHoldLimitMs() != 0;
        showStatusIcon(fixState, holdArmed);
        if (holdArmed) {
          const uint32_t remainingMs = GPS::getInstance().getHoldRemainingMs();
          switch (GPS::getInstance().getFix()) {
            case GPS::Fix::LIVE:
              setLabelTextIfChanged(fixState, "fix: live");
              break;
            case GPS::Fix::HELD:
              setLabelTextFmtIfChanged(fixState, "fix: held, %lus left",
                                       static_cast<unsigned long>((remainingMs + 999) / 1000));
              break;
            case GPS::Fix::NONE:
              setLabelTextIfChanged(fixState, "fix: searching");
              break;
          }
        }

        // Before the first valid fix TinyGPSPlus keeps its zeroed defaults and
        // an age of UINT32_MAX. Show explicit placeholders instead of a huge
        // seconds count, zero coordinates and a year-2000 zero-month stamp.
        const bool hasPosition = status.position_valid;

        static lv_obj_t *age = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(age, hasPosition ? "%lus ago" : "no fix",
                                 static_cast<unsigned long>(status.location_age / 1000));

        static lv_obj_t *satellites = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(satellites, "%lu satellites", status.satellites);

        static lv_obj_t *speed = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(speed, hasPosition ? "%.1f km/h" : "-- km/h", status.speed_kmph);

        static lv_obj_t *lat = nullptr;
        if (lat == nullptr) {
          lat = lv_label_create(gpsData->page);
          lv_obj_set_style_text_font(lat, &lv_font_montserrat_12, 0);
        }
        setLabelTextFmtIfChanged(lat, hasPosition ? "%.5f°" : "--°", status.latitude);

        static lv_obj_t *lon = nullptr;
        if (lon == nullptr) {
          lon = lv_label_create(gpsData->page);
          lv_obj_set_style_text_font(lon, &lv_font_montserrat_12, 0);
        }
        setLabelTextFmtIfChanged(lon, hasPosition ? "%.5f°" : "--°", status.longitude);

        static lv_obj_t *alt = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(alt, status.altitude_valid ? "%.2f m" : "-- m", status.altitude);

#if !FURBLE_PANEL_80X160
        static lv_obj_t *datetime = nullptr;
        if (datetime == nullptr) {
          datetime = lv_label_create(gpsData->page);
#if !FURBLE_PANEL_320X240
          // 135x240 fits the combined stamp only in the small font, and merging
          // the two rows is what buys the receiver detail rows below their space
          lv_obj_set_style_text_font(datetime, &lv_font_montserrat_12, 0);
#endif
        }
        const bool hasDateTime = status.date_valid && status.time_valid;
        setLabelTextFmtIfChanged(datetime, hasDateTime ? "%4u-%02u-%02u %02u:%02u:%02u" : "--",
                                 status.year, status.month, status.day, status.hour, status.minute,
                                 status.second);
#else
        static lv_obj_t *date = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(date, status.date_valid ? "%4u-%02u-%02u" : "--", status.year,
                                 status.month, status.day);
        static lv_obj_t *time = lv_label_create(gpsData->page);
        setLabelTextFmtIfChanged(time, status.time_valid ? "%02u:%02u:%02u" : "--", status.hour,
                                 status.minute, status.second);
#endif

#if FURBLE_PANEL_80X160
    // The 80x160 panel has no vertical headroom left on this page, and the
    // page carries no focusable control, so LVGL group navigation cannot
    // scroll it. Detail rows would render below the fold with no way to
    // reach them. The raw NMEA page has a focusable button, so it scrolls,
    // and it keeps carrying hdop and the receiver counters on this board.
#else
        // Receiver detail. The rows above report the navigation solution, these
        // report the receiver producing it, so a receiver that is alive but not
        // fixing reads differently from one that has gone quiet.
        //
        // Two rows of at most fourteen characters. That is the whole budget on
        // 135x240: the right hand floating navigation indicator is 24 px wide
        // and sits over the bottom of the page on the non-touch Stick layout,
        // so a wider centred row runs underneath it. The configured rate is in
        // Settings, and HDOP, the sentence counters and the degraded retry
        // count are on the raw NMEA page, so the space here goes to what is
        // only available here.
        auto &gps = GPS::getInstance();
        // one snapshot, so the state and its retry count cannot be torn across
        // two loads of the published cycle word
        const auto receiver = gps.getReceiverStatus();

        // Where the fix comes from, and how long ago the receiver last said
        // anything. A quiet receiver shows here even while the last fix still
        // reads plausibly. The source is abbreviated to fit the row.
        if (m_GPSData.source == nullptr) {
          m_GPSData.source = addGPSDetailLabel(gpsData->page);
        }
        const char *const source = GPS::sourceShortName(gps.getSource());
        if (receiver.have_sentence) {
          char age[8];
          Furble::gpsSentenceAge(age, sizeof(age), receiver.last_sentence_age_ms);
          setLabelTextFmtIfChanged(m_GPSData.source, "%s nmea %s", source, age);
        } else {
          setLabelTextFmtIfChanged(m_GPSData.source, "%s nmea n/a", source);
        }

        // Power cycle state, with the retry count while it is degraded. The
        // degraded retry state was otherwise only on the raw NMEA page and the
        // console.
        if (m_GPSData.cycle == nullptr) {
          m_GPSData.cycle = addGPSDetailLabel(gpsData->page);
        }
        const auto detection = gps.getReceiverState();
        if (detection == GPS::receiver_state_t::DETECTING
            || detection == GPS::receiver_state_t::ABSENT) {
          // Autobaud has not found a receiver. The cycle state reads "disabled"
          // here, which is what a switched off GPS reads as, so report the
          // detection state instead until a receiver answers.
          setLabelTextIfChanged(m_GPSData.cycle, GPS::receiverStateName(detection));
        } else if (receiver.degraded) {
          setLabelTextFmtIfChanged(m_GPSData.cycle, "%s x%lu", receiver.cycle_state,
                                   (unsigned long)receiver.retries);
        } else {
          setLabelTextIfChanged(m_GPSData.cycle, receiver.cycle_state);
        }
#endif
      },
      1000, &gpsData);
  lv_timer_pause(m_GPSDataTimer);

  // start the update timer on 'GPS Data' button press
  lv_obj_add_event_cb(gpsData.button, gpsDataStart, LV_EVENT_CLICKED, m_GPSDataTimer);

  lv_menu_set_load_page_event(gpsData.main, gpsData.button, gpsData.page);
}

void UI::gpsDataStart(lv_event_t *e) {
  auto *timer = static_cast<lv_timer_t *>(lv_event_get_user_data(e));
  lv_timer_resume(timer);
  menu_t *menu = static_cast<menu_t *>(lv_timer_get_user_data(timer));
  lv_obj_add_event_cb(menu->main, gpsDataStop, LV_EVENT_CLICKED, timer);
}

void UI::gpsDataStop(lv_event_t *e) {
  auto *timer = static_cast<lv_timer_t *>(lv_event_get_user_data(e));
  auto *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
  lv_timer_pause(timer);
  lv_obj_remove_event_cb(target, gpsDataStop);
}

/**
 * Raw NMEA and satellite debug page.
 *
 * Sentence capture only runs while the page is open. Binary configuration
 * status is shown alongside the captured sentences.
 */
namespace {

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
/**
 * Names of the settings the active receiver refused, space separated.
 *
 * The two backends publish their refusals in different structs, so this reads
 * whichever one configured the receiver and returns an empty string when the
 * configuration was complete. It is the only place the device screen shows a
 * refusal by name, and it is free so the captureless page timer can call it.
 */
std::string gpsConfigRefusals(GPS &gps) {
  std::string out;
  const auto backend = gps.getBackend();
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if ((backend == GPS::backend_t::QUECTEL) || (backend == GPS::backend_t::UNICORE)) {
    const auto text = gps.getTextStatus();
    if (text.gnss_refused) {
      out += "gnss ";
    }
    if (text.rate_refused) {
      out += "rate ";
    }
    if (text.sbas_refused) {
      out += "sbas ";
    }
    if (text.platform_refused) {
      out += "platform ";
    }
    if (text.psm_refused) {
      out += "standby ";
    }
  } else
#endif
      if (backend == GPS::backend_t::UBX) {
    const auto ubx = gps.getUbxStatus();
    if (ubx.gnss_refused) {
      out += "gnss ";
    }
    if (ubx.psm_refused) {
      out += "standby ";
    }
  }
  if (!out.empty()) {
    out.pop_back();
  }
  return out;
}

#endif  // FURBLE_GPS_TEXT

}  // namespace

void UI::addGPSNMEAMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_GPSNMEAStr, NULL, true, parent);
  m_Status.gpsWidgets.push_back(menu.button);

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);

  m_NMEA.fix = lv_label_create(cont);
  lv_obj_set_width(m_NMEA.fix, LV_PCT(100));
  lv_label_set_long_mode(m_NMEA.fix, LV_LABEL_LONG_WRAP);

  m_NMEA.counters = lv_label_create(cont);
  lv_obj_set_width(m_NMEA.counters, LV_PCT(100));
  lv_label_set_long_mode(m_NMEA.counters, LV_LABEL_LONG_WRAP);

  m_NMEA.config = lv_label_create(cont);
  lv_obj_set_width(m_NMEA.config, LV_PCT(100));
  lv_label_set_long_mode(m_NMEA.config, LV_LABEL_LONG_WRAP);

  m_NMEA.sentences = lv_label_create(cont);
  lv_obj_set_width(m_NMEA.sentences, LV_PCT(100));
  lv_label_set_long_mode(m_NMEA.sentences, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(m_NMEA.sentences, &lv_font_montserrat_12, 0);

  lv_obj_t *restart = lv_button_create(cont);
  lv_obj_t *label = lv_label_create(restart);
  lv_label_set_text(label, "Hot restart");
  lv_obj_add_flag(restart, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, restart);
  lv_obj_add_event_cb(
      restart, [](lv_event_t *e) { GPS::getInstance().restart(0); }, LV_EVENT_CLICKED, NULL);

  m_NMEATimer = lv_timer_create(
      [](lv_timer_t *t) {
        FURBLE_SIM_TIMER_FIRE("nmea_timer");
        auto *ui = static_cast<UI *>(lv_timer_get_user_data(t));
        auto &gps = GPS::getInstance();
        const auto status = gps.getStatusSnapshot();
        const auto cycle = gps.getCycleStatusSnapshot();

        // a degraded, self recovering cycle is otherwise console only, surface
        // the retry count here too. The IfChanged setter keeps this guarded.
        if (cycle.degraded) {
          setLabelTextFmtIfChanged(ui->m_NMEA.fix,
                                   "%lu sats, hdop %.1f\n%lus ago, %.1f km/h\ndegraded, retry %lu",
                                   (unsigned long)status.satellites, status.hdop,
                                   (unsigned long)(status.location_age / 1000), status.speed_kmph,
                                   (unsigned long)cycle.retries);
        } else {
          setLabelTextFmtIfChanged(ui->m_NMEA.fix, "%lu sats, hdop %.1f\n%lus ago, %.1f km/h",
                                   (unsigned long)status.satellites, status.hdop,
                                   (unsigned long)(status.location_age / 1000), status.speed_kmph);
        }
        setLabelTextFmtIfChanged(
            ui->m_NMEA.counters, "rx %lu\nok %lu, bad %lu\n%s %lu",
            (unsigned long)status.chars_processed, (unsigned long)status.sentences_passed,
            (unsigned long)status.sentences_failed, GPS::receiverStateName(gps.getReceiverState()),
            (unsigned long)gps.getDetectedBaud());

        std::string config;
        // The receiver's signal bands belong on the page that reports the
        // receiver rather than the navigation solution, and they are a
        // capability rather than a setting: a dual-band firmware runs both
        // bands of each enabled constellation together.
        if (gps.getBackend() == GPS::backend_t::UBX) {
#if FURBLE_GPS_L5
          const auto ubx = gps.getUbxStatus();
          config = ((ubx.bands & Ubx::BAND_L5) != 0) ? "ubx l1+l5" : "ubx l1";
          config += ubx.bands_probed ? "" : " (guess)";
#else
          config = "ubx l1";
#endif
          config += '\n';
        }
        for (const auto &entry : gps.getConfigStatus()) {
          char line[48];
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
          if (entry.class_id == 0) {
            // A vendor text command has no class: the operation fills the
            // message column, so name it rather than print a bare number.
            snprintf(line, sizeof(line), "cfg %s %s x%u",
                     GpsText::opName(static_cast<GpsText::Op>(entry.message_id)),
                     GPS::configStateName(entry.state), static_cast<unsigned>(entry.attempts));
          } else
#endif
          {
            snprintf(line, sizeof(line), "cfg %02X/%02X %s x%u", entry.class_id, entry.message_id,
                     GPS::configStateName(entry.state), static_cast<unsigned>(entry.attempts));
          }
          if (!config.empty()) {
            config += '\n';
          }
          config += line;
        }
        if (config.empty()) {
          config = "cfg empty";
        }
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
        // A setting the part refused is otherwise only in the log. This page
        // names it, after the command rows so the first line stays a result and
        // the existing diag.nmea check keeps reading the same shape.
        const std::string refusals = gpsConfigRefusals(gps);
        if (!refusals.empty()) {
          config += "\nrefused: " + refusals;
        }
#endif
        if (config != ui->m_NMEA.configText) {
          ui->m_NMEA.configText = config;
          lv_label_set_text(ui->m_NMEA.config, config.c_str());
        }

        std::string text;
        for (const auto &sentence : gps.getSentences()) {
          text += sentence + "\n";
        }
        setLabelTextIfChanged(ui->m_NMEA.sentences, text.c_str());
      },
      1000, this);
  lv_timer_pause(m_NMEATimer);

  // only capture sentences while the page is open
  lv_obj_add_event_cb(
      menu.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        GPS::getInstance().setCapture(true);
        lv_timer_resume(ui->m_NMEATimer);
        lv_obj_add_event_cb(m_MainMenu.main, gpsNMEAStop, LV_EVENT_CLICKED, ui);
      },
      LV_EVENT_CLICKED, this);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::gpsNMEAStop(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  auto *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
  lv_timer_pause(ui->m_NMEATimer);
  GPS::getInstance().setCapture(false);
  lv_obj_remove_event_cb(target, gpsNMEAStop);
}

/**
 * Per satellite signal detail page.
 *
 * GSV and GSA parsing only runs while the page is open. Opening the page adds
 * GSA and GSV to the sentence stream and closing it restores the user's set,
 * so the extra traffic never outlives the page.
 */
void UI::addGPSSatMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_GPSSatStr, NULL, true, parent);
  m_Status.gpsWidgets.push_back(menu.button);

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);

  m_Satellites.summary = lv_label_create(cont);
  lv_obj_set_width(m_Satellites.summary, LV_PCT(100));
  lv_label_set_long_mode(m_Satellites.summary, LV_LABEL_LONG_WRAP);

  m_Satellites.table = lv_label_create(cont);
  lv_obj_set_width(m_Satellites.table, LV_PCT(100));
  lv_label_set_long_mode(m_Satellites.table, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(m_Satellites.table, &lv_font_montserrat_12, 0);

  lv_obj_t *hint = lv_label_create(menu.page);
  lv_obj_set_width(hint, LV_PCT(100));
  lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(hint,
                    "* used in fix. Under 30 dB on most satellites means blocked, over 40 on four "
                    "or more means a fix is close.");

  m_SatTimer = lv_timer_create(
      [](lv_timer_t *t) {
        FURBLE_SIM_TIMER_FIRE("gps_sat_timer");
        auto *ui = static_cast<UI *>(lv_timer_get_user_data(t));
        const auto report = GPS::getInstance().getSatelliteReport();

        const char *fixName = "no fix";
        if (report.dop.fix_type == 2) {
          fixName = "2D";
        } else if (report.dop.fix_type == 3) {
          fixName = "3D";
        }
        setLabelTextFmtIfChanged(
            ui->m_Satellites.summary, "%s  %u/%u used\npdop %.1f hdop %.1f vdop %.1f", fixName,
            static_cast<unsigned>(report.used), static_cast<unsigned>(report.in_view),
            report.dop.pdop, report.dop.hdop, report.dop.vdop);

        static const char *const sysName[] = {"?", "GP", "GL", "GA", "BD", "QZ"};
        std::string text;
        for (const auto &sat : report.satellites) {
          const char *sys = (sat.constellation <= 5) ? sysName[sat.constellation] : "?";
          char line[40];
          snprintf(line, sizeof(line), "%s%-3u %2u dB %s\n", sys, sat.prn, sat.snr,
                   sat.used ? "*" : " ");
          text += line;
        }
        if (text.empty()) {
          text = "no satellites yet";
        }
        if (text != ui->m_Satellites.tableText) {
          ui->m_Satellites.tableText = text;
          lv_label_set_text(ui->m_Satellites.table, text.c_str());
        }
      },
      1000, this);
  lv_timer_pause(m_SatTimer);

  // parse GSV and GSA only while the page is open
  lv_obj_add_event_cb(
      menu.button,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        GPS::getInstance().setSatelliteCapture(true);
        lv_timer_resume(ui->m_SatTimer);
        lv_obj_add_event_cb(m_MainMenu.main, gpsSatStop, LV_EVENT_CLICKED, ui);
      },
      LV_EVENT_CLICKED, this);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::gpsSatStop(lv_event_t *e) {
  auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
  auto *target = static_cast<lv_obj_t *>(lv_event_get_target(e));
  lv_timer_pause(ui->m_SatTimer);
  GPS::getInstance().setSatelliteCapture(false);
  lv_obj_remove_event_cb(target, gpsSatStop);
}

void UI::addFeaturesMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_FeaturesStr, &icon_wand_stars, true, parent);

  lv_obj_t *buttonMode =
      addRollerItem(menu.page, Settings::get(Settings::BUTTON_MODE).name, "Two-button\nOne-button");
  const std::string mode = Settings::load<Settings::BUTTON_MODE>();
  const uint32_t selected = mode == Settings::BUTTON_MODE_ONE_BUTTON_VALUE
                                ? Settings::BUTTON_MODE_ONE_BUTTON
                                : Settings::BUTTON_MODE_TWO_BUTTON;
  lv_roller_set_selected(buttonMode, selected, LV_ANIM_OFF);
  lv_obj_add_event_cb(
      buttonMode,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        const uint32_t selected = lv_roller_get_selected(roller);
        if (selected > Settings::BUTTON_MODE_ONE_BUTTON) {
          return;
        }
        const char *mode = selected == Settings::BUTTON_MODE_ONE_BUTTON
                               ? Settings::BUTTON_MODE_ONE_BUTTON_VALUE
                               : Settings::BUTTON_MODE_TWO_BUTTON_VALUE;
        Settings::save<std::string>(Settings::BUTTON_MODE, mode);
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  // Static, non-focusable hint under the roller. The one-button gestures are
  // not obvious, so describe them where the user picks the mode. It is a plain
  // label, never added to an input group and never clickable, so it does not
  // take encoder focus or draw a focus ring. Always shown so the gestures are
  // discoverable before one-button mode is enabled.
  lv_obj_t *buttonModeHint = lv_label_create(menu.page);
  lv_obj_set_width(buttonModeHint, LV_PCT(100));
  lv_label_set_long_mode(buttonModeHint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(buttonModeHint,
                    "One-button: hold=focus, double-click=shoot, click+hold=hold shutter");

  addSettingItem(menu.page, NULL, Settings::AUTOCONNECT);
  addSettingItem(menu.page, NULL, Settings::FAUXNY);
  addSettingItem(menu.page, NULL, Settings::RECONNECT);
  addSettingItem(menu.page, NULL, Settings::RECON_BACKOFF);
  addSettingItem(menu.page, NULL, Settings::MULTICONNECT);
  addSettingItem(menu.page, NULL, Settings::COMPANION);
#if defined(FURBLE_M5STICKS3)
  addSettingItem(menu.page, NULL, Settings::WATCHDOG);
#endif
  addSettingItem(menu.page, NULL, Settings::PRESET_PICKER);
  addSettingItem(menu.page, NULL, Settings::BOOT_SPLASH);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addIRMenu(void) {
  menu_t &menu = addMenu(m_IRStr, &icon_remote_gen);
  lv_obj_set_flex_flow(menu.page, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(menu.page, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  lv_obj_t *fire = lv_button_create(menu.page);
  lv_obj_set_width(fire, LV_PCT(80));
  lv_obj_t *label = lv_label_create(fire);
  lv_label_set_text(label, "Fire");
  lv_obj_center(label);
  addToInputGroup(menu.group, fire);

  lv_obj_add_event_cb(
      fire,
      [](lv_event_t *e) {
        (void)e;
        IR::getInstance().fire();
      },
      LV_EVENT_CLICKED, NULL);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
  updateIRMenuVisibility();
}

lv_obj_t *UI::addSpinItem(lv_obj_t *page, const char *item, Intervalometer::Spinner &spinner) {
  spinner.m_Button = lv_menu_cont_create(page);
  // Keep both the name and value whole. A narrow row wraps the value below the
  // name and the page scrolls vertically rather than clipping either string.
  lv_obj_set_flex_flow(spinner.m_Button, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_add_flag(spinner.m_Button, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
#if FURBLE_PANEL_80X160
  // The Bulb page has one narrow Duration row; its default flex gap adds 8 px
  // without improving the two-line name/value layout.
  lv_obj_set_style_pad_row(spinner.m_Button, 0, LV_STATE_DEFAULT);
  // Use the full narrow row width, matching the Plus/S3 spinner layout. The
  // shared helper serves Bulb Duration and all Intervalometer value rows.
  lv_obj_set_style_pad_left(spinner.m_Button, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(spinner.m_Button, 0, LV_STATE_DEFAULT);
  // 80x160 is the shortest panel. Remove the per-row padding so the Count,
  // Delay, Shutter and Wait rows keep their complete values in the narrow width.
  lv_obj_set_style_pad_top(spinner.m_Button, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(spinner.m_Button, 0, LV_STATE_DEFAULT);
#elif FURBLE_PANEL_135X240
  // Keep the vertical breathing room, but not horizontal padding: at the Large
  // font "999 mins" is 103 px, exactly the narrowed row's outer width.
  // Spending four of those pixels on padding wraps the value to a second line
  // and pushes the Bulb page below the physical-button viewport.
  lv_obj_set_style_pad_top(spinner.m_Button, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(spinner.m_Button, 2, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_left(spinner.m_Button, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(spinner.m_Button, 0, LV_STATE_DEFAULT);
#endif

  spinner.m_Label = lv_label_create(spinner.m_Button);
  lv_label_set_text(spinner.m_Label, item);
  // Both labels keep their natural width for the row's line-break decision.
  // When they do not fit together, ROW_WRAP moves the value to the next line.
  lv_obj_set_width(spinner.m_Label, LV_SIZE_CONTENT);
  lv_label_set_long_mode(spinner.m_Label, LV_LABEL_LONG_WRAP);
  lv_obj_add_flag(spinner.m_Label, LV_OBJ_FLAG_USER_1);

  spinner.m_Value = lv_label_create(spinner.m_Button);
  // Usually at its natural width, right of the name. Cap an exceptionally wide
  // value at the row and wrap it so every digit and unit remains visible. It
  // does not animate: a scrolling value hides most of itself at any instant
  // and repaints the row every frame for as long as the page is open.
  lv_label_set_long_mode(spinner.m_Value, LV_LABEL_LONG_WRAP);
  // This value deliberately wraps to preserve every digit and unit.
  lv_obj_add_flag(spinner.m_Value, LV_OBJ_FLAG_USER_1);
  lv_obj_set_style_text_align(spinner.m_Value, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

  lv_obj_add_event_cb(
      spinner.m_Value,
      [](lv_event_t *e) {
        auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
        spinner->update();
      },
      LV_EVENT_REFRESH, &spinner);

  return spinner.m_Button;
}

void UI::addSpinnerPage(const menu_t &parent, const char *item, Intervalometer::Spinner &spinner) {
  menu_t &menu = addMenu(item, NULL, false, parent);
  menu.button = addSpinItem(parent.page, item, spinner);

  addToInputGroup(m_Group, menu.button);

  lv_obj_set_flex_flow(menu.page, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scrollbar_mode(menu.page, LV_SCROLLBAR_MODE_OFF);
  spinner.m_RowInfinite = lv_obj_create(menu.page);
  lv_obj_set_size(spinner.m_RowInfinite, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_layout(spinner.m_RowInfinite, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(spinner.m_RowInfinite, LV_FLEX_FLOW_ROW);
  lv_obj_t *label = lv_label_create(spinner.m_RowInfinite);
  lv_label_set_text(label, "Infinite");
  setStaticLabelMode(label);
  lv_obj_set_flex_grow(label, 1);
  spinner.m_SwitchInfinite = lv_switch_create(spinner.m_RowInfinite);
  lv_obj_add_flag(spinner.m_SwitchInfinite, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, spinner.m_SwitchInfinite);
  if (spinner.m_SpinValue.m_Unit == SpinValue::UNIT_INF) {
    lv_obj_add_state(spinner.m_SwitchInfinite, LV_STATE_CHECKED);
  } else {
    lv_obj_remove_state(spinner.m_SwitchInfinite, LV_STATE_CHECKED);
  }

  if (!spinner.m_Infinite) {
    lv_obj_add_flag(spinner.m_RowInfinite, LV_OBJ_FLAG_HIDDEN);
  }

  lv_obj_add_event_cb(
      spinner.m_SwitchInfinite,
      [](lv_event_t *e) {
        auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
        spinner->update();
      },
      LV_EVENT_VALUE_CHANGED, &spinner);

  spinner.m_RowSpinners = lv_obj_create(menu.page);
  lv_obj_set_size(spinner.m_RowSpinners, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_layout(spinner.m_RowSpinners, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(spinner.m_RowSpinners, LV_FLEX_FLOW_ROW);

  switch (M5.getBoard()) {
    case m5::board_t::board_M5StickC:
    case m5::board_t::board_M5StickCPlus2:
    case m5::board_t::board_M5StickCPlus:
    case m5::board_t::board_M5StickS3:
      lv_obj_set_flex_align(spinner.m_RowSpinners, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                            LV_FLEX_ALIGN_CENTER);
      break;

    default:
      lv_obj_set_flex_align(spinner.m_RowSpinners, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                            LV_FLEX_ALIGN_CENTER);
      break;
  }

  for (auto &r : spinner.m_Roller) {
    r = lv_roller_create(spinner.m_RowSpinners);
    lv_obj_add_flag(r, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_roller_set_options(r, Intervalometer::Spinner::m_SpinDigitRoller, LV_ROLLER_MODE_INFINITE);

    lv_roller_set_visible_row_count(r, 2);
    addToInputGroup(m_Group, r);
    lv_obj_add_event_cb(
        r,
        [](lv_event_t *e) {
          auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
          lv_obj_send_event(spinner->m_Value, LV_EVENT_REFRESH, spinner);
        },
        LV_EVENT_VALUE_CHANGED, &spinner);
  }

  if (spinner.supportsPresetPicker()
      || (!spinner.m_FixedUnit && (spinner.m_SpinValue.m_Unit != SpinValue::UNIT_NIL)
          && (spinner.m_SpinValue.m_Unit != SpinValue::UNIT_INF))) {
    spinner.m_RollerUnit = lv_roller_create(spinner.m_RowSpinners);
    lv_obj_add_flag(spinner.m_RollerUnit, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_roller_set_options(spinner.m_RollerUnit, Intervalometer::Spinner::m_SpinUnitsRoller,
                          LV_ROLLER_MODE_INFINITE);

    lv_obj_add_event_cb(
        spinner.m_RollerUnit,
        [](lv_event_t *e) {
          auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
          lv_obj_send_event(spinner->m_Value, LV_EVENT_REFRESH, spinner);
        },
        LV_EVENT_VALUE_CHANGED, &spinner);

    addToInputGroup(m_Group, spinner.m_RollerUnit);
  }

  if (spinner.supportsPresetPicker()) {
    spinner.m_PresetRow = lv_obj_create(menu.page);
    lv_obj_set_size(spinner.m_PresetRow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(spinner.m_PresetRow, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(spinner.m_PresetRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(spinner.m_PresetRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    spinner.m_PresetMinus = lv_button_create(spinner.m_PresetRow);
    lv_obj_set_style_bg_image_src(spinner.m_PresetMinus, LV_SYMBOL_MINUS, 0);
    lv_obj_set_size(spinner.m_PresetMinus, 40, 40);

    spinner.m_PresetValue = lv_label_create(spinner.m_PresetRow);
    lv_obj_set_flex_grow(spinner.m_PresetValue, 1);
    lv_obj_set_style_text_align(spinner.m_PresetValue, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(spinner.m_PresetValue, &lv_font_montserrat_16, 0);

    spinner.m_PresetPlus = lv_button_create(spinner.m_PresetRow);
    lv_obj_set_style_bg_image_src(spinner.m_PresetPlus, LV_SYMBOL_PLUS, 0);
    lv_obj_set_size(spinner.m_PresetPlus, 40, 40);

    lv_obj_add_event_cb(
        spinner.m_PresetMinus,
        [](lv_event_t *e) {
          auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
          lv_event_code_t code = lv_event_get_code(e);
          if ((code == LV_EVENT_PRESSED) || (code == LV_EVENT_LONG_PRESSED_REPEAT)) {
            spinner->stepPreset(-1);
          }
        },
        LV_EVENT_ALL, &spinner);
    lv_obj_add_event_cb(
        spinner.m_PresetPlus,
        [](lv_event_t *e) {
          auto *spinner = static_cast<Intervalometer::Spinner *>(lv_event_get_user_data(e));
          lv_event_code_t code = lv_event_get_code(e);
          if ((code == LV_EVENT_PRESSED) || (code == LV_EVENT_LONG_PRESSED_REPEAT)) {
            spinner->stepPreset(1);
          }
        },
        LV_EVENT_ALL, &spinner);

    if (M5.Touch.isEnabled()) {
      // The synthesized A/B/C buttons navigate the group, so the plus and
      // minus buttons have to be group members to be reachable.
      lv_group_add_obj(m_Group, spinner.m_PresetMinus);
      lv_group_add_obj(m_Group, spinner.m_PresetPlus);
    } else {
      // The physical keys step directly, the on-screen buttons only waste
      // width on the small displays.
      lv_obj_add_flag(spinner.m_PresetMinus, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(spinner.m_PresetPlus, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_add_flag(spinner.m_PresetRow, LV_OBJ_FLAG_HIDDEN);
  }

  // squeeze width for smaller displays
  switch (M5.getBoard()) {
    case m5::board_t::board_M5StickC:
      __attribute__((fallthrough));
    case m5::board_t::board_M5StickCPlus2:
    case m5::board_t::board_M5StickCPlus:
    case m5::board_t::board_M5StickS3:
      // One row, scrolled sideways when it runs out of width. Master already
      // did this on the 80x160 board; the 135 px panels need it too once the
      // row keeps the legend's column clear, and at the largest text size four
      // rollers do not fit either panel. Scrolling keeps every roller its full
      // size and reachable; wrapping the unit roller made it read as a separate
      // control and shrinking the rollers is the squeeze this page must not do.
      lv_obj_set_flex_align(spinner.m_RowSpinners, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                            LV_FLEX_ALIGN_CENTER);
      lv_obj_add_flag(spinner.m_RowSpinners, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_set_scrollbar_mode(spinner.m_RowSpinners, LV_SCROLLBAR_MODE_OFF);
      lv_obj_set_scroll_dir(spinner.m_RowSpinners, LV_DIR_HOR);
      // All four rollers stay on one row. What gives is the space between and
      // inside them, not the row: a wrapped unit roller reads as a second
      // control. The row keeps the legend's column clear like any other row
      // level with it, so the four have to fit what is left.
      lv_obj_set_style_pad_column(spinner.m_RowSpinners, 0, LV_STATE_DEFAULT);
      for (auto &r : spinner.m_Roller) {
        lv_obj_set_style_pad_left(r, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_right(r, 0, LV_STATE_DEFAULT);
      }

      if (spinner.m_RollerUnit != nullptr) {
        lv_obj_set_style_pad_left(spinner.m_RollerUnit, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_right(spinner.m_RollerUnit, 0, LV_STATE_DEFAULT);
      }

      if (spinner.m_PresetRow != nullptr) {
        // squeeze the preset row too so the value label gets the width
        lv_obj_set_style_pad_left(spinner.m_PresetRow, 2, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_right(spinner.m_PresetRow, 2, LV_STATE_DEFAULT);
      }
      break;
    default:
      break;
  }

  spinner.updateLabels();

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addTimeMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_TimeStr, &icon_timer, true, parent);

  // Content height, so the page scrolls when the rows do not fit. A full-page
  // container became its own scroller on 80x160 and drew the UTC row below
  // its box. On the wider panels the container now ends above the floating
  // legend band, so its rows keep the full width.
  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(cont, 2, 0);
  lv_obj_set_style_pad_left(cont, 0, 0);
  lv_obj_set_style_pad_right(cont, 0, 0);
  lv_obj_set_style_pad_top(cont, 6, 0);
  lv_obj_set_style_pad_row(cont, 2, 0);
  lv_obj_set_style_text_font(cont, &lv_font_montserrat_10, 0);

  lv_obj_t *zoneLabel = lv_label_create(cont);
  lv_obj_set_width(zoneLabel, LV_PCT(100));
  lv_label_set_text(zoneLabel, "Time zone: UTC (manual)");
  lv_obj_set_style_text_font(zoneLabel, &lv_font_montserrat_10, 0);
  lv_obj_set_style_text_align(zoneLabel, LV_TEXT_ALIGN_CENTER, 0);
  m_Diagnostics.timeZone = zoneLabel;

  // The roller owns a pointer to its option text, so the composed table lives
  // for the process lifetime.
  static const std::string options = Timezone::labels();
  lv_obj_t *roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_roller_set_options(roller, options.c_str(), LV_ROLLER_MODE_NORMAL);
  lv_roller_set_visible_row_count(roller, 1);
  lv_roller_set_selected(
      roller, static_cast<uint32_t>(Timezone::clamp(Settings::load<uint8_t>(Settings::TIMEZONE))),
      LV_ANIM_OFF);
  addToInputGroup(m_Group, roller);
  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<uint8_t>(Settings::TIMEZONE,
                                static_cast<uint8_t>(lv_roller_get_selected(roller)));
      },
      LV_EVENT_VALUE_CHANGED, nullptr);

  // The diagnostics timer fills these rows while the page is open. All three
  // use the small font so Local, UTC, and the effective zone fit beside the
  // roller on the 135x240 Stick panel.
  m_Diagnostics.localTime = addInfoRow(cont);
  lv_obj_set_style_text_font(m_Diagnostics.localTime, &lv_font_montserrat_10, 0);
  lv_label_set_text(m_Diagnostics.localTime, "Local: --");
  m_Diagnostics.utcTime = addInfoRow(cont);
  lv_obj_set_style_text_font(m_Diagnostics.utcTime, &lv_font_montserrat_10, 0);
  lv_label_set_text(m_Diagnostics.utcTime, "UTC: --");

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addIntervalometerMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_IntervalometerStr, &icon_timer, true, parent);
  menu_t &menuIntervalRun = addMenu(m_IntervalometerRunStr, NULL, false, menu);

  m_IntervalStart = lv_button_create(menu.page);
  lv_obj_t *label = lv_label_create(m_IntervalStart);
  lv_label_set_text(label, "Start");
  lv_obj_center(label);
  lv_obj_add_flag(m_IntervalStart, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, m_IntervalStart);

  addSpinnerPage(menu, m_IntervalCountStr, m_Intervalometer.m_Count);
  addSpinnerPage(menu, m_IntervalDelayStr, m_Intervalometer.m_Delay);
  addSpinnerPage(menu, m_IntervalShutterStr, m_Intervalometer.m_Shutter);
  addSpinnerPage(menu, m_IntervalWaitStr, m_Intervalometer.m_Wait);
  lv_obj_t *sleepRow = addSettingItem(menu.page, NULL, Settings::IVL_SLEEP);
  addSpinnerPage(menu, m_IntervalSleepThresholdStr, m_Intervalometer.m_SleepThreshold);
  // The threshold row is revealed beside the floating right indicator on Stick
  // layouts. Keep its name and value inside the reserved column; without this,
  // the wrapped value leaves the long row label under the indicator.
  if (const int32_t reserve = floatingIndicatorReserve(); reserve > 0) {
    lv_obj_set_style_pad_right(m_Intervalometer.m_SleepThreshold.m_Button, reserve, LV_PART_MAIN);
    lv_obj_set_width(m_Intervalometer.m_SleepThreshold.m_Label, LV_PCT(100));
    lv_label_set_long_mode(m_Intervalometer.m_SleepThreshold.m_Label, LV_LABEL_LONG_WRAP);
  }

  if (!Platform::getInstance().canTimedWake()) {
    lv_obj_add_flag(lv_obj_get_parent(sleepRow), LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(m_Intervalometer.m_SleepThreshold.m_Button, LV_OBJ_FLAG_HIDDEN);
  } else if (!Settings::load<Settings::IVL_SLEEP>()) {
    lv_obj_add_flag(m_Intervalometer.m_SleepThreshold.m_Button, LV_OBJ_FLAG_HIDDEN);
  }

  // Reflect count infinite or not
  m_Intervalometer.m_Count.update();

  lv_obj_add_flag(m_IntervalStart, LV_OBJ_FLAG_HIDDEN);

  lv_obj_add_event_cb(
      m_IntervalStart,
      [](lv_event_t *e) {
        auto *timer = static_cast<lv_timer_t *>(lv_event_get_user_data(e));
        auto *interval = static_cast<Intervalometer *>(lv_timer_get_user_data(timer));

        interval->startNewRun();
        interval->m_State = Intervalometer::STATE_IDLE;
        m_IntervalCountdownActive = false;
        m_IntervalLastAnnouncedSecond = 0;
        // Announce WAIT before the timer's first tick sets it. The gesture guard
        // needs the run to be visible immediately; the cost is that the console
        // status and the companion report WAIT for one 5 ms tick before the
        // state machine gets there.
        m_IntervalometerState.store(static_cast<uint8_t>(Intervalometer::STATE_WAIT));
        // A run starts now, not at the period the timer carried over from the
        // previous run, which after a finished frame is the Delay.
        armIntervalTimer(timer);

        lv_timer_resume(m_IntervalPageRefresh);
        lv_timer_ready(m_IntervalPageRefresh);
      },
      LV_EVENT_CLICKED, m_IntervalTimer);

  lv_obj_t *cont = lv_menu_cont_create(menuIntervalRun.page);
  lv_obj_set_height(cont, LV_PCT(100));
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  m_Intervalometer.m_StateLabel = lv_label_create(cont);
  m_Intervalometer.m_CountLabel = lv_label_create(cont);
  m_Intervalometer.m_RemainingLabel = lv_label_create(cont);

  m_IntervalStop = lv_button_create(cont);
  lv_obj_t *stopLabel = lv_label_create(m_IntervalStop);
  lv_label_set_text(stopLabel, "Stop");
  lv_obj_add_flag(m_IntervalStop, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, m_IntervalStop);
  lv_obj_add_event_cb(
      m_IntervalStop,
      [](lv_event_t *e) {
        auto *timer = static_cast<lv_timer_t *>(lv_event_get_user_data(e));
        auto *interval = static_cast<Intervalometer *>(lv_timer_get_user_data(timer));
        auto &control = Control::getInstance();

        // pause all interval timers
        lv_timer_pause(timer);
        lv_timer_pause(m_IntervalPageRefresh);
        m_IntervalCountdownActive = false;
        m_IntervalLastAnnouncedSecond = 0;
        interval->clearResume();
        interval->m_CountShots = 0;
        m_IntervalometerState.store(static_cast<uint8_t>(Intervalometer::STATE_IDLE));

        // reset the run state so a subsequent start begins a fresh run, and
        // mirror it to the atomic the console status query reads
        interval->m_State = Intervalometer::STATE_IDLE;
        m_IntervalometerState.store(static_cast<uint8_t>(Intervalometer::STATE_IDLE));

        // release shutter and exit
        control.sendCommand(Control::CMD_SHUTTER_RELEASE);
        lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
        lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
      },
      LV_EVENT_CLICKED, m_IntervalTimer);

  m_IntervalPageRefresh = lv_timer_create(
      [](lv_timer_t *timer) {
        FURBLE_SIM_TIMER_FIRE("interval_page_refresh");
        auto *label = static_cast<lv_obj_t *>(lv_timer_get_user_data(timer));
        uint32_t now = tick();
        uint32_t remaining = Time::deadlineReached(now, m_IntervalNext) ? 0 : m_IntervalNext - now;
        SpinValue::hms_t hms = SpinValue::toHMS(remaining);
        setLabelTextFmtIfChanged(label, "%02lu:%02lu:%02lu", static_cast<unsigned long>(hms.hours),
                                 static_cast<unsigned long>(hms.minutes),
                                 static_cast<unsigned long>(hms.seconds));

        if (!m_IntervalCountdownActive || (remaining == 0)) {
          m_IntervalLastAnnouncedSecond = 0;
        } else if (remaining > 3000) {
          m_IntervalLastAnnouncedSecond = 0;
        } else {
          uint8_t second = static_cast<uint8_t>((remaining + 999) / 1000);
          if ((second >= 1) && (second <= 3) && (second != m_IntervalLastAnnouncedSecond)) {
            Feedback::getInstance().signal(Feedback::COUNTDOWN);
            m_IntervalLastAnnouncedSecond = second;
          }
        }
      },
      333, m_Intervalometer.m_RemainingLabel);
  lv_timer_pause(m_IntervalPageRefresh);

  lv_menu_set_load_page_event(menuIntervalRun.main, m_IntervalStart, menuIntervalRun.page);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::bulbRefresh(void) {
  uint32_t now = tick();
  uint32_t remaining = Time::deadlineReached(now, m_BulbEnd) ? 0 : m_BulbEnd - now;
  SpinValue::hms_t hms = SpinValue::toHMS(remaining);
  setLabelTextFmtIfChanged(
      m_Bulb.m_RemainingLabel, "%02lu:%02lu:%02lu", static_cast<unsigned long>(hms.hours),
      static_cast<unsigned long>(hms.minutes), static_cast<unsigned long>(hms.seconds));
}

void UI::bulbStart(void) {
  if (m_Bulb.m_State == Bulb::STATE_RUNNING) {
    return;
  }
  // Bulb needs a release command that ends a held exposure. Ricoh has no stop
  // primitive, so the countdown could never end the exposure. Refuse instead of
  // starting a timer that cannot finish the shot.
  if (!m_CapabilityBulb) {
    ESP_LOGW("ui", "Bulb refused: the connected camera cannot end a held exposure");
    return;
  }

  uint32_t duration = m_Bulb.m_Duration.m_SpinValue.toMilliseconds();
  m_Bulb.m_State = Bulb::STATE_RUNNING;
  m_Bulb.m_StartedAt = tick();

  lv_label_set_text(m_Bulb.m_StateLabel, "Exposing");
  lv_label_set_text(m_Bulb.m_ActionLabel, "Stop");

  // Hold the shutter with the same lock the remote page uses.
  shutterLock(Control::getInstance());

  m_BulbEnd = m_Bulb.m_StartedAt + duration;
  lv_timer_set_period(m_BulbTimer, duration);
  lv_timer_reset(m_BulbTimer);
  lv_timer_resume(m_BulbTimer);

  bulbRefresh();
  lv_timer_resume(m_BulbPageRefresh);
}

void UI::bulbComplete(void) {
  if (m_Bulb.m_State != Bulb::STATE_RUNNING) {
    return;
  }

  uint32_t now = tick();
  uint32_t elapsed = now - m_Bulb.m_StartedAt;
  SpinValue::hms_t hms = SpinValue::toHMS(elapsed);

  m_Bulb.m_State = Bulb::STATE_DONE;
  lv_timer_pause(m_BulbTimer);
  lv_timer_pause(m_BulbPageRefresh);

  // The state guard makes a late timer callback unable to release twice.
  shutterUnlock(Control::getInstance());

  // Show the next exposure length while the completed exposure remains visible.
  m_BulbEnd = now + m_Bulb.m_Duration.m_SpinValue.toMilliseconds();
  bulbRefresh();
  lv_label_set_text_fmt(
      m_Bulb.m_StateLabel, "Done (%02lu:%02lu:%02lu)", static_cast<unsigned long>(hms.hours),
      static_cast<unsigned long>(hms.minutes), static_cast<unsigned long>(hms.seconds));
  lv_label_set_text(m_Bulb.m_ActionLabel, "Restart");
}

void UI::bulbStop(void) {
  lv_timer_pause(m_BulbTimer);
  lv_timer_pause(m_BulbPageRefresh);

  if (m_Bulb.m_State == Bulb::STATE_RUNNING) {
    m_Bulb.m_State = Bulb::STATE_IDLE;

    // no-op if the shutter is not held
    shutterUnlock(Control::getInstance());
  } else if (m_Bulb.m_State == Bulb::STATE_DONE) {
    m_Bulb.m_State = Bulb::STATE_IDLE;
  }

  m_BulbEnd = tick();
  bulbRefresh();
}

void UI::updateBulbModeHint(void) {
  // Keep this setter as the hook for future BLE detected camera mode status.
  lv_label_set_text(m_Bulb.m_ModeHintLabel, m_BulbModeHintStr);
}

void UI::addBulbMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_RemoteBulb, &icon_camera, true, parent);
  menu_t &menuBulbRun = addMenu(m_BulbRunStr, NULL, false, menu);

  addSpinnerPage(menu, m_BulbDurationStr, m_Bulb.m_Duration);

  m_Bulb.m_ModeHintLabel = lv_label_create(menu.page);
  lv_obj_set_width(m_Bulb.m_ModeHintLabel, LV_PCT(100));
  // A sentence, not a row label: it wraps over as many lines as it needs in the
  // reserved row width, left aligned. Keep the wording short enough that the
  // 80 px panel does not turn the compact page into a scroll page.
  lv_label_set_long_mode(m_Bulb.m_ModeHintLabel, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(m_Bulb.m_ModeHintLabel, &lv_font_montserrat_12, LV_PART_MAIN);
  lv_obj_set_style_text_align(m_Bulb.m_ModeHintLabel, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
  updateBulbModeHint();

  m_BulbStart = lv_button_create(menu.page);
  // Establish the parent width before the percentage-sized label is created;
  // otherwise LVGL can shrink-wrap both to zero width on narrow panels.
  lv_obj_set_width(m_BulbStart, LV_PCT(100));
  lv_obj_t *startLabel = lv_label_create(m_BulbStart);
  lv_label_set_text(startLabel, "Start");
  lv_obj_set_width(startLabel, LV_PCT(100));
  lv_obj_set_style_text_align(startLabel, LV_TEXT_ALIGN_CENTER, 0);
#if FURBLE_PANEL_80X160
  // The floating legend narrows this button to 48 px. Remove the theme's
  // horizontal padding so the 24 px Start label remains complete, and trim
  // one more pixel from each vertical edge to keep the compact page fitted.
  lv_obj_set_style_pad_left(m_BulbStart, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_right(m_BulbStart, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_top(m_BulbStart, 6, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(m_BulbStart, 6, LV_STATE_DEFAULT);
#endif
  lv_obj_center(startLabel);
  lv_obj_add_flag(m_BulbStart, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, m_BulbStart);

  lv_obj_add_event_cb(
      m_BulbStart,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->bulbStart();
      },
      LV_EVENT_CLICKED, this);

  // Non-blocking reconnect banner overlaid on the full-screen Bulb page, the
  // sibling of the Remote shutter banner (see addConnectedMenu). The Bulb page is
  // equally full screen and equally a place shots are taken, so a mid-session
  // drop must surface here too rather than only on the small shared status icon.
  // Same look and rules as the shutter banner: floating so it never joins the
  // page layout or covers the duration picker and Start button, hidden until
  // updateRemoteReconnect shows it, red Bluetooth icon over "Reconnecting" (or
  // "Reconnecting (i/n)") text, icon-only on the narrow StickC panel.
  m_BulbReconnect = lv_obj_create(menu.page);
  lv_obj_remove_style_all(m_BulbReconnect);
  lv_obj_set_size(m_BulbReconnect, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_layout(m_BulbReconnect, LV_LAYOUT_FLEX);
  // Stack the icon over the text so the badge width is the wider of the two (the
  // text), keeping "Reconnecting (i/n)" inside the narrow 135 px panel.
  lv_obj_set_flex_flow(m_BulbReconnect, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(m_BulbReconnect, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(m_BulbReconnect, 2, 0);
  lv_obj_set_style_pad_row(m_BulbReconnect, 0, 0);
  lv_obj_set_style_radius(m_BulbReconnect, 4, 0);
  lv_obj_set_style_bg_opa(m_BulbReconnect, LV_OPA_70, 0);
  lv_obj_set_style_bg_color(m_BulbReconnect, lv_color_black(), 0);
  lv_obj_clear_flag(m_BulbReconnect, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(m_BulbReconnect, LV_OBJ_FLAG_FLOATING);
  lv_obj_align(m_BulbReconnect, LV_ALIGN_TOP_LEFT, 1, 1);
  lv_obj_add_flag(m_BulbReconnect, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *bulbReconnectIcon = lv_image_create(m_BulbReconnect);
  lv_image_set_src(bulbReconnectIcon, &icon_bluetooth);
  // Recolor the shared Bluetooth glyph red rather than shipping a new compressed
  // asset, so there is no extra decompress cost.
  lv_obj_set_style_image_recolor(bulbReconnectIcon, lv_palette_main(LV_PALETTE_RED), 0);
  lv_obj_set_style_image_recolor_opa(bulbReconnectIcon, LV_OPA_COVER, 0);

  m_BulbReconnectLabel = lv_label_create(m_BulbReconnect);
  lv_obj_set_style_text_color(m_BulbReconnectLabel, lv_palette_main(LV_PALETTE_RED), 0);
  // The board's Small font keeps "Reconnecting (i/n)" within even the 135 px
  // panel width.
  lv_obj_set_style_text_font(m_BulbReconnectLabel, fontForTextSize(Settings::TEXT_SIZE_SMALL), 0);
  // Wrap within a width capped to the panel so a long dropped-camera name (the
  // shared banner helper appends it when one of several cameras is down) wraps
  // onto more lines instead of overflowing the right edge, exactly as the
  // shutter banner does. The chip still hugs the short "Reconnecting" text until
  // a name widens it, and it stays floating top-left clear of the bulb controls.
  lv_label_set_long_mode(m_BulbReconnectLabel, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_max_width(m_BulbReconnectLabel, m_Width > 8 ? m_Width - 8 : 0, 0);
  lv_obj_set_style_text_align(m_BulbReconnectLabel, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(m_BulbReconnectLabel, "Reconnecting");

  // The 80 px StickC panel is too narrow to fit the text even at the Small font,
  // so drop the label there and keep just the red Bluetooth icon (the connected
  // page title still carries the wording).
  if (m_Width < 110) {
    lv_obj_add_flag(m_BulbReconnectLabel, LV_OBJ_FLAG_HIDDEN);
  }

  lv_obj_t *cont = lv_menu_cont_create(menuBulbRun.page);
  lv_obj_set_height(cont, LV_PCT(100));
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  m_Bulb.m_StateLabel = lv_label_create(cont);
  m_Bulb.m_RemainingLabel = lv_label_create(cont);

  m_BulbStop = lv_button_create(cont);
  m_Bulb.m_ActionLabel = lv_label_create(m_BulbStop);
  lv_label_set_text(m_Bulb.m_ActionLabel, "Stop");
  lv_obj_add_flag(m_BulbStop, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, m_BulbStop);
  lv_obj_add_event_cb(
      m_BulbStop,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));

        if (ui->m_Bulb.m_State == Bulb::STATE_DONE) {
          ui->bulbStart();
          return;
        }

        // Cancel the exposure, release the shutter, and exit.
        ui->bulbStop();
        lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
        lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
      },
      LV_EVENT_CLICKED, this);

  // one shot exposure timer, the period is the exposure duration
  m_BulbTimer = lv_timer_create(
      [](lv_timer_t *timer) {
        FURBLE_SIM_TIMER_FIRE("bulb_timer");
        auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
        ui->bulbComplete();
      },
      1000, this);
  lv_timer_pause(m_BulbTimer);

  m_BulbPageRefresh = lv_timer_create(
      [](lv_timer_t *timer) {
        FURBLE_SIM_TIMER_FIRE("bulb_page_refresh");
        auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
        ui->bulbRefresh();
      },
      333, this);
  lv_timer_pause(m_BulbPageRefresh);

  bulbRefresh();

  lv_menu_set_load_page_event(menuBulbRun.main, m_BulbStart, menuBulbRun.page);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addDisplayMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_DisplayStr, &icon_settings_brightness, true, parent);
  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  // Let the page scroll when these seven widgets exceed the viewport on every
  // panel. A fixed-height container plus SPACE_EVENLY has negative free space
  // on narrow touch and physical layouts, drawing adjacent controls over one
  // another. Keep one content-sized layout for all display variants.
  lv_obj_set_height(cont, LV_SIZE_CONTENT);
  lv_obj_set_style_pad_top(cont, 0, LV_STATE_DEFAULT);
  lv_obj_set_style_pad_bottom(cont, 0, LV_STATE_DEFAULT);
  // Keep the focused control's outline and padding clear of adjacent labels.
  // The 8 px gap exceeds the themed 3 px outline plus 2 px outline padding
  // while preserving the native content-sized column and scroll behavior.
  lv_obj_set_style_pad_row(cont, 8, LV_STATE_DEFAULT);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  // Add brightness control
  lv_obj_t *label = lv_label_create(cont);
  lv_label_set_text(label, "Brightness");
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  lv_obj_t *slider = lv_slider_create(cont);
  lv_obj_set_width(slider, LV_PCT(90));
  lv_obj_add_flag(slider, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, slider);

  // m_BrightnessSteps * 16 == 256 == black screen :(
  // limit maximum to m_BrightnessSteps * (16 - 1)
  lv_slider_set_range(slider, m_MinimumBrightness / m_BrightnessSteps, m_BrightnessSteps - 1);

  uint8_t brightness = Settings::load<Settings::BRIGHTNESS>();
  lv_slider_set_value(slider, brightness / m_BrightnessSteps, LV_ANIM_ON);

  lv_obj_add_event_cb(
      slider,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        lv_event_code_t code = lv_event_get_code(e);

        switch (code) {
          case LV_EVENT_VALUE_CHANGED:
          {
            auto brightness = lv_slider_get_value(slider) * m_BrightnessSteps;
            Display::setBrightness(brightness);
            break;
          }
          case LV_EVENT_FOCUSED:
            if (lv_obj_has_state(slider, LV_STATE_EDITED)) {
              ui->configureControl(ControlMode::SLIDER);
            } else {
              ui->configureControl(ControlMode::MENU);
            }
            break;
          default:
            break;
        }
      },
      LV_EVENT_ALL, this);

  lv_obj_add_event_cb(
      slider,
      [](lv_event_t *e) {
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        auto brightness = lv_slider_get_value(slider) * m_BrightnessSteps;
        Settings::save<Settings::BRIGHTNESS>(brightness);
      },
      LV_EVENT_RELEASED, NULL);

  // Add inactivity timeout control
  label = lv_label_create(cont);
  lv_label_set_text(label, "Inactivity timeout");
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  lv_obj_t *roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, roller);
  lv_roller_set_options(roller, "Never\n30 secs\n60 secs\n2 mins\n5 mins\n10 mins",
                        LV_ROLLER_MODE_INFINITE);
  // One visible option, not two. This page carries a slider, two rollers, a
  // checkbox row and on some boards a calibration button in a container pinned
  // to the page height, and the second row of each roller is what tipped it
  // over: with no free space left SPACE_EVENLY stacks the rows on top of each
  // other, which is the ten overlapping pairs this page drew at Normal. One row
  // still shows the selected option and the encoder still scrolls the rest.
  lv_roller_set_visible_row_count(roller, M5.Touch.isEnabled() ? 2 : 1);
  uint8_t inactivity = Settings::load<Settings::INACTIVITY>();
  lv_roller_set_selected(roller, inactivityIndex(inactivity), LV_ANIM_ON);

  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        size_t index = lv_roller_get_selected(roller);
        if (index >= m_InactivityValues.size()) {
          index = m_InactivityValues.size() - 1;
        }
        uint8_t inactivity = m_InactivityValues[index];
        Settings::save<Settings::INACTIVITY>(inactivity);
        ui->setInactivityTimeout(inactivity);
      },
      LV_EVENT_VALUE_CHANGED, this);

  // Add screen off control
  label = lv_label_create(cont);
  lv_label_set_text(label, "Screen off");
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, roller);
  lv_roller_set_options(roller,
                        M5.Touch.isEnabled() ? m_DisplayOffTouchOptions : m_DisplayOffOptions,
                        LV_ROLLER_MODE_INFINITE);
  // One visible option, not two. This page carries a slider, two rollers, a
  // checkbox row and on some boards a calibration button in a container pinned
  // to the page height, and the second row of each roller is what tipped it
  // over: with no free space left SPACE_EVENLY stacks the rows on top of each
  // other, which is the ten overlapping pairs this page drew at Normal. One row
  // still shows the selected option and the encoder still scrolls the rest.
  lv_roller_set_visible_row_count(roller, M5.Touch.isEnabled() ? 2 : 1);
  uint8_t displayOff = m_DisplayOffMode;
  if (displayOff > 3) {
    displayOff = 0;
  }
  if (M5.Touch.isEnabled()) {
    // Touch boards have three rows: Dim (0), Off (1), Dim then off (3).
    // Remote-on (2) is not offered and maps to Off.
    if (displayOff == 2) {
      displayOff = 1;
    } else if (displayOff == 3) {
      displayOff = 2;
    }
  }
  lv_roller_set_selected(roller, displayOff, LV_ANIM_ON);

  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        uint8_t displayOff = lv_roller_get_selected(roller);
        if (M5.Touch.isEnabled() && displayOff == 2) {
          displayOff = 3;
        }
        Settings::save<Settings::DISPLAY_OFF>(displayOff);
        ui->m_DisplayOffMode = displayOff;
      },
      LV_EVENT_VALUE_CHANGED, this);

  if (M5.Touch.isEnabled()) {
    lv_obj_t *calibrate_button = lv_button_create(cont);
    lv_obj_t *calibrate_label = lv_label_create(calibrate_button);
    lv_label_set_text(calibrate_label, "Calibrate");
    lv_obj_add_flag(calibrate_button, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    addToInputGroup(m_Group, calibrate_button);

    lv_obj_add_event_cb(
        calibrate_button,
        [](lv_event_t *e) {
          auto *calibrationUI = static_cast<CalibrationUI *>(lv_event_get_user_data(e));
          calibrationUI->calibrate();
        },
        LV_EVENT_CLICKED, &m_CalibrationUI);
  }

  // Add title visibility control
  addSettingItem(cont, NULL, Settings::SHOW_TITLE);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
  // The Legend placement belongs to Display. Add it after the display
  // controls so the existing focus walk and page layout above are unchanged;
  // only the physical-button boards render the row.
  if (legendSelectable()) {
    addLegendMenu(menu);
  }
}

bool UI::legendSelectable(void) {
  // Only the Stick boards float their legends over the page. Everywhere else
  // they are flex children of the navigation bar, so there is nothing to place
  // and the setting would render two identical pages whichever value it held.
  // Keep this board list in step with the legend construction in UI::UI().
  if (M5.Touch.isEnabled()) {
    return false;
  }
  switch (M5.getBoard()) {
    case m5::board_t::board_M5StickC:
    case m5::board_t::board_M5StickCPlus:
    case m5::board_t::board_M5StickCPlus2:
    case m5::board_t::board_M5StickS3:
      return true;
    default:
      return false;
  }
}

bool UI::legendVisible(void) {
  return !legendSelectable() || (m_LegendActive != Settings::LEGEND_OFF);
}

uint8_t UI::legendPlacement(void) {
  if (!legendSelectable()) {
    return Settings::LEGEND_BOTTOM;
  }

  return (m_LegendActive == Settings::LEGEND_OFF || m_LegendActive > Settings::LEGEND_BOTTOM)
             ? Settings::LEGEND_BUTTONS
             : m_LegendActive;
}

void UI::applyLegendVisibility(void) {
  static lv_style_t hiddenStyle;
  static bool hiddenStyleInitialized = false;
  if (!hiddenStyleInitialized) {
    lv_style_init(&hiddenStyle);
    // Hide the complete rendered object without replacing any enabled-mode
    // foreground, background, outline, line or shadow style values.
    lv_style_set_opa(&hiddenStyle, LV_OPA_TRANSP);
    hiddenStyleInitialized = true;
  }
  const bool visible = legendVisible();
  for (lv_obj_t *indicator : {m_Left, m_OK, m_Right, m_ShutterLockIcon}) {
    if (indicator == nullptr) {
      continue;
    }
    // Keep the objects, sizes and input coordinates intact: these buttons are
    // also the physical LV_INDEV_TYPE_BUTTON hit targets. Add only a
    // transparent style in Off mode, so every original enabled-mode style is
    // restored unchanged when the setting is on.
    lv_obj_remove_style(indicator, &hiddenStyle, LV_PART_MAIN);
    if (!visible) {
      lv_obj_add_style(indicator, &hiddenStyle, LV_PART_MAIN);
    }
  }
  if (m_ShutterLegendLine != nullptr) {
    lv_obj_remove_style(m_ShutterLegendLine, &hiddenStyle, LV_PART_MAIN);
    if (!visible) {
      lv_obj_add_style(m_ShutterLegendLine, &hiddenStyle, LV_PART_MAIN);
    }
  }
}

// Where the Right legend is drawn. BUTTONS, the default, is what these boards
// have always shipped: beside the button it names, partway down the right edge.
// BOTTOM puts it in the navigation band with the other two. Page-load layout
// keeps a right column clear only in BUTTONS placement.
void UI::addLegendMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_LegendStr, &icon_settings_remote, true, parent);
  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  lv_obj_t *roller = lv_roller_create(cont);
#if !FURBLE_PANEL_320X240
  lv_obj_set_width(roller, LV_PCT(90));
#endif
  lv_roller_set_options(roller, "Buttons\nBottom\nOff", LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);
  const uint8_t stored = Settings::load<uint8_t>(Settings::LEGEND);
  lv_roller_set_selected(roller, stored <= Settings::LEGEND_OFF ? stored : Settings::LEGEND_BUTTONS,
                         LV_ANIM_OFF);

  lv_obj_t *restart = lv_button_create(cont);
  lv_obj_t *restartLabel = lv_label_create(restart);
  lv_label_set_text(restartLabel, "Restart");
  lv_obj_add_event_cb(
      restart,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
        Settings::save<Settings::LEGEND>(lv_roller_get_selected(roller));
#if FURBLE_HAS_M5PM1
        Platform::getInstance().watchdogEnable(false);
#endif
        Platform::getInstance().restart();
      },
      LV_EVENT_CLICKED, roller);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addTextSizeMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_TextSizeStr, &icon_clear_all_24, true, parent);
  lv_obj_t *cont = lv_menu_cont_create(menu.page);
#if FURBLE_PANEL_80X160
  // The floating legend leaves the explanatory note only 27 px wide. It wraps
  // below the roller, so a fixed-height SPACE_EVENLY container overlaps them.
  // Let the complete controls establish the height and let the page scroll.
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
#else
  lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
#endif
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  lv_obj_t *roller = lv_roller_create(cont);
#if !FURBLE_PANEL_320X240
  lv_obj_set_width(roller, LV_PCT(90));
#endif
  // The 80x160 M5StickC cannot fit the Large font, so it drops Large and offers
  // only Small and Normal. Every other board offers all three.
  const char *options =
      (TextSizePolicy::MAX >= Settings::TEXT_SIZE_LARGE) ? "Small\nNormal\nLarge" : "Small\nNormal";
  lv_roller_set_options(roller, options, LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);
  // Clamp the stored size to this board's maximum so a value carried in from a
  // larger board lands on a valid roller row instead of running off the end.
  uint8_t textSize = TextSizePolicy::clamp(Settings::load<Settings::TEXT_SIZE>());
  lv_roller_set_selected(roller, textSize, LV_ANIM_OFF);

  // Explain the missing option on the boards that drop Large, so the shorter
  // list does not look like a bug.
  if (TextSizePolicy::MAX < Settings::TEXT_SIZE_LARGE) {
    lv_obj_t *note = lv_label_create(cont);
    lv_obj_set_width(note, LV_PCT(90));
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(note, "Large needs a bigger screen");
  }

  lv_obj_t *restart = lv_button_create(cont);
  lv_obj_t *restartLabel = lv_label_create(restart);
  lv_label_set_text(restartLabel, "Restart");
  lv_obj_add_event_cb(
      restart,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
        Settings::save<Settings::TEXT_SIZE>(lv_roller_get_selected(roller));
#if FURBLE_HAS_M5PM1
        Platform::getInstance().watchdogEnable(false);
#endif
        Platform::getInstance().restart();
      },
      LV_EVENT_CLICKED, roller);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::setBatteryStyle(uint8_t style) {
  if (style == Settings::BATT_STYLE_PERCENT) {
    lv_obj_add_flag(m_Status.batteryIcon, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(m_Status.batteryIcon, LV_OBJ_FLAG_HIDDEN);
  }

  if (style == Settings::BATT_STYLE_ICON) {
    lv_obj_add_flag(m_Status.batteryLabel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(m_Status.batteryLabel, LV_OBJ_FLAG_HIDDEN);
  }
}

void UI::setShowTitle(bool show) {
#if defined(FURBLE_RIG)
  (void)show;
  lv_obj_clear_flag(m_Status.title, LV_OBJ_FLAG_HIDDEN);
#else
  if (show) {
    lv_obj_clear_flag(m_Status.title, LV_OBJ_FLAG_HIDDEN);
  } else {
    // the sticks have little header width, the icons take the space instead
    lv_obj_add_flag(m_Status.title, LV_OBJ_FLAG_HIDDEN);
  }
#endif
}

void UI::batteryUpdate(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("battery_timer");
  auto *status = static_cast<status_t *>(lv_timer_get_user_data(timer));
  auto &platform = Platform::getInstance();

  const auto &caps = platform.getBatteryCaps();

  // sampleBattery() smooths level/voltage/current with an EWMA internally and
  // honours the battery caps, so the mean values are pulled straight from it.
  const auto sample = platform.sampleBattery();
  status->battery = sample.battery;
  status->meanLevel = sample.meanLevel;
  status->meanVoltage = sample.meanVoltage;
  status->meanCurrent = sample.meanCurrent;
  status->displayLevel = sample.displayLevel;
  status->sampleCount++;

  if (caps.level) {
    // feed the smoothed level, the raw reading jitters across the threshold
    Feedback::getInstance().updateBattery(status->displayLevel,
                                          caps.charging && status->battery.charging);
  }

  // The five battery rows only exist on the Battery page. Writing them while
  // another page is visible invalidates hidden widgets and redraws nothing the
  // user can see. The page-entry handler calls lv_timer_ready() so entering the
  // page still shows a fresh sample immediately.
  const bool batteryPage =
      (m_MainMenu.main != nullptr)
      && (lv_menu_get_cur_main_page(m_MainMenu.main) == m_Menu.at(m_BatteryStr).page);
  if (batteryPage) {
    if (status->batteryLevel != nullptr) {
      lv_label_set_text_fmt(status->batteryLevel, "Level: %u%%", status->displayLevel);
#if defined(FURBLE_SIM)
      m_BatteryLabelWrites++;
#endif
    }

    if (status->batteryVoltage != nullptr) {
      uint32_t mv = lroundf(status->meanVoltage);
      lv_label_set_text_fmt(status->batteryVoltage, "Volts: %lu.%03lu",
                            static_cast<unsigned long>(mv / 1000),
                            static_cast<unsigned long>(mv % 1000));
#if defined(FURBLE_SIM)
      m_BatteryLabelWrites++;
#endif
    }

    if (status->batteryCurrent != nullptr) {
      lv_label_set_text_fmt(status->batteryCurrent, "Current: %ld mA",
                            static_cast<long>(status->battery.current));
#if defined(FURBLE_SIM)
      m_BatteryLabelWrites++;
#endif
    }

    if (status->batteryCharging != nullptr) {
      lv_label_set_text(status->batteryCharging,
                        status->battery.charging ? "Charging: yes" : "Charging: no");
#if defined(FURBLE_SIM)
      m_BatteryLabelWrites++;
#endif
    }

    if (status->batteryRuntime != nullptr) {
      if (status->battery.charging) {
        lv_label_set_text(status->batteryRuntime, "Runtime: charging");
      } else if (status->meanCurrent < -1.0f) {
        // remaining capacity in mAh divided by the average discharge current
        float remaining = platform.getBatteryCapacity() * (status->meanLevel / 100.0f);
        uint32_t minutes = (remaining / -status->meanCurrent) * 60.0f;
        lv_label_set_text_fmt(status->batteryRuntime, "Runtime: ~%luh%02lum (est)",
                              static_cast<unsigned long>(minutes / 60),
                              static_cast<unsigned long>(minutes % 60));
      } else {
        lv_label_set_text(status->batteryRuntime, "Runtime: unknown");
      }
#if defined(FURBLE_SIM)
      m_BatteryLabelWrites++;
#endif
    }
  }

#if FURBLE_BATTERY_DEBUG == 1
  ESP_LOGI("battery", "uptime=%lu level=%u voltage=%u current=%ld mean=%.1f charging=%u fail=%lu",
           platform.tick() / 1000, status->battery.level, status->battery.voltage,
           status->battery.current, status->meanCurrent, status->battery.charging,
           platform.getBatteryFailCount());
#endif
}

void UI::addBatteryMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_BatteryStr, &icon_battery_android_frame_full, true, parent);
  auto &platform = Platform::getInstance();
  const auto &caps = platform.getBatteryCaps();

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_width(cont, LV_PCT(100));
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  auto addRow = [cont]() {
    lv_obj_t *label = lv_label_create(cont);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(label, LV_PCT(100));

    return label;
  };

  // only add the rows this board can actually measure
  if (caps.level) {
    m_Status.batteryLevel = addRow();
  }

  if (caps.voltage) {
    m_Status.batteryVoltage = addRow();
  }

  if (caps.current) {
    m_Status.batteryCurrent = addRow();
  }

  if (caps.charging) {
    m_Status.batteryCharging = addRow();
  }

  if (caps.current && (platform.getBatteryCapacity() > 0)) {
    m_Status.batteryRuntime = addRow();
  }

  // fill the page with the current values
  lv_timer_ready(m_BatteryTimer);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addPowerMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_PowerStr, &icon_power_settings_new, true, parent);

  // Battery Saver is the one-switch low-power profile. It overrides a bundle of
  // power settings when on and leaves the stored individual settings untouched,
  // so turning it off restores the user's own choices. Opt-in, default off.
  addSettingItem(menu.page, NULL, Settings::BATTERY_SAVER);

  // Static, non-focusable hint under the switch, matching the one-button hint
  // precedent. It is never added to an input group so it takes no encoder focus.
  lv_obj_t *batterySaverHint = lv_label_create(menu.page);
  lv_obj_set_width(batterySaverHint, LV_PCT(100));
  lv_label_set_long_mode(batterySaverHint, LV_LABEL_LONG_WRAP);
  lv_label_set_text(batterySaverHint,
                    "Battery Saver: one switch for connection saver, 60s screen off, reconnect "
                    "backoff, balanced scan, and light sleep while connected on StickS3. Applies "
                    "after a reboot and keeps your own settings.");

  // Only the StickS3 has a Bluetooth controller configured for modem sleep, so
  // the switch does nothing on the other boards. Leave it out there.
  bool sleepConn = Board::profile().modemSleep;
  if (sleepConn) {
    addSettingItem(menu.page, NULL, Settings::SLEEP_CONN);
  }

  // canPowerOff gates the automatic policies, never the manual Off. The Core
  // row reports a coarse level and no charging state, so the Auto off and Low
  // battery rollers have nothing to act on there while its power-off path
  // stays. See include/FurbleBoard.h.
  const bool policies = Board::profile().canPowerOff;

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_width(cont, LV_PCT(100));
  // The Battery Saver switch and hint are always present above this container,
  // so the rollers always share the page rather than centring on their own.
  lv_obj_set_height(cont, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  auto addPowerRoller = [cont](const char *text, const char *options) {
    lv_obj_t *label = lv_label_create(cont);
    lv_label_set_text(label, text);
    setStaticLabelMode(label);
    lv_obj_set_width(label, LV_PCT(100));

    lv_obj_t *roller = lv_roller_create(cont);
    lv_obj_set_width(roller, LV_PCT(90));
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(roller, 2);
    lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    return roller;
  };

  // Add CPU maximum frequency control
  lv_obj_t *label = lv_label_create(cont);
  lv_label_set_text(label, "CPU speed");
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  const auto &frequencies = Platform::CPU_MAX_FREQ_MHZ;
  std::string options;
  for (const auto mhz : frequencies) {
    if (!options.empty()) {
      options += '\n';
    }
    options += std::to_string(mhz) + " MHz";
  }

  lv_obj_t *roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, roller);
  lv_roller_set_options(roller, options.c_str(), LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);

  // The roller index is not the frequency, map it explicitly
  // getCPUMaxFreq() only ever returns a listed frequency, so the find succeeds
  auto &platform = Platform::getInstance();
  uint32_t index =
      std::distance(frequencies.begin(),
                    std::find(frequencies.begin(), frequencies.end(), platform.getCPUMaxFreq()));
  lv_roller_set_selected(roller, index, LV_ANIM_OFF);

  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        auto index = lv_roller_get_selected(roller);
        if (index >= Platform::CPU_MAX_FREQ_MHZ.size()) {
          return;
        }

        // Takes effect immediately, save what was actually applied
        auto &platform = Platform::getInstance();
        platform.setCPUMaxFreq(Platform::CPU_MAX_FREQ_MHZ[index]);
        Settings::save<Settings::CPU_FREQ>(platform.getCPUMaxFreq());
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  // Add battery style control
  label = lv_label_create(cont);
  lv_label_set_text(label, Settings::get(Settings::BATT_STYLE).name);
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, roller);
  lv_roller_set_options(roller, "Icon\nPercent\nBoth", LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_roller_set_selected(roller, Settings::load<Settings::BATT_STYLE>(), LV_ANIM_OFF);

  lv_obj_add_event_cb(
      roller,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        uint8_t style = lv_roller_get_selected(roller);

        Settings::save<Settings::BATT_STYLE>(style);
        ui->setBatteryStyle(style);
      },
      LV_EVENT_VALUE_CHANGED, this);

  if (policies) {
    addSettingItem(menu.page, NULL, Settings::AUTO_OFF_CHARGING);

    lv_obj_t *autoOff = addPowerRoller("Auto off", "Never\n5 mins\n10 mins\n30 mins\n60 mins");
    uint8_t minutes = Settings::load<Settings::AUTO_OFF>();
    auto autoOffIt = std::find(m_AutoOffMinutes.begin(), m_AutoOffMinutes.end(), minutes);
    uint32_t autoOffIndex =
        (autoOffIt == m_AutoOffMinutes.end())
            ? 0
            : static_cast<uint32_t>(std::distance(m_AutoOffMinutes.begin(), autoOffIt));
    lv_roller_set_selected(autoOff, autoOffIndex, LV_ANIM_OFF);

    lv_obj_add_event_cb(
        autoOff,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
          uint32_t index = lv_roller_get_selected(roller);
          if (index < UI::m_AutoOffMinutes.size()) {
            Settings::save<Settings::AUTO_OFF>(UI::m_AutoOffMinutes[index]);
            ui->reloadPowerPolicies();
          }
        },
        LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t *lowBattery = addPowerRoller("Low battery", "None\nWarn\nWarn then off");
    uint8_t policy = Settings::load<Settings::LOW_BATT>();
    lv_roller_set_selected(lowBattery, (policy <= 2) ? policy : 0, LV_ANIM_OFF);

    lv_obj_add_event_cb(
        lowBattery,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
          uint32_t index = lv_roller_get_selected(roller);
          if (index <= 2) {
            Settings::save<Settings::LOW_BATT>(static_cast<uint8_t>(index));
            ui->reloadPowerPolicies();
          }
        },
        LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t *help = lv_label_create(cont);
    lv_label_set_text(
        help,
        "Auto off needs no camera connection. Infinite Re-Connect keeps reconnecting.\n"
        "Power off is final. Press the power button to wake.");
    lv_label_set_long_mode(help, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(help, LV_PCT(100));
  }

  // Add the battery page entry below the controls
  addBatteryMenu(menu);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::updateFeedbackVolumeVisibility(Feedback::output_t output) {
  auto &feedback = Feedback::getInstance();
  auto &volume = m_Menu.at(m_FeedbackVolumeStr);
  bool show = feedback.supports(output) && Feedback::outputIncludesSound(output);

  if (show) {
    lv_obj_clear_flag(volume.button, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(volume.button, LV_OBJ_FLAG_HIDDEN);
  }
}

void UI::addFeedbackMenu(const menu_t &parent) {
  auto &feedback = Feedback::getInstance();

  std::array<Feedback::output_t, Feedback::OUTPUT_OPTION_COUNT> outputOptions = {};
  size_t outputCount = feedback.getOutputOptions(outputOptions);
  if (outputCount <= 1) {
    // Only Off is available on this board, a menu with one no-op choice is
    // clutter.
    return;
  }

  menu_t &menu = addMenu(m_FeedbackStr, &icon_notifications_active, true, parent);

  lv_obj_set_flex_flow(menu.page, LV_FLEX_FLOW_COLUMN);

  // Output is filtered from the board capability table. The stored enum is
  // kept intact when it is unavailable, so moving the setting to another
  // supported board restores it.
  lv_obj_t *outputCont = lv_menu_cont_create(menu.page);
  lv_obj_set_flex_flow(outputCont, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_t *outputLabel = lv_label_create(outputCont);
  lv_label_set_text(outputLabel, "Output");
  setStaticLabelMode(outputLabel);
  lv_obj_set_flex_grow(outputLabel, 1);

  static constexpr const char *outputNames[] = {
      "Off", "Sound", "Light", "Vibrate", "Sound and Light",
  };
  std::string outputText;
  uint8_t selectedOutput = 0;
  uint8_t storedOutput = Settings::load<uint8_t>(Settings::FB_OUTPUT);
  for (size_t n = 0; n < outputCount; n++) {
    if (!outputText.empty()) {
      outputText += '\n';
    }
    outputText += outputNames[outputOptions[n]];
    if (outputOptions[n] == static_cast<Feedback::output_t>(storedOutput)) {
      selectedOutput = n;
    }
  }

  lv_obj_t *outputRoller = lv_roller_create(outputCont);
  lv_obj_set_width(outputRoller, LV_PCT(60));
  lv_obj_add_flag(outputRoller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, outputRoller);
  lv_roller_set_options(outputRoller, outputText.c_str(), LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(outputRoller, 2);
  lv_roller_set_selected(outputRoller, selectedOutput, LV_ANIM_OFF);
  lv_obj_add_event_cb(
      outputRoller,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        auto output = Feedback::getInstance().outputForOption(lv_roller_get_selected(roller));
        Settings::save<Settings::FB_OUTPUT>(static_cast<uint8_t>(output));
        ui->updateFeedbackVolumeVisibility(output);
      },
      LV_EVENT_VALUE_CHANGED, this);

  lv_obj_t *restart = lv_button_create(menu.page);
  lv_obj_t *restartLabel = lv_label_create(restart);
  lv_label_set_text(restartLabel, "Restart to apply");
  lv_obj_add_flag(restart, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, restart);
  lv_obj_add_event_cb(
      restart,
      [](lv_event_t *) {
#if FURBLE_HAS_M5PM1
        Platform::getInstance().watchdogEnable(false);
#endif
        Platform::getInstance().restart();
      },
      LV_EVENT_CLICKED, NULL);

  menu_t &events = addMenu(m_FeedbackEventsStr, NULL, true, menu);
  lv_obj_set_flex_flow(events.page, LV_FLEX_FLOW_COLUMN);
  static const uint8_t shutterMask = Feedback::EVENT_SHUTTER_MASK;
  static const uint8_t countdownMask = Feedback::EVENT_COUNTDOWN_MASK;
  static const uint8_t connectionMask = Feedback::EVENT_CONNECTION_MASK;
  static const uint8_t lowBatteryMask = Feedback::EVENT_LOW_BATTERY_MASK;

  auto addEventSwitch = [this, &events](const char *name, const uint8_t *mask) {
    lv_obj_t *row = lv_menu_cont_create(events.page);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, name);
    setStaticLabelMode(label);
    lv_obj_set_flex_grow(label, 1);
    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_add_flag(sw, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    addToInputGroup(m_Group, sw);
    if ((Settings::load<uint8_t>(Settings::FB_EVENTS) & *mask) != 0) {
      lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(
        sw,
        [](lv_event_t *e) {
          auto *mask = static_cast<const uint8_t *>(lv_event_get_user_data(e));
          auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
          uint8_t events = Settings::load<uint8_t>(Settings::FB_EVENTS);
          if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
            events |= *mask;
          } else {
            events &= static_cast<uint8_t>(~*mask);
          }
          Settings::save<Settings::FB_EVENTS>(events);
          Feedback::getInstance().reload();
        },
        LV_EVENT_VALUE_CHANGED, const_cast<uint8_t *>(mask));
  };

  addEventSwitch("Shutter fired", &shutterMask);
  addEventSwitch("Countdown", &countdownMask);
  addEventSwitch("Connect and disconnect", &connectionMask);
  addEventSwitch("Low battery", &lowBatteryMask);
  lv_menu_set_load_page_event(events.main, events.button, events.page);

  menu_t &volume = addMenu(m_FeedbackVolumeStr, NULL, true, menu);
  lv_obj_set_flex_flow(volume.page, LV_FLEX_FLOW_COLUMN);
  lv_obj_t *volumeLabel = lv_label_create(volume.page);
  lv_label_set_text(volumeLabel, "Volume");
  lv_obj_set_width(volumeLabel, LV_PCT(100));
  lv_obj_t *volumeSlider = lv_slider_create(volume.page);
  lv_obj_set_width(volumeSlider, LV_PCT(90));
  lv_obj_add_flag(volumeSlider, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, volumeSlider);
  lv_slider_set_range(volumeSlider, 0, UINT8_MAX);
  lv_slider_set_value(volumeSlider, Settings::load<uint8_t>(Settings::FB_VOLUME), LV_ANIM_OFF);
  lv_obj_add_event_cb(
      volumeSlider,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        switch (lv_event_get_code(e)) {
          case LV_EVENT_VALUE_CHANGED:
            // Live preview only, the brightness slider precedent: persist on
            // release, not on every step, to spare NVS.
            Feedback::getInstance().setVolume(static_cast<uint8_t>(lv_slider_get_value(slider)));
            break;
          case LV_EVENT_FOCUSED:
            ui->configureControl(lv_obj_has_state(slider, LV_STATE_EDITED) ? ControlMode::SLIDER
                                                                           : ControlMode::MENU);
            break;
          default:
            break;
        }
      },
      LV_EVENT_ALL, this);

  lv_obj_add_event_cb(
      volumeSlider,
      [](lv_event_t *e) {
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<Settings::FB_VOLUME>(static_cast<uint8_t>(lv_slider_get_value(slider)));
      },
      LV_EVENT_RELEASED, NULL);
  lv_menu_set_load_page_event(volume.main, volume.button, volume.page);
  updateFeedbackVolumeVisibility(static_cast<Feedback::output_t>(storedOutput));

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addThemeMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_ThemeStr, &icon_palette, true, parent);

  static std::array<std::string, 3> themes = {"Dark", "Default", "Mono Furble"};

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
  lv_obj_set_layout(cont, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_t *roller = lv_roller_create(cont);
#if !FURBLE_PANEL_320X240
  lv_obj_set_width(roller, LV_PCT(90));
#endif

  std::string options =
      std::accumulate(std::next(themes.begin()), themes.end(), themes[0],
                      [](const std::string &a, const std::string &b) { return a + "\n" + b; });

  lv_roller_set_options(roller, options.c_str(), LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);

  std::string current = Settings::load<Settings::THEME>();
  uint32_t index =
      std::distance(themes.data(), std::find(std::begin(themes), std::end(themes), current));
  lv_roller_set_selected(roller, index, LV_ANIM_OFF);

  lv_obj_t *restart = lv_button_create(cont);
  lv_obj_t *label = lv_label_create(restart);
  lv_label_set_text(label, "Restart");
  lv_obj_add_flag(restart, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, restart);

  lv_obj_add_event_cb(
      restart,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
        auto index = lv_roller_get_selected(roller);
        Settings::save<Settings::THEME>(themes[index]);
        Platform::getInstance().restart();
      },
      LV_EVENT_CLICKED, roller);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addTransmitPowerMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_TransmitPowerStr, &icon_cell_tower, true, parent);
  addSettingItem(menu.page, NULL, Settings::TX_ADAPTIVE);

  lv_obj_t *cont = lv_menu_cont_create(menu.page);
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_t *slider = lv_slider_create(cont);
  lv_obj_set_width(slider, LV_PCT(80));
  lv_obj_add_flag(slider, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, slider);
  lv_slider_set_range(slider, 0, 2);

  uint8_t power = Settings::load<Settings::TX_POWER>();
  lv_slider_set_value(slider, power, LV_ANIM_ON);

  lv_obj_add_event_cb(
      slider,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        lv_event_code_t code = lv_event_get_code(e);

        switch (code) {
          case LV_EVENT_RELEASED:
          {
            auto power = lv_slider_get_value(slider);
            auto &control = Control::getInstance();
            Settings::save<Settings::TX_POWER>(power);
            control.setPower(Settings::load<esp_power_level_t>(Settings::TX_POWER));
            break;
          }
          case LV_EVENT_FOCUSED:
            if (lv_obj_has_state(slider, LV_STATE_EDITED)) {
              ui->configureControl(ControlMode::SLIDER);
            } else {
              ui->configureControl(ControlMode::MENU);
            }
            break;
          default:
            break;
        }
      },
      LV_EVENT_ALL, this);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

lv_obj_t *UI::addInfoPage(lv_obj_t *page) {
  lv_obj_t *cont = lv_menu_cont_create(page);
  lv_obj_set_width(cont, LV_PCT(100));
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  // applyLegendBandWidths() drops this container's right padding while the
  // legend reservation narrows it.
  lv_obj_add_flag(cont, LV_OBJ_FLAG_USER_1);
  return cont;
}

lv_obj_t *UI::addInfoRow(lv_obj_t *cont) {
  lv_obj_t *label = lv_label_create(cont);
  lv_obj_set_width(label, LV_PCT(100));
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  lv_label_set_text(label, "");

  // rows are read only, but must be focusable so the button boards can scroll
  lv_obj_add_flag(label, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(label, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(lv_group_get_default(), label);

  return label;
}

const char *UI::getResetReason(void) {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
      return "Power on";
    case ESP_RST_EXT:
      return "External";
    case ESP_RST_SW:
      return "Software";
    case ESP_RST_PANIC:
      return "Panic";
    case ESP_RST_INT_WDT:
      return "Interrupt watchdog";
    case ESP_RST_TASK_WDT:
      return "Task watchdog";
    case ESP_RST_WDT:
      return "Watchdog";
    case ESP_RST_DEEPSLEEP:
      return "Deep sleep";
    case ESP_RST_BROWNOUT:
      return "Brownout";
    default:
      return "Unknown";
  }
}

void UI::diagnosticsUpdate(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("diagnostics_timer");
  auto *diagnostics = static_cast<diagnostics_t *>(lv_timer_get_user_data(timer));
  auto &platform = Platform::getInstance();
  auto &motion = IMU::MotionSource::getInstance();

  SpinValue::hms_t hms = SpinValue::toHMS(platform.tick());
  uint32_t heap = esp_get_free_heap_size();
  uint32_t minimum = esp_get_minimum_free_heap_size();

  setLabelIfChangedFmt(diagnostics->aboutUptime, "Uptime:\n%02lu:%02lu:%02lu", hms.hours,
                       hms.minutes, hms.seconds);
  setLabelIfChangedFmt(diagnostics->aboutHeap, "Heap:\n%lu B, min %lu B", heap, minimum);
  setLabelIfChangedFmt(diagnostics->deviceUptime, "Uptime:\n%02lu:%02lu:%02lu", hms.hours,
                       hms.minutes, hms.seconds);
  setLabelIfChangedFmt(diagnostics->deviceHeap, "Heap:\n%lu B, min %lu B", heap, minimum);

  if ((diagnostics->localTime != nullptr) || (diagnostics->utcTime != nullptr)) {
    const auto status = TimeKeeper::getInstance().status();
    const Timezone::Id zone = Timezone::current();
    setLabelIfChangedFmt(diagnostics->timeZone, "Time zone: %s (%s)", Timezone::name(zone),
                         timezoneSourceName(Timezone::source()));
    if (status.valid) {
      const time_t seconds = static_cast<time_t>(status.epoch_us / 1000000ULL);
      struct tm utc = {};
      if (gmtime_r(&seconds, &utc) != nullptr) {
        setLabelIfChangedFmt(diagnostics->utcTime, "UTC: %04u-%02u-%02u %02u:%02u:%02u",
                             static_cast<unsigned>(utc.tm_year + 1900),
                             static_cast<unsigned>(utc.tm_mon + 1),
                             static_cast<unsigned>(utc.tm_mday), static_cast<unsigned>(utc.tm_hour),
                             static_cast<unsigned>(utc.tm_min), static_cast<unsigned>(utc.tm_sec));
      }
      Timezone::local_t local = {};
      if (Timezone::toLocal(status.epoch_us, local)) {
        const int offset = local.offset_minutes;
        const char sign = offset < 0 ? '-' : '+';
        const int magnitude = offset < 0 ? -offset : offset;
        setLabelIfChangedFmt(
            diagnostics->localTime, "Local: %04u-%02u-%02u %02u:%02u:%02u %c%02d:%02d",
            static_cast<unsigned>(local.year), static_cast<unsigned>(local.month),
            static_cast<unsigned>(local.day), static_cast<unsigned>(local.hour),
            static_cast<unsigned>(local.minute), static_cast<unsigned>(local.second), sign,
            magnitude / 60, magnitude % 60);
      } else {
        setLabelIfChanged(diagnostics->localTime, "Local: --");
      }
    } else {
      setLabelIfChanged(diagnostics->utcTime, "UTC: --");
      setLabelIfChanged(diagnostics->localTime, "Local: --");
    }
  }

  if ((diagnostics->powerFrequency != nullptr) || (diagnostics->powerSleep != nullptr)) {
    auto pm = platform.getPMConfig();

    setLabelIfChangedFmt(diagnostics->powerFrequency, "CPU:\n%u to %u MHz", pm.min_freq_mhz,
                         pm.max_freq_mhz);
    setLabelIfChangedFmt(diagnostics->powerSleep, "Light sleep:\n%s",
                         pm.light_sleep_enable ? "on" : "off");
  }

  auto &power = Power::getInstance();
  for (size_t n = 0; n < Power::LOCK_COUNT; n++) {
    if (diagnostics->powerLocks[n] == nullptr) {
      continue;
    }

    const auto type = static_cast<Power::LockType>(n);
    const auto stats = power.getStats(type);
    setLabelIfChangedFmt(diagnostics->powerLocks[n], "%s:\ncount %lu, acquires %lu\nheld %llu ms",
                         power.getName(type), static_cast<unsigned long>(stats.count),
                         static_cast<unsigned long>(stats.totalAcquires),
                         static_cast<unsigned long long>(stats.totalHeldUs / 1000));
  }

  if (diagnostics->ble != nullptr) {
    std::string text;
    for (const auto &camera : Control::getInstance().getTargetCameras()) {
      if (!camera->isConnected()) {
        continue;
      }

      uint16_t interval;
      uint16_t latency;
      uint16_t timeout;
      int rssi;
      if (!camera->getConnParams(interval, latency, timeout, rssi)) {
        continue;
      }

      if (!text.empty()) {
        text += "\n\n";
      }
      text += camera->getName();
      text += "\nProfile: ";
      text += Camera::connProfileName(camera->getConnProfile());
      text += "\nInterval: ";
      text += std::to_string(interval);
      text += " x 1.25 ms\nLatency: ";
      text += std::to_string(latency);
      text += " events\nSupervision: ";
      text += std::to_string(timeout);
      text += " x 10 ms\nRSSI: ";
      text += std::to_string(rssi);
      text += " dBm";
    }

    if (text.empty()) {
      text = "No connected cameras";
    }
    if (diagnostics->bleText != text) {
      lv_label_set_text(diagnostics->ble, text.c_str());
      diagnostics->bleText = text;
    }
  }

  // only poll the IMU over I2C while its live page is open
  if (diagnostics->imuPageActive) {
    std::lock_guard<imu_mutex_t> imuLock(g_IMUMutex);
#if defined(FURBLE_SIM)
    // Read the injected IMU state through the same surface as the firmware, so a
    // scenario can drive the live diagnostics readout too.
    if (Furble::Sim::imuEnabled()) {
      Furble::Sim::imuUpdate();
      float accel[3];
      float gyro[3];
      bool accelRead = Furble::Sim::imuGetAccel(&accel[0], &accel[1], &accel[2]);
      bool gyroRead = Furble::Sim::imuGetGyro(&gyro[0], &gyro[1], &gyro[2]);
#else
    if (M5.Imu.isEnabled()) {
      M5.Imu.update();
      float accel[3];
      float gyro[3];
      bool accelRead = M5.Imu.getAccel(&accel[0], &accel[1], &accel[2]);
      bool gyroRead = M5.Imu.getGyro(&gyro[0], &gyro[1], &gyro[2]);
#endif

      if (accelRead && diagnostics->imuAccel != nullptr) {
        bool changed = !diagnostics->imuAccelValid;
        for (size_t index = 0; index < 3; index++) {
          changed =
              changed || (std::fabs(diagnostics->imuAccelValues[index] - accel[index]) >= 0.001f);
          diagnostics->imuAccelValues[index] = accel[index];
        }
        if (changed) {
          lv_label_set_text_fmt(diagnostics->imuAccel, "Accel (G):\nX %.3f  Y %.3f  Z %.3f",
                                accel[0], accel[1], accel[2]);
          diagnostics->imuAccelUpdates++;
        }
        diagnostics->imuAccelValid = true;
      }

      if (gyroRead && diagnostics->imuGyro != nullptr) {
        bool changed = !diagnostics->imuGyroValid;
        for (size_t index = 0; index < 3; index++) {
          changed =
              changed || (std::fabs(diagnostics->imuGyroValues[index] - gyro[index]) >= 0.001f);
          diagnostics->imuGyroValues[index] = gyro[index];
        }
        if (changed) {
          lv_label_set_text_fmt(diagnostics->imuGyro, "Gyro (deg/s):\nX %.2f  Y %.2f  Z %.2f",
                                gyro[0], gyro[1], gyro[2]);
          diagnostics->imuGyroUpdates++;
        }
        diagnostics->imuGyroValid = true;
      }
      if (!accelRead) {
        diagnostics->imuAccelValid = false;
      }
      if (!gyroRead) {
        diagnostics->imuGyroValid = false;
      }
    }
  }

  if ((diagnostics->imuBackend != nullptr) || (diagnostics->imuMotion != nullptr)
      || (diagnostics->imuInterrupts != nullptr)) {
    const auto backend = motion.backend();
    const auto state = motion.state();
    const uint32_t interrupts = motion.interruptCount();

    if (!diagnostics->imuMotionValuesValid || (diagnostics->imuBackendValue != backend)) {
      if (diagnostics->imuBackend != nullptr) {
        lv_label_set_text_fmt(diagnostics->imuBackend, "Backend:\n%s%s", motion.backendName(),
                              motion.usesInterrupt() ? " (interrupt)" : " (polling)");
      }
      diagnostics->imuBackendValue = backend;
    }

    if (!diagnostics->imuMotionValuesValid || (diagnostics->imuMotionValue != state)) {
      if (diagnostics->imuMotion != nullptr) {
        const char *stateName =
            !motion.isArmed() ? "inactive"
                              : (state == IMU::MotionState::STATIONARY ? "stationary" : "moving");
        lv_label_set_text_fmt(diagnostics->imuMotion, "Motion:\n%s", stateName);
      }
      diagnostics->imuMotionValue = state;
    }

    if (!diagnostics->imuMotionValuesValid || (diagnostics->imuInterruptCount != interrupts)) {
      if (diagnostics->imuInterrupts != nullptr) {
        lv_label_set_text_fmt(diagnostics->imuInterrupts, "Interrupts:\n%lu",
                              static_cast<unsigned long>(interrupts));
      }
      diagnostics->imuInterruptCount = interrupts;
    }

    diagnostics->imuMotionValuesValid = true;
  }
}

/**
 * Add a labelled roller row to a menu page.
 *
 * The row is sized to its content so the page keeps flowing, a full height row
 * pushes later rows off screen and stops the page scrolling. The roller is
 * flagged to scroll itself into view, which is the only way the page scrolls
 * under encoder navigation.
 */
static lv_obj_t *addRollerItem(lv_obj_t *page, const char *text, const char *options) {
  lv_obj_t *cont = lv_menu_cont_create(page);
  lv_obj_set_size(cont, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);

  lv_obj_t *label = lv_label_create(cont);
  lv_label_set_text(label, text);
  setStaticLabelMode(label);
  lv_obj_set_width(label, LV_PCT(100));

  lv_obj_t *roller = lv_roller_create(cont);
  lv_obj_set_width(roller, LV_PCT(90));
  lv_roller_set_options(roller, options, LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(roller, 2);
  lv_obj_add_flag(roller, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(lv_group_get_default(), roller);

  return roller;
}

void UI::addIRSettingsMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_IRSettingsStr, &icon_settings_remote, true, parent);

  addSettingItem(menu.page, NULL, Settings::IR);

  lv_obj_t *protocol = addRollerItem(menu.page, m_IRProtoStr, m_IRProtoOptions);
  const uint8_t selected =
      static_cast<uint8_t>(IR::clampProtocol(Settings::load<Settings::IR_PROTO>()));
  lv_roller_set_selected(protocol, selected, LV_ANIM_OFF);

  lv_obj_add_event_cb(
      protocol,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<Settings::IR_PROTO>(lv_roller_get_selected(roller));
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
  updateIRMenuVisibility();
}

void UI::updateIRMenuVisibility(void) {
  const bool supported = IR::getInstance().isSupported();
  const bool enabled = supported && Settings::load<Settings::IR>();

  auto &ir = m_Menu.at(m_IRStr);
  if (ir.button != nullptr) {
    if (enabled) {
      lv_obj_clear_flag(ir.button, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(ir.button, LV_OBJ_FLAG_HIDDEN);
    }
  }

  if (m_IRConnectedButton != nullptr) {
    if (enabled) {
      lv_obj_clear_flag(m_IRConnectedButton, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(m_IRConnectedButton, LV_OBJ_FLAG_HIDDEN);
    }
  }

  auto &settings = m_Menu.at(m_IRSettingsStr);
  if (settings.button != nullptr) {
    if (supported) {
      lv_obj_clear_flag(settings.button, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(settings.button, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void UI::addBluetoothMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_BluetoothStr, &icon_bluetooth, true, parent);

  lv_obj_set_flex_flow(menu.page, LV_FLEX_FLOW_COLUMN);

  addTransmitPowerMenu(menu);
  addSettingItem(menu.page, NULL, Settings::CONN_SAVER);

  // scan duty cycle preset
  lv_obj_t *modeRoller = addRollerItem(menu.page, "Scan mode", "Full\nBalanced\nLow");
  lv_roller_set_selected(modeRoller, Settings::load<Settings::SCAN_MODE>(), LV_ANIM_OFF);

  lv_obj_add_event_cb(
      modeRoller,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        uint8_t mode = lv_roller_get_selected(roller);
        Settings::save<Settings::SCAN_MODE>(mode);
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  // scan timeout
  lv_obj_t *timeoutRoller =
      addRollerItem(menu.page, "Scan timeout", "Never\n30 secs\n60 secs\n120 secs");

  uint32_t timeout = Settings::load<Settings::SCAN_TIMEOUT>();
  auto it = std::find(m_ScanTimeout.begin(), m_ScanTimeout.end(), timeout);
  if (it != m_ScanTimeout.end()) {
    lv_roller_set_selected(timeoutRoller, std::distance(m_ScanTimeout.begin(), it), LV_ANIM_OFF);
  }

  lv_obj_add_event_cb(
      timeoutRoller,
      [](lv_event_t *e) {
        auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        Settings::save<Settings::SCAN_TIMEOUT>(m_ScanTimeout[lv_roller_get_selected(roller)]);
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addAboutMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_AboutStr, &icon_info, true, parent);
  lv_obj_t *cont = addInfoPage(menu.page);

  lv_obj_t *version = addInfoRow(cont);
  lv_label_set_text_fmt(version, "Version:\n%s", FURBLE_VERSION);

  lv_obj_t *id = addInfoRow(cont);
  lv_label_set_text_fmt(id, "ID:\n%s", Device::getStringID().c_str());

  lv_obj_t *build = addInfoRow(cont);
  lv_label_set_text_fmt(build, "Build:\n%s %s", FURBLE_BUILD_DATE, FURBLE_BUILD_TIME);

  lv_obj_t *idf = addInfoRow(cont);
  lv_label_set_text_fmt(idf, "IDF:\n%s", IDF_VER);

  // filled in by the diagnostics timer whenever the page is open
  m_Diagnostics.aboutUptime = addInfoRow(cont);
  m_Diagnostics.aboutHeap = addInfoRow(cont);

  lv_obj_t *reset = addInfoRow(cont);
  lv_label_set_text_fmt(reset, "Reset:\n%s", getResetReason());

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addDeviceInfoMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_DeviceInfoStr, NULL, true, parent);
  lv_obj_t *cont = addInfoPage(menu.page);

  esp_chip_info_t info;
  esp_chip_info(&info);

  uint32_t flash = 0;
  esp_err_t err = esp_flash_get_size(NULL, &flash);
  if (err != ESP_OK) {
    ESP_LOGW("ui", "Unable to read flash size (%s, 0x%x).", esp_err_to_name(err),
             static_cast<unsigned>(err));
    flash = 0;
  }

  lv_obj_t *chip = addInfoRow(cont);
  lv_label_set_text_fmt(chip, "Chip:\n%s rev %u.%u", CONFIG_IDF_TARGET, info.revision / 100,
                        info.revision % 100);

  lv_obj_t *cores = addInfoRow(cont);
  lv_label_set_text_fmt(cores, "Cores: %u", info.cores);

  lv_obj_t *size = addInfoRow(cont);
  lv_label_set_text_fmt(size, "Flash: %lu MB", static_cast<unsigned long>(flash / (1024 * 1024)));

  // filled in by the diagnostics timer whenever the page is open
  m_Diagnostics.deviceHeap = addInfoRow(cont);
  m_Diagnostics.deviceUptime = addInfoRow(cont);

  lv_obj_t *reset = addInfoRow(cont);
  lv_label_set_text_fmt(reset, "Reset:\n%s", getResetReason());

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addPowerStateMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_PowerStateStr, NULL, true, parent);
  lv_obj_t *cont = addInfoPage(menu.page);

  // filled in by the diagnostics timer whenever the page is open
  m_Diagnostics.powerFrequency = addInfoRow(cont);
  m_Diagnostics.powerSleep = addInfoRow(cont);
  for (size_t n = 0; n < Power::LOCK_COUNT; n++) {
    m_Diagnostics.powerLocks[n] = addInfoRow(cont);
  }

  lv_obj_t *tickless = addInfoRow(cont);
  lv_label_set_text_fmt(tickless, "Tickless idle:\n%s", Platform::hasTicklessIdle() ? "yes" : "no");

  lv_obj_t *configured = addInfoRow(cont);
  lv_label_set_text(configured, "Frequencies are configured, not measured.");

  lv_obj_t *dump = lv_button_create(cont);
  lv_obj_t *label = lv_label_create(dump);
  lv_label_set_text(label, "Dump locks");
  lv_obj_add_flag(dump, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  addToInputGroup(m_Group, dump);
  lv_obj_add_event_cb(
      dump, [](lv_event_t *e) { Platform::getInstance().dumpPMLocks(); }, LV_EVENT_CLICKED, NULL);

  lv_obj_t *console = addInfoRow(cont);
  lv_label_set_text(console, "Detailed lock stats go to the serial console.");

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addBLEMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_BLEStr, NULL, true, parent);
  lv_obj_t *cont = addInfoPage(menu.page);

  // Filled in by the diagnostics timer whenever the page is open.
  m_Diagnostics.ble = addInfoRow(cont);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addIMUDataMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_IMUDataStr, NULL, true, parent);
  lv_obj_t *cont = addInfoPage(menu.page);

  m_Diagnostics.imuAccel = addInfoRow(cont);
  lv_label_set_text(m_Diagnostics.imuAccel, "Accel (G):\n--");
  m_Diagnostics.imuGyro = addInfoRow(cont);
  lv_label_set_text(m_Diagnostics.imuGyro, "Gyro (deg/s):\n--");
  m_Diagnostics.imuBackend = addInfoRow(cont);
  lv_label_set_text(m_Diagnostics.imuBackend, "Backend:\nnone");
  m_Diagnostics.imuMotion = addInfoRow(cont);
  lv_label_set_text(m_Diagnostics.imuMotion, "Motion:\ninactive");
  m_Diagnostics.imuInterrupts = addInfoRow(cont);
  lv_label_set_text(m_Diagnostics.imuInterrupts, "Interrupts:\n0");

  if (!imuEnabledForUI()) {
    lv_obj_add_flag(menu.button, LV_OBJ_FLAG_HIDDEN);
  }

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::addDiagnosticsMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_DiagnosticsStr, &icon_troubleshoot, true, parent);

  addDeviceInfoMenu(menu);

  // link the battery page rather than building a second one
  auto &battery = m_Menu.at(m_BatteryStr);
  lv_obj_t *button = addMenuItem(menu, &icon_battery_android_frame_full, m_BatteryStr);
  lv_menu_set_load_page_event(menu.main, button, battery.page);

  addPowerStateMenu(menu);
  addBLEMenu(menu);
  addIMUDataMenu(menu);

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::updateStorageInfo(lv_obj_t *label) {
  auto &sd = SD::getInstance();

  switch (sd.cardState()) {
    case SD::card_state_t::MOUNTED:
      lv_label_set_text_fmt(label, "%s\nMounted\nCapacity: %lu MB\nFree: %lu MB", m_CardInfoStr,
                            static_cast<unsigned long>(sd.capacityMB()),
                            static_cast<unsigned long>(sd.freeMB()));
      break;
    case SD::card_state_t::FAILED:
      lv_label_set_text_fmt(label, "%s\nMount failed", m_CardInfoStr);
      break;
    case SD::card_state_t::UNMOUNTED:
      lv_label_set_text_fmt(label, "%s\nNot mounted", m_CardInfoStr);
      break;
  }
}

void UI::serviceStorage(void) {
  auto &sd = SD::getInstance();
  if (!sd.isSupported() || (m_StoragePage == nullptr)) {
    return;
  }

  // request a mount on page entry, release the mount hold on page leave
  const bool visible = lv_menu_get_cur_main_page(m_StorageMenuMain) == m_StoragePage;
  if (visible != m_StorageVisible) {
    m_StorageVisible = visible;
    if (visible) {
      sd.request(SD::request_t::MOUNT);
      if (sd.cardState() != SD::card_state_t::MOUNTED) {
        lv_label_set_text_fmt(m_StorageInfoLabel, "%s\nMounting...", m_CardInfoStr);
      } else {
        updateStorageInfo(m_StorageInfoLabel);
      }
    } else {
      sd.request(SD::request_t::PAGE_LEAVE);
    }
  }

  // refresh the storage widgets when the writer task publishes a new state
  const uint32_t generation = sd.generation();
  if (generation != m_StorageGeneration) {
    m_StorageGeneration = generation;
    GPS::getInstance().reloadLogSettings();

    if (m_StorageVisible) {
      updateStorageInfo(m_StorageInfoLabel);
    }

    // reflect an auto-disable after repeated SD failures in the switch
    const bool enabled = Settings::load<Settings::SD_GPX>();
    if ((m_StorageGPXSwitch != nullptr)
        && (lv_obj_has_state(m_StorageGPXSwitch, LV_STATE_CHECKED) != enabled)) {
      if (enabled) {
        lv_obj_add_state(m_StorageGPXSwitch, LV_STATE_CHECKED);
      } else {
        lv_obj_remove_state(m_StorageGPXSwitch, LV_STATE_CHECKED);
      }
    }
  }
}

void UI::addStorageMenu(const menu_t &parent) {
  menu_t &menu = addMenu(m_StorageStr, &icon_save_24, true, parent);
  lv_obj_set_flex_flow(menu.page, LV_FLEX_FLOW_COLUMN);

  addSettingItem(menu.page, NULL, Settings::SD_GPX);

  static constexpr std::array<uint16_t, 6> periods = {1, 2, 5, 10, 30, 60};
  lv_obj_t *periodRoller =
      addRollerItem(menu.page, Settings::get(Settings::GPX_PERIOD).name, "1\n2\n5\n10\n30\n60");
  uint32_t selected = 2;
  const uint16_t period = Settings::load<Settings::GPX_PERIOD>();
  for (size_t i = 0; i < periods.size(); i++) {
    if (period == periods[i]) {
      selected = i;
      break;
    }
  }
  lv_roller_set_selected(periodRoller, selected, LV_ANIM_OFF);
  lv_obj_add_event_cb(
      periodRoller,
      [](lv_event_t *e) {
        const auto *roller = static_cast<lv_obj_t *>(lv_event_get_target(e));
        static constexpr uint16_t values[] = {1, 2, 5, 10, 30, 60};
        const uint32_t selected = lv_roller_get_selected(roller);
        if (selected < (sizeof(values) / sizeof(values[0]))) {
          Settings::save<Settings::GPX_PERIOD>(values[selected]);
          GPS::getInstance().reloadLogSettings();
          SD::getInstance().request(SD::request_t::RELOAD);
        }
      },
      LV_EVENT_VALUE_CHANGED, NULL);

  lv_obj_t *exportButton = lv_button_create(menu.page);
  lv_obj_t *exportLabel = lv_label_create(exportButton);
  lv_label_set_text(exportLabel, m_ExportSettingsStr);
  lv_obj_center(exportLabel);
  lv_obj_add_flag(exportButton, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_group_add_obj(m_Group, exportButton);
  lv_obj_add_event_cb(
      exportButton,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->showStorageConfirm(false);
      },
      LV_EVENT_CLICKED, this);

  lv_obj_t *importButton = lv_button_create(menu.page);
  lv_obj_t *importLabel = lv_label_create(importButton);
  lv_label_set_text(importLabel, m_ImportSettingsStr);
  lv_obj_center(importLabel);
  lv_obj_add_flag(importButton, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_group_add_obj(m_Group, importButton);
  lv_obj_add_event_cb(
      importButton,
      [](lv_event_t *e) {
        auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
        ui->showStorageConfirm(true);
      },
      LV_EVENT_CLICKED, this);

  lv_obj_t *cardInfo = lv_menu_cont_create(menu.page);
  lv_obj_set_width(cardInfo, LV_PCT(100));
  lv_obj_t *cardInfoLabel = lv_label_create(cardInfo);
  lv_label_set_text_fmt(cardInfoLabel, "%s\nNot mounted", m_CardInfoStr);
  lv_label_set_long_mode(cardInfoLabel, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(cardInfoLabel, LV_PCT(100));

  // serviceStorage() requests the mount on page entry and refreshes the label
  m_StorageMenuMain = menu.main;
  m_StoragePage = menu.page;
  m_StorageInfoLabel = cardInfoLabel;

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::showStorageConfirm(bool import) {
  if (m_StorageMessageBox != nullptr) {
    return;
  }

  m_StorageImport = import;
  m_StorageMessageBox = lv_msgbox_create(nullptr);
  lv_msgbox_add_title(m_StorageMessageBox, import ? "Import Settings" : "Export Settings");
  lv_msgbox_add_text(m_StorageMessageBox,
                     import ? "Overwrite all settings and restart?" : "Write all settings to SD?");
  lv_obj_set_width(m_StorageMessageBox, LV_PCT(100));
  lv_obj_center(m_StorageMessageBox);

  lv_obj_t *cancel = lv_msgbox_add_footer_button(m_StorageMessageBox, "Cancel");
  lv_obj_t *confirm = lv_msgbox_add_footer_button(m_StorageMessageBox, "Confirm");
  lv_obj_add_event_cb(
      cancel,
      [](lv_event_t *e) { static_cast<UI *>(lv_event_get_user_data(e))->cancelStorageAction(); },
      LV_EVENT_CLICKED, this);
  lv_obj_add_event_cb(
      confirm,
      [](lv_event_t *e) { static_cast<UI *>(lv_event_get_user_data(e))->confirmStorageAction(); },
      LV_EVENT_CLICKED, this);
  acquireModalInput(m_StorageMessageBox, {cancel, confirm}, confirm);
}

void UI::cancelStorageAction(void) {
  if (m_StorageMessageBox == nullptr) {
    return;
  }

  releaseModalInput(m_StorageMessageBox);
  lv_msgbox_close_async(m_StorageMessageBox);
  m_StorageMessageBox = nullptr;
}

void UI::confirmStorageAction(void) {
  if (m_StorageMessageBox == nullptr) {
    return;
  }

  const bool import = m_StorageImport;
  lv_obj_t *messageBox = m_StorageMessageBox;
  m_StorageMessageBox = nullptr;
  releaseModalInput(messageBox);
  lv_msgbox_close_async(messageBox);

  // the SD writer task closes a running track, runs the transfer, and
  // restarts the device after a successful import
  SD::getInstance().request(import ? SD::request_t::IMPORT : SD::request_t::EXPORT);
}

void UI::addSettingsMenu(void) {
  menu_t &menu = addMenu(m_SettingsStr, &icon_settings);

#if FURBLE_PANEL_320X240
  // Content-sized rows at every text size: equal row slices gave each cell
  // less height than the 48 px icon plus its name, so the names were clipped
  // away below the icon. The page scrolls when four rows stop fitting.
  lv_obj_set_grid_dsc_array(menu.page, m_GridLayoutColDsc.data(),
                            m_SettingsGridLayoutRowDscContent.data());
  lv_obj_set_layout(menu.page, LV_LAYOUT_GRID);
#else
#endif
  lv_obj_set_size(menu.page, LV_PCT(100), LV_PCT(100));
  lv_obj_center(menu.page);

  addDisplayMenu(menu);
  addFeaturesMenu(menu);
  addIRSettingsMenu(menu);
  addSensorsMenu(menu);
  addGPSMenu(menu);
  addTimeMenu(menu);
  addIntervalometerMenu(menu);
  addThemeMenu(menu);
  addTextSizeMenu(menu);
  // Only the boards that float their legends over the page get the placement
  // setting. Everywhere else the legends are flex children of the navigation
  // bar and there is nothing to place, so the entry is absent rather than
  // present and inert.
  addBluetoothMenu(menu);
  addAboutMenu(menu);
  addPowerMenu(menu);
  addFeedbackMenu(menu);
  // after 'Power', the battery page it builds is linked from diagnostics
  addDiagnosticsMenu(menu);
  if (SD::getInstance().isSupported()) {
    addStorageMenu(menu);
  }

  lv_menu_set_load_page_event(menu.main, menu.button, menu.page);
}

void UI::updateItems(const menu_t &menu) {
  if (CameraList::size() == 0) {
    return;
  }

  addCameraItem(CameraList::size() - 1, menu, MODE_SCAN);
}

void UI::updateGestureTimer(void) {
  m_GestureSettingsSeen = m_GestureSettingsGeneration.load(std::memory_order_acquire);
  m_WakeGesture = Settings::load<Settings::IMU_WAKE>();
  if (m_WakeGesture > 3) {
    m_WakeGesture = 0;
  }
  m_DoubleTapShutter = Settings::load<Settings::IMU_TRIG>();

  const bool imuEnabled = imuEnabledForUI();
  const bool gesturesEnabled = imuEnabled && ((m_WakeGesture != 0) || m_DoubleTapShutter);
  showIMUGestureWidgets(imuEnabled);

  if (!gesturesEnabled) {
    if (m_GestureTimer != nullptr) {
      lv_timer_del(m_GestureTimer);
      m_GestureTimer = nullptr;
    }
    m_GestureDetector.reset();
    return;
  }

  m_GestureDetector.reset();
  if (m_GestureTimer == nullptr) {
    m_GestureTimer = lv_timer_create(gestureUpdate, GESTURE_POLL_MS, this);
  }
}

void UI::gestureUpdate(lv_timer_t *timer) {
  FURBLE_SIM_TIMER_FIRE("gesture_timer");
  auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
  ui->pollGesture();
}

void UI::pollGesture(void) {
  const bool imuEnabled = imuEnabledForUI();
  if (!imuEnabled) {
    // Sensor availability can change independently of the IMU setting while
    // this page is open. Keep every gesture control disabled and stop polling
    // so an unplugged/failed sensor does not burn the gesture timer forever.
    showIMUGestureWidgets(false);
    if (m_GestureTimer != nullptr) {
      lv_timer_del(m_GestureTimer);
      m_GestureTimer = nullptr;
    }
    m_GestureDetector.reset();
    return;
  }
  showIMUGestureWidgets(true);
  GestureDetector::gesture_t gesture;
  if (m_GestureDetector.poll(m_DoubleTapShutter, gesture)) {
    handleGesture(gesture);
  }
}

void UI::handleGesture(GestureDetector::gesture_t gesture) {
  const char *name = "unknown";
  bool wakes = false;
  if (gesture == GestureDetector::gesture_t::TAP) {
    name = "tap";
    wakes = (m_WakeGesture == 1) || (m_WakeGesture == 3);
  } else if (gesture == GestureDetector::gesture_t::SHAKE) {
    name = "shake";
    wakes = (m_WakeGesture == 2) || (m_WakeGesture == 3);
  } else if (gesture == GestureDetector::gesture_t::DOUBLE_TAP) {
    name = "double_tap";
    wakes = (m_WakeGesture == 1) || (m_WakeGesture == 3);
  }

  ESP_LOGI("ui", "IMU gesture: %s", name);
#if defined(FURBLE_SIM)
  m_GestureEvents++;
  m_GestureLast = name;
#endif
  const bool inactive = displayIsInactive();
  if (wakes) {
    wakeDisplayFromGesture();
    if (inactive) {
      return;
    }
  }

  if ((gesture == GestureDetector::gesture_t::DOUBLE_TAP) && m_DoubleTapShutter && !inactive) {
    fireGestureShutter();
  }
}

void UI::wakeDisplayFromGesture(void) {
  // Use the same panel/APB/PMIC state machine as button wake. Directly calling
  // Display::screen().wakeup() leaves m_DisplayOff, icon timers and power locks out of
  // sync on the display-off path.
  const bool wasOff = m_DisplayOff;
  const bool wasDim = m_DisplayState == DisplayState::DIM;
  wakeDisplay();
  if (wasOff || wasDim) {
    Display::setBrightness(Settings::load<Settings::BRIGHTNESS>());
    m_DisplayState = DisplayState::ACTIVE;
#if defined(FURBLE_SIM)
    Sim::profilerSetDisplayState("on");
#endif
  }
  if (m_Display != nullptr) {
    lv_display_trigger_activity(m_Display);
  }
}

bool UI::displayIsInactive(void) const {
  return (m_Display != nullptr) && (m_InactivityTimeout > 0)
         && (lv_disp_get_inactive_time(m_Display) > m_InactivityTimeout);
}

bool UI::canTriggerGesture(void) const {
  if (Control::getInstance().getState() != Control::STATE_ACTIVE) {
    return false;
  }

  if (m_ShutterLock || (m_MainMenu.main == nullptr)) {
    return false;
  }

  auto *page = lv_menu_get_cur_main_page(m_MainMenu.main);
  if ((page != m_Menu.at(m_ConnectedStr).page) && (page != m_Menu.at(m_RemoteShutter).page)) {
    return false;
  }

  switch (m_IntervalometerState.load()) {
    case Intervalometer::STATE_WAIT:
    case Intervalometer::STATE_SHUTTER_OPEN:
    case Intervalometer::STATE_DELAY:
      return false;
    case Intervalometer::STATE_IDLE:
    case Intervalometer::STATE_FINISHED:
      break;
  }

  return true;
}

void UI::fireGestureShutter(void) {
  // The detector's 750 ms refractory period is what guarantees one gesture is
  // one frame. This timer check is the second line: it keeps a press and its
  // release paired if a future caller ever reaches here faster than 30 ms.
  if ((m_GestureShutterTimer != nullptr) || !canTriggerGesture()) {
    return;
  }

#if defined(FURBLE_SIM)
  // Count the decision, not the queue result. A send on a dropped link fails on
  // its own, which would mask a missing guard rather than expose it.
  m_GestureShutterSends++;
#endif
  auto &control = Control::getInstance();
  if (control.sendCommand(Control::CMD_SHUTTER_PRESS) != pdTRUE) {
    ESP_LOGW("ui", "IMU shutter press was not queued");
    return;
  }

  constexpr uint32_t SHUTTER_HOLD_MS = 30;
  m_GestureShutterTimer = lv_timer_create(gestureShutterRelease, SHUTTER_HOLD_MS, this);
  if (m_GestureShutterTimer == nullptr) {
    control.sendCommand(Control::CMD_SHUTTER_RELEASE);
    ESP_LOGW("ui", "IMU shutter release timer was not created");
  }
}

void UI::gestureShutterRelease(lv_timer_t *timer) {
  auto *ui = static_cast<UI *>(lv_timer_get_user_data(timer));
  Control::getInstance().sendCommand(Control::CMD_SHUTTER_RELEASE);
  lv_timer_del(timer);
  ui->m_GestureShutterTimer = nullptr;
}

void UI::setInactivityTimeout(uint8_t timeout) {
  m_InactivityTimeout = m_InactivityTimeouts[inactivityIndex(timeout)];
}

void UI::processInactivity(void) {
  // Only a pending power-off countdown holds the panel awake through this
  // state machine. The plain warning rides the normal dim and sleep path, a
  // battery at 10 percent must not pin the backlight until it is flat. The
  // idle clock keeps running either way, so auto off is not postponed.
  const bool holdAwake = m_LowBatteryPowerOffPending;
  bool timedOut = !holdAwake && (m_InactivityTimeout > 0)
                  && (lv_disp_get_inactive_time(m_Display) > m_InactivityTimeout);

  if (!timedOut) {
    if (m_DisplayState == DisplayState::DIM) {
      auto brightness = Settings::load<Settings::BRIGHTNESS>();
      Display::setBrightness(brightness);
      m_DisplayState = DisplayState::ACTIVE;
      m_DimSinceMs = 0;
#if defined(FURBLE_SIM)
      Sim::profilerSetDisplayState("on");
#endif
    } else if (m_DisplayState == DisplayState::OFF && !isBlindRemoteActive()) {
      wakeDisplay();
    }
    return;
  }

  // If the IP5306 keep-on write did not read back, a panel-off load falls
  // under the PMIC's 45 mA cutoff. Force the dim-only mode for this boot
  // rather than powering the unit off. Working units keep their setting.
  if (!Platform::canTurnDisplayOff() && (m_DisplayOffMode != 0)) {
    ESP_LOGW(LOG_TAG, "IP5306 keep-on unset, forcing Dim");
    m_DisplayOffMode = 0;
  }

  switch (m_DisplayOffMode) {
    case 0:
    case 3:
      if (m_DisplayState == DisplayState::OFF) {
        // Mode 0 wakes a panel left asleep by a previous mode. Mode 3 is the
        // one that puts it to sleep, so it must stay asleep until activity.
        if (m_DisplayOffMode == 0) {
          wakeDisplay();
        }
        break;
      }
      if (m_DisplayState == DisplayState::ACTIVE) {
        Display::setBrightness(m_MinimumBrightness);
        m_DisplayState = DisplayState::DIM;
        m_DimSinceMs = tick();
#if defined(FURBLE_SIM)
        Sim::profilerSetDisplayState("dim");
#endif
      } else if ((m_DisplayOffMode == 3) && (m_DisplayState == DisplayState::DIM)
                 && DisplayPolicy::dimToOffDue(true, tick(), m_DimSinceMs)) {
        // Additive staged mode: dim first, then sleep after a fixed dwell.
        sleepDisplay();
      }
      break;
    case 1:
    case 2:
      if (m_DisplayState == DisplayState::DIM) {
        auto brightness = Settings::load<Settings::BRIGHTNESS>();
        Display::setBrightness(brightness);
        m_DisplayState = DisplayState::ACTIVE;
#if defined(FURBLE_SIM)
        Sim::profilerSetDisplayState("on");
#endif
      }
      if (m_DisplayState == DisplayState::ACTIVE) {
        sleepDisplay();
      }
      break;
    default:
      m_DisplayOffMode = 0;
      break;
  }
}

void UI::reloadPowerPolicies(void) {
  m_AutoOffSetting = Settings::load<Settings::AUTO_OFF>();
  m_LowBattSetting = Settings::load<Settings::LOW_BATT>();
  m_AutoOffChargingSetting = Settings::load<Settings::AUTO_OFF_CHARGING>();

  // a policy change restarts the whole evaluation, including the warn latch
  m_LowBatteryWarned = false;
  m_LowBatteryWarnCount = 0;
  m_LowBatteryOffCount = 0;
  m_LowBatteryPowerOffPending = false;
  closeLowBatteryWarning();
}

void UI::updateChargingPowerPolicy(void) {
  const auto &caps = Platform::getInstance().getBatteryCaps();
  const bool charging = caps.charging && m_Status.battery.charging;
  if (charging && !m_ChargingSleepLock.has_value()) {
    m_ChargingSleepLock.emplace(Power::LockType::NO_LIGHT_SLEEP, "charging");
  } else if (!charging && m_ChargingSleepLock.has_value()) {
    m_ChargingSleepLock.reset();
  }
}

void UI::processAutoOff(void) {
  updateChargingPowerPolicy();
  if (m_PoweringOff || !Board::profile().canPowerOff) {
    return;
  }

  // A refused power off blocks the UI task for the whole handshake, so the
  // automatic path waits for its backoff instead of retrying on the next pass.
  if (AutoOff::retryBlocked(Platform::getInstance().tick(), m_PowerOffRetryAt)) {
    return;
  }

  // STATE_IDLE also covers an active discovery scan, do not cut it short
  const auto &caps = Platform::getInstance().getBatteryCaps();
  const bool charging = caps.charging && m_Status.battery.charging;
  if (!AutoOff::shouldPowerOff(m_AutoOffSetting,
                               Control::getInstance().getState() == Control::STATE_IDLE,
                               Scan::getInstance().isActive(), lv_disp_get_inactive_time(m_Display),
                               charging, m_AutoOffChargingSetting)) {
    return;
  }

  ESP_LOGI("ui", "Auto power off after %u minutes idle.", m_AutoOffSetting);
  doPowerOff();
}

void UI::showLowBatteryWarning(bool powerOff) {
  // Wake through the display state machine so the SLPIN/SLPOUT dwell, the APB
  // lock and the icon timer stay consistent. processInactivity holds the panel
  // awake only while a power-off countdown is pending, the plain warning lets
  // the display dim and sleep again. The idle clock is never touched.
  wakeDisplay();
  if (m_DisplayState == DisplayState::DIM) {
    Display::setBrightness(Settings::load<Settings::BRIGHTNESS>());
    m_DisplayState = DisplayState::ACTIVE;
  }

  if (m_LowBatteryMessageBox == nullptr) {
    m_LowBatteryMessageBox = lv_msgbox_create(nullptr);
    lv_msgbox_add_title(m_LowBatteryMessageBox, "Low battery");
    lv_obj_set_width(m_LowBatteryMessageBox, LV_PCT(100));

    lv_obj_t *content = lv_msgbox_get_content(m_LowBatteryMessageBox);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    m_LowBatteryMessage = lv_label_create(content);
    lv_label_set_long_mode(m_LowBatteryMessage, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(m_LowBatteryMessage, LV_PCT(80));

    // Dismissing closes the box. It also cancels a pending power off, the
    // press proves a user is present and the policy re-arms after another
    // qualifying 30 seconds.
    lv_obj_t *dismiss = lv_msgbox_add_footer_button(m_LowBatteryMessageBox, "OK");
    lv_obj_add_event_cb(
        dismiss,
        [](lv_event_t *e) {
          auto *ui = static_cast<UI *>(lv_event_get_user_data(e));
          ui->m_LowBatteryOffCount = 0;
          ui->m_LowBatteryPowerOffPending = false;
          ui->closeLowBatteryWarning();
        },
        LV_EVENT_CLICKED, this);

    acquireModalInput(m_LowBatteryMessageBox, {dismiss}, dismiss);
  }

  lv_label_set_text(m_LowBatteryMessage, powerOff ? m_LowBattCriticalText : m_LowBattWarnText);
}

void UI::closeLowBatteryWarning(void) {
  if (m_LowBatteryMessageBox != nullptr) {
    releaseModalInput(m_LowBatteryMessageBox);
    lv_msgbox_close_async(m_LowBatteryMessageBox);
    m_LowBatteryMessageBox = nullptr;
    m_LowBatteryMessage = nullptr;
  }
}

void UI::processLowBattery(void) {
  if (m_PoweringOff || !Board::profile().canPowerOff) {
    return;
  }

  const uint8_t policy = m_LowBattSetting;
  if ((policy == 0) || (policy > 2)) {
    m_LowBatteryWarnCount = 0;
    m_LowBatteryOffCount = 0;
    m_LowBatteryPowerOffPending = false;
    closeLowBatteryWarning();
    return;
  }

  const auto &caps = Platform::getInstance().getBatteryCaps();
  if (!caps.level) {
    return;
  }

  // The battery sample already includes the PMIC charging read. Do not wake
  // the PMIC again from this one-second policy check.
  if (caps.charging && m_Status.battery.charging) {
    m_LowBatteryWarnCount = 0;
    m_LowBatteryOffCount = 0;
    m_LowBatteryWarned = false;
    m_LowBatteryPowerOffPending = false;
    closeLowBatteryWarning();
    return;
  }

  // Boards without a charging measurement leave the guard above inert, the
  // device could be sitting on USB power. Warn only, never power off there.
  const bool canPowerOff = (policy == 2) && caps.charging;
  if (!canPowerOff) {
    m_LowBatteryOffCount = 0;
    m_LowBatteryPowerOffPending = false;
  }

  // Hysteresis counts consecutive qualifying battery samples, not wall clock.
  // The battery refreshes every 5 s, six samples in a row is 30 s.
  if (m_Status.sampleCount != m_LowBatterySampleSeen) {
    m_LowBatterySampleSeen = m_Status.sampleCount;

    // A failed M5PM1 read clamps the level to zero, and a total failure also
    // reports zero millivolts, which is no reading rather than an empty pack.
    // Only trust a zero level when a plausible low pack voltage confirms it.
    const bool badRead = (m_Status.battery.level == 0)
                         && (!caps.voltage || (m_Status.battery.voltage == 0)
                             || (m_Status.battery.voltage >= LOW_BATT_VALID_READ_MV));
    if (badRead) {
      m_LowBatteryWarnCount = 0;
      m_LowBatteryOffCount = 0;
    } else {
      // compare the smoothed level, the raw samples jitter under BLE TX bursts
      const uint8_t level = m_Status.displayLevel;

      if (level < LOW_BATT_WARN_LEVEL) {
        if (m_LowBatteryWarnCount < LOW_BATT_QUALIFY_SAMPLES) {
          m_LowBatteryWarnCount++;
        }
        if (!m_LowBatteryWarned && (m_LowBatteryWarnCount >= LOW_BATT_QUALIFY_SAMPLES)) {
          m_LowBatteryWarned = true;
          showLowBatteryWarning(false);
        }
      } else {
        m_LowBatteryWarnCount = 0;
        // recovered above the warn level, retire a lingering warning
        if (!m_LowBatteryPowerOffPending) {
          closeLowBatteryWarning();
        }
      }

      if (canPowerOff) {
        if (level < LOW_BATT_OFF_LEVEL) {
          if (m_LowBatteryOffCount < LOW_BATT_QUALIFY_SAMPLES) {
            m_LowBatteryOffCount++;
          }
          if (!m_LowBatteryPowerOffPending && (m_LowBatteryOffCount >= LOW_BATT_QUALIFY_SAMPLES)) {
            m_LowBatteryPowerOffPending = true;
            m_LowBatteryPowerOffSince = Platform::getInstance().tick();
            m_LowBatteryWarned = true;
            showLowBatteryWarning(true);
          }
        } else {
          m_LowBatteryOffCount = 0;
          if (m_LowBatteryPowerOffPending) {
            // recovered mid countdown, downgrade the box or retire it
            m_LowBatteryPowerOffPending = false;
            if ((level < LOW_BATT_WARN_LEVEL) && (m_LowBatteryMessage != nullptr)) {
              lv_label_set_text(m_LowBatteryMessage, m_LowBattWarnText);
            } else {
              closeLowBatteryWarning();
            }
          }
        }
      }
    }
  }

  // the countdown runs on the one-second path so the deadline holds. A refused
  // power off blocks the UI task for the whole handshake, so the retry waits for
  // its backoff instead of running on the next one-second pass.
  if (m_LowBatteryPowerOffPending
      && ((Platform::getInstance().tick() - m_LowBatteryPowerOffSince)
          >= LOW_BATT_POWER_OFF_DELAY_MS)
      && !AutoOff::retryBlocked(Platform::getInstance().tick(), m_PowerOffRetryAt)) {
    doPowerOff();
  }
}

void UI::doPowerOff(void) {
  if (m_PoweringOff) {
    return;
  }

  m_PoweringOff = true;
  closeLowBatteryWarning();

  // TODO(plans/implemented/68-reconnect-after-restart.md): prepareRestart on feat/68 needs this
  // same quiesce ordering, a future shared helper should absorb both paths.
#if FURBLE_HAS_M5PM1
  // Stop the watchdog first, the BLE teardown below can outlast a feed period.
  Platform::getInstance().watchdogEnable(false);
#endif

  // Quiesce the intervalometer before the link drops. The shutter is held
  // open between the SHUTTER_OPEN and DELAY handlers, release it properly.
  lv_timer_pause(m_IntervalTimer);
  if (m_Intervalometer.m_State == Intervalometer::STATE_DELAY) {
    Control::getInstance().sendCommand(Control::CMD_SHUTTER_RELEASE);
  }
  m_Intervalometer.m_State = Intervalometer::STATE_IDLE;
  m_IntervalometerState.store(static_cast<uint8_t>(Intervalometer::STATE_IDLE));

  if (m_ShutterLock) {
    shutterUnlock(Control::getInstance());
  }

  doDisconnect();

#if defined(FURBLE_M5STACK_CORE)
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
#endif
  if (!Platform::getInstance().powerOff()) {
    // Either the PMIC or the SD writer refused. Stay alive rather than latching
    // a half-off state with a dead UI, and put the watchdog back the way the
    // user set it.
    ESP_LOGW("ui", "Power off failed, resuming.");
#if defined(FURBLE_M5STICKS3)
    Platform::getInstance().watchdogEnable(Settings::load<Settings::WATCHDOG>());
#endif
    m_PoweringOff = false;
    // Hold the automatic paths off for the backoff: the writer is still stuck,
    // and an immediate retry would block this task for another handshake. An
    // explicit Off or console request is not gated, because the user retrying is
    // new intent.
    m_PowerOffRetryAt = AutoOff::retryAfter(Platform::getInstance().tick());
    if (m_LowBatteryPowerOffPending) {
      // doPowerOff() closed the critical box for the attempt; the device is
      // still on, so the user needs to see why.
      showLowBatteryWarning(true);
    }
  }
}

void UI::setDisplayMode(uint8_t mode) {
  const bool console = (mode == static_cast<uint8_t>(Settings::CONSOLE));
  if (console == m_DisplayConsole) {
    return;
  }

  if (console) {
    Display::sleep();
    Power::getInstance().release(Power::LockType::APB_FREQ_MAX, "display");
    // Console mode is a panel-off state too. The PM1 status LED follows the
    // same input as the inactivity sleep, so it must not stay lit.
    Platform::getInstance().setDisplayOff(true);
    // task() skips lv_task_handler() in console mode, so no feedback timer can
    // retry a tone parked for the amplifier settle window.
    Feedback::getInstance().setTimerPathActive(false);
  } else {
    Power::getInstance().acquire(Power::LockType::APB_FREQ_MAX, "display");
    Display::wakeup(Settings::load<uint8_t>(Settings::BRIGHTNESS));
    lv_display_trigger_activity(m_Display);
    Platform::getInstance().setDisplayOff(m_DisplayOff);
    Feedback::getInstance().setTimerPathActive(true);
  }

  m_DisplayConsole = console;
}

void UI::handleLockScreen(void) {
  // toggle screen lock on power button double click for touch screens
  if (M5.Touch.isEnabled()) {
    if (M5.BtnPWR.wasDoubleClicked()) {
      m_Status.screenLocked = !m_Status.screenLocked;
    }
  }
}

void UI::task(void) {
  // Keep this loop in step with the headless vUITask() in main.cpp.
  while (true) {
    Platform::getInstance().update();
    CrashLog::update();
    MemoryPressure::tick();

    m_Mutex.lock();
    if (m_GestureSettingsSeen != m_GestureSettingsGeneration.load(std::memory_order_acquire)) {
      updateGestureTimer();
    }
#if defined(FURBLE_SIM)
    {
      std::lock_guard<std::mutex> lock(m_SimRequestMutex);
      m_SimUiThread = std::this_thread::get_id();
    }
    // Script input is part of the UI task's locked phase, just like physical
    // LVGL input. This preserves the firmware mutex hand-offs in scan startup
    // and prevents SDL-thread LVGL access.
    Sim::driverTick();
    if (Sim::exitRequested()) {
      m_Mutex.unlock();
      return;
    }
    serviceSimRequests();
#endif
    serviceRequests();
    Scan::getInstance().processPendingCallbacks();
#if defined(FURBLE_SIM)
    Sim::webuiMemoryTick();
    Sim::memoryProfileTick();
#endif
    uint32_t delayMs = LOOP_ACTIVE_MS;
    if (!m_DisplayConsole) {
      handleLockScreen();
#if defined(FURBLE_SIM)
      Sim::profilerBeginUiCycle();
#endif
#if FURBLE_LILYGO_BOARD
      // One sample per LVGL cycle, before the input devices are read, so the
      // three roles see the same snapshot and a queued keyboard event is
      // consumed exactly once.
      if (!s_LilyGoInputReady && (++s_LilyGoInputRetry % 100) == 0) {
        s_LilyGoInputReady = LilyGo::Buttons::getInstance().begin();
      }
      LilyGo::Buttons::getInstance().sample();
#endif
      const uint32_t nextTimerMs = lv_task_handler();
      // With the panel off only LVGL timers and the input poll need this
      // loop. Sleep until the next timer is due, but never longer than one
      // PMIC button poll. Each pass still runs Platform::update(), which feeds
      // the 1 s M5PM1 watchdog, and the 1 s CrashLog and MemoryPressure ticks.
      if (m_DisplayOff) {
        delayMs = std::clamp(nextTimerMs, LOOP_ACTIVE_MS, LOOP_IDLE_MAX_MS);
      }
#if defined(FURBLE_SIM)
      Sim::profilerEndUiCycle();
      Sim::fuzzCycleComplete(this);
#endif
    }
    if (!BootTimeline::recorded(BootTimeline::UI_FIRST_FRAME)) {
      BootTimeline::mark(BootTimeline::UI_FIRST_FRAME);
      BootTimeline::logSummary();
    }
    serviceStorage();
    m_Mutex.unlock();
    // Outside the UI mutex: a failed pending image restarts from here.
    OTABoot::service();

    vTaskDelay(pdMS_TO_TICKS(delayMs));
  }
}

#if defined(FURBLE_SIM)
bool UI::simulatorHome(void) {
  auto result = std::make_shared<std::atomic<bool>>(false);
  if (!simRunOnUi([this, result]() { result->store(simulatorHomeOnUi()); })) {
    return false;
  }
  return result->load();
}

bool UI::simulatorHomeOnUi(void) {
  lv_menu_clear_history(m_MainMenu.main);
  lv_menu_set_page(m_MainMenu.main, m_MainMenu.page);
  lv_group_focus_obj(m_Menu.at(m_ScanStr).button);
  return true;
}

bool UI::simulatorBack(void) {
  auto result = std::make_shared<std::atomic<bool>>(false);
  if (!simRunOnUi([this, result]() { result->store(simulatorBackOnUi()); })) {
    return false;
  }
  return result->load();
}

bool UI::simulatorBackOnUi(void) {
  lv_obj_t *back = lv_menu_get_main_header_back_button(m_MainMenu.main);
  if (back == nullptr || lv_menu_get_cur_main_page(m_MainMenu.main) == m_MainMenu.page) {
    return false;
  }

  lv_obj_send_event(back, LV_EVENT_CLICKED, m_MainMenu.main);
  return true;
}

bool UI::simPressButton(const char *name, bool hold) {
  // simRunOnUi can time out and leave the request queued, so the closure owns
  // the name instead of borrowing the caller's buffer.
  auto button = std::make_shared<const std::string>(name == nullptr ? "" : name);
  auto result = std::make_shared<std::atomic<bool>>(false);
  if (!simRunOnUi([this, button, hold, result]() {
        try {
          result->store(simPressButtonOnUi(button->c_str(), hold));
        } catch (...) {
          // An allocation failure must fail the scenario step, not unwind the
          // simulator's UI thread.
          result->store(false);
        }
      })) {
    return false;
  }
  return result->load();
}

lv_indev_t *UI::simButtonIndev(const char *name) const {
  const std::string button = name == nullptr ? "" : name;

  // Resolve the silk-screen button to its LVGL input-device role using the same
  // per-board wiring as initInputDevices(). Each board only exposes the buttons
  // the physical device has: the Sticks carry BtnA, BtnB and the side BtnPWR,
  // the Cores carry BtnA/BtnB/BtnC. Pressing a button the board lacks returns
  // null so the scenario fails loudly rather than silently doing nothing.
  lv_indev_t *indev = nullptr;
#if FURBLE_LILYGO_BOARD
  // The LilyGO roles. A scenario names the input device, not a silk-screen
  // button: the trackball's directions and center switch, and the keyboard keys
  // the `enter` and `back` names feed through injectKey.
  if (button == "left") {
    indev = m_ButtonL;
  } else if (button == "select") {
    indev = m_ButtonO;
  } else if (button == "right") {
    indev = m_ButtonR;
  }
  return indev;
#else
  switch (M5.getBoard()) {
    case m5::board_t::board_M5StickC:
    case m5::board_t::board_M5StickCPlus:
    case m5::board_t::board_M5StickCPlus2:
    case m5::board_t::board_M5StickS3:
      if (button == "pwr") {
        indev = m_ButtonL;
      } else if (button == "a") {
        indev = m_ButtonO;
      } else if (button == "b") {
        indev = m_ButtonR;
      }
      break;

    case m5::board_t::board_M5Tough:
    case m5::board_t::board_M5StackCore2:
    case m5::board_t::board_M5Stack:
      if (button == "a") {
        indev = m_ButtonL;
      } else if (button == "b") {
        indev = m_ButtonO;
      } else if (button == "c") {
        indev = m_ButtonR;
      }
      break;

    default:
      break;
  }

  return indev;
#endif
}

bool UI::simHoldButton(const char *name, uint32_t milliseconds) {
  auto button = std::make_shared<const std::string>(name == nullptr ? "" : name);
  auto result = std::make_shared<std::atomic<bool>>(false);
  if (!simRunOnUi([this, button, milliseconds, result]() {
        try {
          result->store(simHoldButtonOnUi(button->c_str(), milliseconds));
        } catch (...) {
          result->store(false);
        }
      })) {
    return false;
  }
  return result->load();
}

bool UI::simHoldButtonOnUi(const char *name, uint32_t milliseconds) {
  lv_indev_t *indev = simButtonIndev(name);
  if (indev == nullptr) {
    return false;
  }
  m_SimButtonPresses.fetch_add(1, std::memory_order_relaxed);
  m_SimButtonHolds.fetch_add(1, std::memory_order_relaxed);

  // Sample at a fixed cadence instead of one long jump so LVGL sees the
  // press-to-long-press transition and each repeat tick. The virtual clock is
  // the same clock the firmware tick callback returns, so the 1000 ms and
  // 250 ms values configured in initInputDevices are what this exercises.
  constexpr uint32_t stepMilliseconds = 20;
  const auto readCb = lv_indev_get_read_cb(indev);
  lv_indev_set_read_cb(indev, simButtonRead);
  m_SimButtonPressed = true;
  lv_indev_read(indev);
  uint32_t elapsed = 0;
  while (elapsed < milliseconds) {
    const uint32_t step = std::min(stepMilliseconds, milliseconds - elapsed);
    Sim::advanceClock(step);
    lv_indev_read(indev);
    elapsed += step;
  }
  m_SimButtonPressed = false;
  lv_indev_read(indev);
  lv_indev_set_read_cb(indev, readCb);
  return true;
}

bool UI::simPressButtonOnUi(const char *name, bool hold) {
#if FURBLE_LILYGO_BOARD
  // The keyboard path. Enter (0x0D) and Backspace (0x08) are the only keyboard
  // keys with a navigation role, because the vendor key map has no arrow keys;
  // the byte goes through the same decoder the keyboard's I2C read feeds.
  if (name != nullptr && (strcmp(name, "enter") == 0 || strcmp(name, "back") == 0)) {
    const bool enter = strcmp(name, "enter") == 0;
    m_SimButtonPresses.fetch_add(1, std::memory_order_relaxed);
    if (!hold) {
      // One key byte, queued rather than latched for a single UI cycle: the
      // driver samples every 5 ms and LVGL reads the input devices every 33 ms,
      // so the press has to survive until it is read. If it did not, this tap
      // would do nothing and the scenario below would fail.
      LilyGo::Buttons::getInstance().injectKey(enter ? 0x0D : 0x08);
      return true;
    }
    // A hold is a level on the same role the key decodes to, driven through the
    // read callback the firmware registers, so the long-press threshold and the
    // back escape are the real ones and not a shortcut in the scenario driver.
    lv_indev_t *indev = enter ? m_ButtonO : m_ButtonL;
    if (indev == nullptr) {
      return false;
    }
    m_SimButtonHolds.fetch_add(1, std::memory_order_relaxed);
    LilyGo::Buttons &buttons = LilyGo::Buttons::getInstance();
    const LilyGo::Nav role = enter ? LilyGo::Nav::SELECT : LilyGo::Nav::LEFT;
    constexpr uint32_t stepMilliseconds = 20;
    constexpr uint32_t holdMilliseconds = 1200;
    buttons.injectHold(role, true);
    lv_indev_read(indev);
    for (uint32_t elapsed = 0; elapsed < holdMilliseconds; elapsed += stepMilliseconds) {
      Sim::advanceClock(stepMilliseconds);
      lv_indev_read(indev);
    }
    buttons.injectHold(role, false);
    lv_indev_read(indev);
    return true;
  }
#endif
  lv_indev_t *indev = simButtonIndev(name);
  if (indev == nullptr) {
    return false;
  }
  m_SimButtonPresses.fetch_add(1, std::memory_order_relaxed);
  if (hold) {
    m_SimButtonHolds.fetch_add(1, std::memory_order_relaxed);
  }

  // A long press of the left button is furble's universal back escape. This is
  // the exact path buttonPWRRead/buttonARead take through handleLeftLongPress,
  // and it works even on the Remote and blind pages that hide the header back
  // arrow, the F6 case the touch-only sim could not see.
  if (indev == m_ButtonL && hold) {
    navigateBack();
    return true;
  }

  // A short tap must pass through LVGL's registered encoder read callback.
  // Sending the key directly to the group bypasses focus navigation and the
  // press/release handling used by editable widgets.
  const auto read_cb = lv_indev_get_read_cb(indev);
  lv_indev_set_read_cb(indev, simButtonRead);
  m_SimButtonPressed = true;
  lv_indev_read(indev);
  m_SimButtonPressed = false;
  lv_indev_read(indev);
  lv_indev_set_read_cb(indev, read_cb);
  return true;
}

void UI::simButtonRead(lv_indev_t *drv, lv_indev_data_t *data) {
  auto *ui = static_cast<UI *>(lv_indev_get_user_data(drv));
  data->key = ui->inputKey(drv);
  const bool pressed = ui->m_SimButtonPressed;
  // The real read callbacks run the left-button escape before the display wake
  // gate. Doing the same here lets a timed hold reach navigateBack() at the
  // firmware's 800 ms threshold instead of bypassing the real path.
  if (ui->handleLeftLongPress(drv, pressed)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }
  data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
  // The real read callbacks run every sample through the display wake gate.
  // Do the same for the synthetic press and its release, so a tap on a dark
  // screen wakes the panel and is swallowed instead of activating a hidden
  // control.
  (void)ui->handleDisplayInput(drv, data, pressed, true);
}
#endif
}  // namespace Furble
