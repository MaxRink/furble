#ifndef FURBLE_DISPLAY_H
#define FURBLE_DISPLAY_H

#include <cstdint>

#include "FurbleBoardCaps.h"

/*
 * M5GFX supplies `lgfx::LGFX_Device`, the type this seam hands out, but it is on
 * the include path of a firmware or simulator build only. A host test and the
 * static analyser both read this header and neither draws anything, so the
 * include is probed instead of assumed: where M5GFX is reachable the seam is
 * declared exactly as before, and where it is not the header is empty rather
 * than a hard error. The static analysis job runs clang-tidy on this file in
 * isolation, which is how the unconditional include broke it.
 */
#if defined(__has_include)
#if __has_include(<M5GFX.h>)
#define FURBLE_DISPLAY_HAS_M5GFX 1
#include <M5GFX.h>
#endif
#endif

namespace Furble {
namespace Display {

/**
 * Panel geometry the T-Beam driver configures and the simulator models.
 */
constexpr int32_t TBEAM_PANEL_WIDTH = 128;
constexpr int32_t TBEAM_PANEL_HEIGHT = 64;

namespace Detail {

/**
 * The address the panel answered on, or 0 when neither answered.
 */
constexpr uint8_t choosePanelAddress(bool ack_primary, bool ack_secondary) {
  if (ack_secondary) {
    return 0x3D;
  }
  return ack_primary ? static_cast<uint8_t>(0x3C) : static_cast<uint8_t>(0);
}

/** SH1106 multiplex ratio for a panel of `height` rows. */
constexpr uint8_t sh1106MuxRatio(int32_t height) {
  return static_cast<uint8_t>(height - 1);
}

/**
 * One address probe: an address-only transaction, judged by its stop.
 *
 * M5GFX reports a NACK from i2c_wait() through endTransaction(), so the stop's
 * result is the acknowledgement and a successful begin proves nothing. The stop
 * is sent even when the begin failed, to release the bus. `begin` and `end`
 * are the two bus calls; the firmware passes the lgfx::i2c ones.
 */
template <typename Begin, typename End>
bool probeAddress(Begin begin, End end) {
  const bool started = begin();
  const bool acked = end();
  return started && acked;
}

/**
 * Probe both strapped panel addresses, 0x3C then 0x3D, always both, and pick
 * one with choosePanelAddress(). `probe(address)` answers one address.
 */
template <typename Probe>
uint8_t probePanel(Probe probe) {
  const bool ackPrimary = probe(static_cast<uint8_t>(0x3C));
  const bool ackSecondary = probe(static_cast<uint8_t>(0x3D));
  return choosePanelAddress(ackPrimary, ackSecondary);
}

/**
 * The SH1106 init stream for the 128x64 module, in M5GFX Panel_SH110x's flat
 * format (commands and their arguments, ended by 0xFF 0xFF). It is M5GFX
 * 0.2.27's own list with the multiplex argument set for 64 rows: the class
 * default 0x7F is the 128-row value, which a 64-common module decodes as
 * pages 0 to 7 repeated. The names are the Panel_SH110x CMD_ constants.
 */
inline constexpr uint8_t SH1106_128X64_INIT[] = {
    0xAE,  // CMD_DISP_OFF
    0x40,  // CMD_SETSTARTLINE
    0xEE,  // CMD_READMODIFYWRITE_END
    0x20,  // CMD_PAGEADDRESSINGMODE
    0xDC,  // CMD_SETDISPSTARTLINE
    0x00,
    0xD5,  // CMD_SETDISPLAYCLOCKDIV
    0x50,
    0xA8,  // CMD_SETMULTIPLEX
    sh1106MuxRatio(TBEAM_PANEL_HEIGHT),
    0xD3,  // CMD_SETDISPLAYOFFSET
    0x00,
    0xAD,  // CMD_DCDC
    0x8B,
    0xA0,  // CMD_SEGREMAP
    0xC0,  // CMD_COMSCANINC
    0xD9,  // CMD_SETPRECHARGE
    0x20,
    0xDB,  // CMD_SETVCOMDETECT
    0x35,
    0xA4,  // CMD_DISPLAYALLON_RESUME
    0x81,  // CMD_SETCONTRAST
    0x00,
    0xDA,  // CMD_SETCOMPINS
    0x12,
    0xAF,  // CMD_DISP_ON
    0xFF,
    0xFF,  // end
};

/**
 * Widen an area to the column and row pairs a paired-window controller needs:
 * the start is floored to even and the end is ceiled to odd, so both the start
 * and the span are even (CO5300 datasheet V0.01, 7.5.21 CASET p. 159 and 7.5.22
 * RASET p. 161). The area only grows, so everything that was dirty is still
 * redrawn; LVGL then renders and flushes the widened area. A panel whose size
 * is even keeps the widened end inside the panel.
 */
constexpr void roundToPairs(int32_t &x1, int32_t &y1, int32_t &x2, int32_t &y2) {
  x1 &= ~static_cast<int32_t>(1);
  y1 &= ~static_cast<int32_t>(1);
  x2 |= 1;
  y2 |= 1;
}

struct Extent {
  int32_t width;
  int32_t height;
};

/**
 * Resolve the LVGL display dimensions from the panel state.
 *
 * When an own-panel probe failed (`ready` is false), M5GFX leaves the unopened
 * panel at 0x0. Keeping a positive fallback extent avoids a zero-sized LVGL
 * display and negative width arithmetic while all panel I/O stays gated on
 * `Display::ready()`.
 */
constexpr Extent resolveExtent(bool ready,
                               int32_t panelWidth,
                               int32_t panelHeight,
                               int32_t fallbackWidth,
                               int32_t fallbackHeight) {
  if (ready && (panelWidth > 0) && (panelHeight > 0)) {
    return {panelWidth, panelHeight};
  }
  return {fallbackWidth > 0 ? fallbackWidth : 1, fallbackHeight > 0 ? fallbackHeight : 1};
}

/**
 * Whether Display::begin() may start the panel.
 *
 * The panel may start only when its supply rail is known up (or the board has
 * no switched panel rail). A failed rail step leaves the panel unpowered, so
 * begin() must return before it calls powerOn() and enables the XL9555 panel
 * output or sends the controller's init stream.
 */
constexpr bool panelStartAllowed(bool railReady) {
  return railReady;
}

}  // namespace Detail

}  // namespace Display
}  // namespace Furble

