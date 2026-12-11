#ifndef FURBLE_PANELS_H
#define FURBLE_PANELS_H

#include "FurbleBoardCaps.h"
#include "FurblePanelFacts.h"

/*
 * M5GFX panel classes for controllers the pinned M5GFX 0.2.27 does not carry.
 *
 * Each class is compiled only where its FURBLE_HAS_PANEL_ macro is 1, which no
 * board sets yet, so no shipped image contains one. Every number a class uses
 * comes from include/FurblePanelFacts.h, where the host test reads it and the
 * datasheet section or vendor source line is cited. A board PR builds a device
 * from one of these exactly as src/FurbleDisplay.cpp builds the T-Deck and
 * T-Watch Ultra panels from M5GFX's own classes: bus pins, CS, RST and the
 * rotation the UI draws in come from its facts row.
 *
 * The ST7796 class adapts upstream LovyanGFX's Panel_ST7796 (lovyan03/LovyanGFX
 * dd228d15a03900ce658fd62e120dc7cc489915dd, src/lgfx/v1/panel/Panel_ST7796.hpp),
 * and the UC8253 class follows the structure of M5GFX 0.2.27's
 * Panel_GDEW0154M09. Both are Lovyan GFX, FreeBSD licence
 * (https://github.com/lovyan03/LovyanGFX/blob/master/license.txt), author
 * lovyan03, contributors ciniml, mongonta0716 and tobozo. The init lists are
 * the vendors', not LovyanGFX's; plans/402 records where they differ.
 */

#if FURBLE_HAS_PANEL_ST7796 || FURBLE_HAS_PANEL_RM67162 || FURBLE_HAS_PANEL_CO5300_466 \
    || FURBLE_HAS_PANEL_UC8253

#include <lgfx/v1/panel/Panel_Device.hpp>
#endif

#if FURBLE_HAS_PANEL_ST7796
#include <lgfx/v1/panel/Panel_LCD.hpp>
#endif
#if FURBLE_HAS_PANEL_RM67162 || FURBLE_HAS_PANEL_CO5300_466
#include <lgfx/v1/panel/Panel_AMOLED.hpp>
#endif
#if FURBLE_HAS_PANEL_UC8253
#include <lgfx/v1/misc/range.hpp>
#include <lgfx/v1/panel/Panel_HasBuffer.hpp>
#endif

namespace Furble {
namespace Display {

#if FURBLE_HAS_PANEL_ST7796
/**
 * Sitronix ST7796S/ST7796U over 4-wire SPI, with the T-LoRa Pager's glass as
 * the default geometry: 222x480 visible in 320x480 memory at column 49,
 * inverted, BGR, mounted column mirrored. A board changes the config, not the
 * class. The MADCTL table replaces Panel_LCD's so that M5GFX's rotation 0 is
 * the vendor's upright portrait.
 */
class PanelST7796: public lgfx::Panel_LCD {
 public:
  static_assert(Panel::INIT_DELAY == CMD_INIT_DELAY, "the facts tables use M5GFX's delay flag");
  PanelST7796(void) {
    const Panel::Geometry &g = Panel::ST7796_PAGER;
    _cfg.memory_width = g.memoryWidth;
    _cfg.memory_height = g.memoryHeight;
    _cfg.panel_width = g.panelWidth;
    _cfg.panel_height = g.panelHeight;
    _cfg.offset_x = g.offsetX;
    _cfg.offset_y = g.offsetY;
    _cfg.invert = Panel::ST7796_PAGER_INVERT;
    _cfg.rgb_order = !Panel::ST7796_PAGER_BGR;
    // Upstream LovyanGFX's read dummy. The Pager wires MISO, but no read path
    // has been run on one, so this value is UNVERIFIED (plans/402).
    _cfg.dummy_read_pixel = 8;
  }

 protected:
  const uint8_t *getInitCommands(uint8_t listno) const override {
    return listno == 0 ? Panel::ST7796_PAGER_INIT : nullptr;
  }

  uint8_t getMadCtl(uint8_t r) const override { return Panel::ST7796_PAGER_MADCTL[r & 7]; }

