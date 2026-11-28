#include <cstring>

#include <esp_system.h>

#include <M5Unified.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "FurbleBoard.h"
#include "FurbleBoardCaps.h"
#if FURBLE_HAS_OWN_PANEL
#include "FurbleDisplay.h"
#endif
#include "FurbleBootScreen.h"
#include "FurbleBootTimeline.h"
#include "FurblePlatform.h"
#include "FurbleSettings.h"
#include "FurbleTypes.h"

namespace Furble {

bool BootScreen::s_Enabled = false;
bool BootScreen::s_Shown = false;
uint8_t BootScreen::s_Total = 1;
uint8_t BootScreen::s_Step = 0;
uint32_t BootScreen::s_StartedAt = 0;

int32_t BootScreen::s_Width = 0;
int32_t BootScreen::s_Height = 0;
int32_t BootScreen::s_BarX = 0;
int32_t BootScreen::s_BarY = 0;
int32_t BootScreen::s_BarWidth = 0;
int32_t BootScreen::s_BarHeight = 0;
int32_t BootScreen::s_LabelY = 0;

namespace {

// Keep the splash visible at least this long so a fast boot does not flash the
// wordmark past. Real boots spend longer than this in BLE init, so the pad in
// finish() is usually zero. Skipped entirely in the simulator.
[[maybe_unused]] constexpr uint32_t MIN_VISIBLE_MS = 700;

// Panels this short take the compact layout in begin(). The 64-row SH1106 is
// the one today; the proportional layout needs about 80 rows.
constexpr int32_t COMPACT_HEIGHT = 64;
bool s_Compact = false;

// A dark slate background with a bright accent bar reads on every panel class.
constexpr uint8_t BG_R = 8, BG_G = 10, BG_B = 16;
constexpr uint8_t BAR_R = 0, BAR_G = 168, BAR_B = 220;
constexpr uint8_t FRAME_R = 60, FRAME_G = 64, FRAME_B = 76;

/** Human readable last reset reason. */
const char *resetReason(void) {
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
      return "Int WDT";
    case ESP_RST_TASK_WDT:
      return "Task WDT";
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

#if FURBLE_PANEL_PAIRED_WINDOW
// A paired-window panel (the CO5300) drops every draw whose column or width is
// odd, which is most of a text run, so the splash is drawn into a full-frame
// canvas in PSRAM and pushed whole: a window at 0,0 spanning the even panel
// size is always a valid pair. 410x502 at 16 bits is 411,640 bytes, held only
// from begin() to finish().
lgfx::LGFX_Sprite g_Canvas;

lgfx::LGFX_Sprite &surface(void) {
  return g_Canvas;
}

bool openSurface(void) {
  g_Canvas.setPsram(true);
  g_Canvas.setColorDepth(16);
  return g_Canvas.createSprite(Display::screen().width(), Display::screen().height()) != nullptr;
}

void present(void) {
  if (g_Canvas.getBuffer() != nullptr) {
    g_Canvas.pushSprite(&Display::screen(), 0, 0);
  }
}

void closeSurface(void) {
  g_Canvas.deleteSprite();
}
#else
#if FURBLE_HAS_OWN_PANEL
lgfx::LGFX_Device &surface(void) {
  return Display::screen();
}
#else
M5GFX &surface(void) {
  return M5.Display;
}
#endif

bool openSurface(void) {
  return true;
}

void present(void) {}

void closeSurface(void) {}
#endif

}  // namespace

void BootScreen::begin(uint8_t totalStages) {
  s_Enabled = Settings::load<Settings::BOOT_SPLASH>();
  s_Shown = false;
  s_Step = 0;
  s_Total = (totalStages == 0) ? 1 : totalStages;
  s_StartedAt = Platform::getInstance().tick();

  if (!s_Enabled) {
    return;
  }

  if (!openSurface()) {
    // The panel did not come up, so there is nothing to size a canvas from.
    s_Enabled = false;
    return;
  }
  auto &display = surface();
  s_Width = display.width();
  s_Height = display.height();
  s_Compact = s_Height <= COMPACT_HEIGHT;
  if ((s_Width <= 0) || (s_Height <= 0)) {
    // No usable panel (headless build), stay a silent no-op.
    s_Enabled = false;
    return;
  }

  // Scale the wordmark to the panel: size 2 on the 80 px StickC, size 3 on the
  // 135 px sticks, larger on the 320 px cores. drawString clips to the panel,
  // and the info lines below always use the compact base font.
  const uint8_t wordSize = s_Compact ? 2 : (s_Width >= 320) ? 4 : (s_Width >= 130) ? 3 : 2;

  // Layout is proportional so it fits 80x160, 135x240 and 320x240.
  int32_t wordY = s_Height / 4;
  int32_t infoY = s_Height / 2;
  const int32_t lineH = s_Compact ? 10 : 12;
  s_BarHeight = (s_Height >= 200) ? 12 : 8;
  s_BarWidth = (s_Width * 3) / 4;
  s_BarX = (s_Width - s_BarWidth) / 2;
  s_BarY = (s_Height * 82) / 100;
  s_LabelY = s_BarY - lineH - 2;
  if (s_Compact) {
    // A 64-row panel (the T-Beam's SH1106) has no room for the proportional
    // layout: its version, board and reset lines land on the label band and
    // the bar. Rows, top to bottom: the wordmark on 2..17, the version on
    // 22..29, the board name on 32..39, the stage label's cleared band on
    // 41..54 and a 4-row bar on 58..61. The reset reason is the first label.
    wordY = 10;
    infoY = 26;
    s_BarHeight = 4;
    s_BarY = s_Height - s_BarHeight - 2;
    s_LabelY = 47;
  }

  const auto bg = display.color565(BG_R, BG_G, BG_B);
  const auto frame = display.color565(FRAME_R, FRAME_G, FRAME_B);

  display.fillScreen(bg);
  display.setTextColor(display.color565(240, 244, 250), bg);

  // Wordmark: the furble identity, no bespoke art needed.
  display.setTextDatum(middle_center);
  display.setTextSize(wordSize);
  display.drawString(FURBLE_STR, s_Width / 2, wordY);

  // Boot info block: version, board, reset reason. Small and centered.
  display.setTextSize(1);
  display.setTextColor(display.color565(150, 158, 172), bg);
  display.drawString(FURBLE_VERSION, s_Width / 2, infoY);
  display.drawString(Board::profile().name, s_Width / 2, infoY + lineH);
  if (!s_Compact) {
    display.drawString(resetReason(), s_Width / 2, infoY + (2 * lineH));
  }

  // Empty progress bar frame.
  display.drawRect(s_BarX, s_BarY, s_BarWidth, s_BarHeight, frame);

  s_Shown = true;
  // Only a splash that actually reached the panel counts as shown. A disabled
  // setting or a headless/invalid panel returned above without drawing.
  BootTimeline::mark(BootTimeline::BOOT_SPLASH_SHOWN);
  drawProgress(s_Compact ? resetReason() : "Starting");
}

void BootScreen::drawProgress(const char *label) {
  auto &display = surface();
  const auto bg = display.color565(BG_R, BG_G, BG_B);
  const auto bar = display.color565(BAR_R, BAR_G, BAR_B);

  // Fill the bar interior proportional to completed stages.
  const int32_t inner = s_BarWidth - 2;
  int32_t filled = (inner * s_Step) / s_Total;
  if (filled < 0) {
    filled = 0;
  } else if (filled > inner) {
    filled = inner;
  }
  display.fillRect(s_BarX + 1, s_BarY + 1, inner, s_BarHeight - 2, bg);
  if (filled > 0) {
    display.fillRect(s_BarX + 1, s_BarY + 1, filled, s_BarHeight - 2, bar);
  }

  // Stage label above the bar, clear its band first so it does not overprint.
  display.fillRect(0, s_LabelY - 6, s_Width, 14, bg);
  display.setTextDatum(middle_center);
  display.setTextSize(1);
  display.setTextColor(display.color565(220, 226, 236), bg);
  display.drawString(label, s_Width / 2, s_LabelY);
  present();
}

void BootScreen::step(const char *label) {
  if (!s_Enabled) {
    return;
  }
  if (s_Step < s_Total) {
    s_Step++;
  }
  drawProgress(label == nullptr ? "" : label);
}

void BootScreen::finish(void) {
  if (!s_Enabled) {
    BootTimeline::mark(BootTimeline::BOOT_SPLASH_DONE);
    return;
  }

  s_Step = s_Total;
  drawProgress("Ready");

#if !defined(FURBLE_SIM)
  // Pad only if the whole boot, from app_main, outran the minimum visible time.
  // Measuring from begin() would add the minimum on top of a slow Platform
  // init; the splash should never extend a boot that already took longer.
  // Runs on the boot task before the UI exists, so it blocks nothing and holds
  // no mutex.
  const int64_t bootStartUs = BootTimeline::at(BootTimeline::APP_MAIN);
  const uint32_t startedAt =
      (bootStartUs >= 0) ? static_cast<uint32_t>(bootStartUs / 1000) : s_StartedAt;
  const uint32_t elapsed = Platform::getInstance().tick() - startedAt;
  if (elapsed < MIN_VISIBLE_MS) {
    vTaskDelay(pdMS_TO_TICKS(MIN_VISIBLE_MS - elapsed));
  }
#endif

  closeSurface();
  BootTimeline::mark(BootTimeline::BOOT_SPLASH_DONE);
}

bool BootScreen::wasShown(void) {
  return s_Shown;
}

uint8_t BootScreen::stepsShown(void) {
  return s_Step;
}

}  // namespace Furble