#if defined(FURBLE_DISPLAY_HAS_M5GFX)

// LVGL's display handle, declared exactly as LVGL 9 declares it (lv_types.h),
// so this header needs no LVGL include.
typedef struct _lv_display_t lv_display_t;

/**
 * The display the UI draws through.
 *
 * On every M5 board this is M5Unified's own display, which `M5.begin()`
 * configures from the detected board; the adapter defines `screen()` and every
 * other entry point here is a one-line forwarder, so the M5 images behave
 * exactly as they did before the seam existed.
 *
 * On a LilyGO board M5Unified detects nothing it can drive, so this is a device
 * built in src/FurbleDisplay.cpp from an M5GFX panel class plus the board's
 * real wiring (include/FurbleLilyGo.h). That is the panel configuration path
 * the LilyGO family shares: an ST7789 reached over SPI on the T-Deck, a CO5300
 * reached over QSPI on the T-Watch Ultra, and an SH1106 over I2C on the T-Beam
 * Supreme. A third LilyGO board whose controller M5GFX
 * 0.2.27 already carries costs one facts row and no display code; a board whose
 * controller it does not carry (RM67162, SH8601, ST7796 outside what M5GFX
 * ships) needs a driver before it can have a row at all, which is why those
 * rows are absent rather than guessed.
 */
namespace Furble {
namespace Display {

#if FURBLE_HAS_OWN_PANEL

/** The device the UI draws through. Valid after begin(). */
lgfx::LGFX_Device &screen(void);

/**
 * Record whether the board's panel supply rail is known up.
 *
 * Platform::init() calls this with the facts row's panel rail answer before
 * begin(). A false value makes begin() return false before powerOn() can
 * enable the XL9555 panel supply or start the controller. It defaults to true
 * for the simulator, which has no PMIC model.
 */
void setPanelRailReady(bool ready);

/** True when the panel rail is known up and begin() may touch the panel. */
bool panelRailReady(void);

/**
 * Bring the board panel up.
 *
 * Returns false when the panel rail is not up or the panel did not answer.
 * Drawing then stays off the bus rather than into a device that is not there.
 */
bool begin(void);

/** True after a panel answered on a powered rail. */
bool ready(void);

/** Panel width in pixels, 0 before begin(). */
int32_t width(void);

/** Panel height in pixels, 0 before begin(). */
int32_t height(void);

/** Positive LVGL extent: live panel size when ready(), else the board nominal size. */
Detail::Extent uiExtent(void);

/**
 * Fit the UI's LVGL display to this panel's window rules. On a paired-window
 * controller (FURBLE_PANEL_PAIRED_WINDOW, the CO5300) it installs the
 * invalidate-area rounder; on every other panel it does nothing.
 */
void attach(lv_display_t *display);

#else
/*
 * The M5 side of the seam.
 *
 * `screen()` is defined by src/FurbleUI.cpp for an M5 image: that file is
 * compiled by every M5 display image and by the simulator, which is exactly the
 * set of M5 images that calls the seam. Everything else here is a plain
 * forwarder, so the seam added no coupling to this header: it removed 41
 * `M5.Display` uses from four files and added one.
 */
lgfx::LGFX_Device &screen(void);

inline bool begin(void) {
  return true;
}

inline bool ready(void) {
  return true;
}

inline int32_t width(void) {
  return screen().width();
}

inline int32_t height(void) {
  return screen().height();
}

inline Detail::Extent uiExtent(void) {
  return Detail::resolveExtent(true, screen().width(), screen().height(), screen().width(),
                               screen().height());
}

/** An M5 panel takes any LVGL window, so there is nothing to attach. */
inline void attach(lv_display_t *display) {
  (void)display;
}

#endif

/** Set panel brightness when a live panel answered begin(). */
inline void setBrightness(uint8_t brightness) {
  if (ready()) {
    screen().setBrightness(brightness);
  }
}

/** Wait for pending panel DMA when a live panel answered begin(). */
inline void waitDMA(void) {
  if (ready()) {
    screen().waitDMA();
  }
}

/** Drain DMA and put the panel to sleep when a live panel answered begin(). */
inline void sleep(void) {
  if (ready()) {
    screen().waitDMA();
    screen().sleep();
  }
}

/** Wake the panel and restore brightness when a live panel answered begin(). */
inline void wakeup(uint8_t brightness) {
  if (ready()) {
    screen().wakeup();
    screen().setBrightness(brightness);
  }
}

}  // namespace Display
}  // namespace Furble

#endif

#endif  // FURBLE_DISPLAY_HAS_M5GFX