  void setColorDepth_impl(lgfx::color_depth_t depth) override {
    // COLMOD (9.2.32 p190) offers 16 and 18 bits on the serial interface; a
    // read returns the format the writes use. Upstream LovyanGFX's rule.
    _write_depth =
        ((int)depth & lgfx::color_depth_t::bit_mask) > 16 ? lgfx::rgb888_3Byte : lgfx::rgb565_2Byte;
    _read_depth = _write_depth;
  }
};
#endif  // FURBLE_HAS_PANEL_ST7796

#if FURBLE_HAS_PANEL_RM67162
/**
 * Raydium RM67162 over quad SPI, 240x536 as on the T-Display S3 AMOLED. The
 * transport, the window commands and brightness (51h) are Panel_AMOLED's.
 * Flushes must start and span an even number of columns and rows
 * (Panel::RM67162_ALIGN_X/Y); Panel_AMOLED drops a window with odd columns and
 * does not check rows, so a board wires Panel::alignOutward() into its LVGL
 * invalidate event.
 */
class PanelRM67162: public lgfx::Panel_AMOLED {
 public:
  static_assert(Panel::INIT_DELAY == CMD_INIT_DELAY, "the facts tables use M5GFX's delay flag");
  PanelRM67162(void) {
    const Panel::Geometry &g = Panel::RM67162_TDS3;
    _cfg.memory_width = g.memoryWidth;
    _cfg.memory_height = g.memoryHeight;
    _cfg.panel_width = g.panelWidth;
    _cfg.panel_height = g.panelHeight;
    _cfg.offset_x = g.offsetX;
    _cfg.offset_y = g.offsetY;
    _write_depth = lgfx::color_depth_t::rgb565_2Byte;
    _read_depth = lgfx::color_depth_t::rgb565_2Byte;
    _cfg.dummy_read_pixel = 1;
  }

  const uint8_t *getInitCommands(uint8_t listno) const override {
    return listno == 0 ? Panel::RM67162_INIT : nullptr;
  }

  /**
   * COLMOD with the documented 0111 0 IFPF pattern (RM67162-DS page 90),
   * where Panel_AMOLED writes 55h, 66h or 77h. Unsupported depths keep the
   * current one, as in the base class.
   */
  lgfx::color_depth_t setColorDepth(lgfx::color_depth_t depth) override {
    int bits = 0;
    if (depth == lgfx::rgb565_2Byte) {
      bits = 16;
    } else if (depth == lgfx::rgb666_3Byte) {
      bits = 18;
    } else if (depth == lgfx::rgb888_3Byte) {
      bits = 24;
    }
    const uint8_t colmod = Panel::rm67162Colmod(bits);
    if (colmod == 0) {
      return _write_depth;
    }
    _write_depth = depth;
    startWrite();
    cs_control(false);
    write_cmd(0x3A);
    _bus->writeCommand(colmod, 8);
    _bus->wait();
    cs_control(true);
    endWrite();
    return _write_depth;
  }
};
#endif  // FURBLE_HAS_PANEL_RM67162

#if FURBLE_HAS_PANEL_CO5300_466
/**
 * CHIPONE CO5300 at 466x466, offset 6, as on the Waveshare
 * ESP32-S3-Touch-AMOLED-1.75. M5GFX's Panel_CO5300 hardcodes the T-Watch
 * Ultra's 410x502 and programs its 22..431 column window in the init list, so
 * this is a sibling on Panel_AMOLED rather than a subclass of it.
 *
 * Rotation 0 only. The controller has no row/column exchange (CO5300-DS
 * 7.5.29 p172), and its 180 degree rotation mirrors the whole memory while
 * Panel_AMOLED keeps the offset unmirrored, which this off-centre glass cannot
 * take (Panel::CO5300_ROTATIONS). Every other request, flips included, is
 * driven as rotation 0 and the UI rotates in software. Flushes must start and
 * span an even number of columns and rows.
 */
class PanelCO5300Round466: public lgfx::Panel_AMOLED {
 public:
  static_assert(Panel::INIT_DELAY == CMD_INIT_DELAY, "the facts tables use M5GFX's delay flag");
  PanelCO5300Round466(void) {
    const Panel::Geometry &g = Panel::CO5300_466;
    _cfg.memory_width = g.memoryWidth;
    _cfg.memory_height = g.memoryHeight;
    _cfg.panel_width = g.panelWidth;
    _cfg.panel_height = g.panelHeight;
    _cfg.offset_x = g.offsetX;
    _cfg.offset_y = g.offsetY;
    _write_depth = lgfx::color_depth_t::rgb565_2Byte;
    _read_depth = lgfx::color_depth_t::rgb565_2Byte;
    _cfg.dummy_read_pixel = 1;
  }

  const uint8_t *getInitCommands(uint8_t listno) const override {
    return listno == 0 ? Panel::CO5300_466_INIT : nullptr;
  }

  void setRotation(uint_fast8_t r) override {
    lgfx::Panel_AMOLED::setRotation(
        Panel::constrainRotation(Panel::CO5300_ROTATIONS, static_cast<uint8_t>(r)));
  }
};
#endif  // FURBLE_HAS_PANEL_CO5300_466

#if FURBLE_HAS_PANEL_UC8253
/**
 * UltraChip UC8253 driving the Good Display GDEQ031T10, 240x320 black and
 * white e-paper, over 4-wire SPI with a BUSY_N input. The frame is a 1-bit
 * host buffer (Panel_HasBuffer): drawing dithers into it, and display() sends
 * the changed rows through a partial window (90h, 91h) as OLD (10h) and NEW
 * (13h) data and refreshes (12h) with the OTP waveform.
 *
 * A board with no RST line (the T-Deck Pro) can never leave deep sleep
 * (UC8253-DS page 20: only a hardware reset ends it), so setSleep(true) only
 * powers the panel off there. With a reset line, waking pulses it and restarts
 * the controller in place: the frame buffer is kept, never reallocated.
 */
class PanelUC8253: public lgfx::Panel_HasBuffer {
 public:
  static_assert(Panel::INIT_DELAY == CMD_INIT_DELAY, "the facts tables use M5GFX's delay flag");
  PanelUC8253(void);

  bool init(bool use_reset) override;

  lgfx::color_depth_t setColorDepth(lgfx::color_depth_t depth) override;

  void setInvert(bool invert) override;
  void setSleep(bool flg) override;
  void setPowerSave(bool flg) override;

  void waitDisplay(void) override;
  bool displayBusy(void) override;
  void display(uint_fast16_t x, uint_fast16_t y, uint_fast16_t w, uint_fast16_t h) override;

  void writeFillRectPreclipped(uint_fast16_t x,
                               uint_fast16_t y,
                               uint_fast16_t w,
                               uint_fast16_t h,
                               uint32_t rawcolor) override;
  void writeImage(uint_fast16_t x,
                  uint_fast16_t y,
                  uint_fast16_t w,
                  uint_fast16_t h,
                  lgfx::pixelcopy_t *param,
                  bool use_dma) override;
  void writePixels(lgfx::pixelcopy_t *param, uint32_t len, bool use_dma) override;

  uint32_t readCommand(uint_fast16_t, uint_fast8_t, uint_fast8_t) override { return 0; }
  uint32_t readData(uint_fast8_t, uint_fast8_t) override { return 0; }
  void readRect(uint_fast16_t x,
                uint_fast16_t y,
                uint_fast16_t w,
                uint_fast16_t h,
                void *dst,
                lgfx::pixelcopy_t *param) override;

  /** BUSY_N waits that ran out since init. Each one is also logged. */
  uint32_t busyTimeouts(void) const { return m_BusyTimeouts; }

 protected:
  /** Reset, power on, panel setup: BUSY_N is waited on after each (GDEQ-DS p16). */
  const uint8_t *getInitCommands(uint8_t listno) const override {
    switch (listno) {
      case 0:
        return Panel::UC8253_INIT_RESET;
      case 1:
        return Panel::UC8253_INIT_POWER;
      case 2:
        return Panel::UC8253_INIT_PANEL;
      default:
        return nullptr;
    }
  }

 private:
  /** The gap M5GFX's UC81xx-family driver keeps between refreshes, in ms. */
  static constexpr unsigned long REFRESH_GAP_MS = 320;

  lgfx::range_rect_t m_RangeOld;
  unsigned long m_SendMs = 0;
  uint32_t m_BusyTimeouts = 0;
  bool m_PoweredOn = false;
  bool m_DeepSleep = false;

  size_t _get_buffer_length(void) const override;

  bool waitBusy(uint32_t timeout = Panel::UC8253_BUSY_TIMEOUT_MS);
  void drawPixel(uint_fast16_t x, uint_fast16_t y, uint32_t value);
  bool readPixel(uint_fast16_t x, uint_fast16_t y);
  void updateTransferredRect(uint_fast16_t &xs,
                             uint_fast16_t &ys,
                             uint_fast16_t &xe,
                             uint_fast16_t &ye);
  void execTransfer(uint8_t cmd, const lgfx::range_rect_t &range, bool invert = false);
  void closeTransfer(void);
  void writeCdi(bool newOnly);
  bool powerOn(void);
  bool startController(void);
  void sendFullFrame(void);
  void wake(void);
};
#endif  // FURBLE_HAS_PANEL_UC8253

}  // namespace Display
}  // namespace Furble

#endif  // FURBLE_PANELS_H
