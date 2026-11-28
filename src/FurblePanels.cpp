#include "FurblePanels.h"

#include "FurbleBoardCaps.h"

/*
 * The UC8253 e-paper class. The header-only panel classes need no source; this
 * file is the one translation unit that holds the e-paper driver, and it is
 * empty in every image whose board selects no UC8253.
 *
 * The structure follows M5GFX 0.2.27's Panel_GDEW0154M09.cpp (Lovyan GFX,
 * FreeBSD licence, author lovyan03, contributors ciniml, mongonta0716 and
 * tobozo): a 1-bit host buffer, Bayer dithering on write, and a refresh that
 * sends the changed rows as OLD and NEW data through a partial window. That
 * driver's controller (JD79653A on the CoreInk) shares the UC81xx command set
 * the UC8253 uses. What differs, and why, is in plans/402-panel-classes.md:
 * the init list comes from the UC8253 and GDEQ031T10 documents, the partial
 * window end byte carries the 111 the PTL table requires, the busy wait is
 * bounded by the panel's refresh time rather than one second, no line buffer
 * lives on the stack, and a panel without a reset line is never put into deep
 * sleep.
 */

#include <type_traits>

// The header-only classes have no object code until a board builds a device
// from one. These checks cost nothing in an image and make the compile-only
// check prove each class is complete, not just that its header parses.
#if FURBLE_HAS_PANEL_ST7796
static_assert(!std::is_abstract<Furble::Display::PanelST7796>::value, "ST7796 class is complete");
#endif
#if FURBLE_HAS_PANEL_RM67162
static_assert(!std::is_abstract<Furble::Display::PanelRM67162>::value, "RM67162 class is complete");
#endif
#if FURBLE_HAS_PANEL_CO5300_466
static_assert(!std::is_abstract<Furble::Display::PanelCO5300Round466>::value,
              "CO5300 466 class is complete");
#endif

#if FURBLE_HAS_PANEL_UC8253

#include <algorithm>
#include <lgfx/v1/Bus.hpp>
#include <lgfx/v1/misc/colortype.hpp>
#include <lgfx/v1/misc/pixelcopy.hpp>
#include <lgfx/v1/platforms/common.hpp>

namespace Furble {
namespace Display {

namespace {

// 4x4 ordered dither thresholds, M5GFX Panel_GDEW0154M09.cpp `Bayer`.
constexpr uint8_t BAYER[16] = {8,  200, 40, 232, 72,  136, 104, 168,
                               56, 248, 24, 216, 120, 184, 88,  152};

// UC8253 commands (UC8253-DS command table, pages 8 to 11).
constexpr uint8_t CMD_POF = 0x02;   // power off, page 18
constexpr uint8_t CMD_PON = 0x04;   // power on, page 19
constexpr uint8_t CMD_DSLP = 0x07;  // deep sleep, page 20
constexpr uint8_t DSLP_CHECK = 0xA5;
constexpr uint8_t CMD_DTM1 = 0x10;  // OLD data in KW mode, page 20
constexpr uint8_t CMD_DRF = 0x12;   // display refresh, page 20
constexpr uint8_t CMD_DTM2 = 0x13;  // NEW data in KW mode, page 21
constexpr uint8_t CMD_CDI = 0x50;   // VCOM and data interval, page 29
constexpr uint8_t CMD_PTL = 0x90;   // partial window, page 37
constexpr uint8_t CMD_PTIN = 0x91;  // partial in, page 37
constexpr uint8_t PTL_SCAN_ALL = 0x01;

// A quality refresh flashes the inverted image first (M5GFX's epd_quality).
constexpr uint32_t QUALITY_SETTLE_MS = 300;

constexpr size_t PIXEL_CHUNK = 16;

uint32_t luminance(const lgfx::swap565_t &c) {
  return (c.R8() + (c.G8() << 1) + c.B8()) >> 2;
}

size_t stride(int32_t width) {
  return static_cast<size_t>(((width + 7) & ~7) >> 3);
}

void clearRange(lgfx::range_rect_t &r) {
  r.top = INT16_MAX;
  r.left = INT16_MAX;
  r.right = 0;
  r.bottom = 0;
}

}  // namespace

PanelUC8253::PanelUC8253(void) {
  const Panel::Geometry &g = Panel::UC8253_GDEQ031T10;
  _cfg.memory_width = g.memoryWidth;
  _cfg.memory_height = g.memoryHeight;
  _cfg.panel_width = g.panelWidth;
  _cfg.panel_height = g.panelHeight;
  _cfg.offset_x = g.offsetX;
  _cfg.offset_y = g.offsetY;
  _cfg.dummy_read_bits = 0;
  _epd_mode = lgfx::epd_mode_t::epd_quality;
  clearRange(m_RangeOld);
}

lgfx::color_depth_t PanelUC8253::setColorDepth(lgfx::color_depth_t) {
  _write_depth = lgfx::color_depth_t::rgb565_2Byte;
  _read_depth = lgfx::color_depth_t::rgb565_2Byte;
  return lgfx::color_depth_t::rgb565_2Byte;
}

size_t PanelUC8253::_get_buffer_length(void) const {
  return stride(_cfg.panel_width) * static_cast<size_t>(_cfg.panel_height);
}

bool PanelUC8253::init(bool use_reset) {
  if (_cfg.pin_busy >= 0) {
    lgfx::pinMode(_cfg.pin_busy, lgfx::pin_mode_t::input);
  }
  if (!lgfx::Panel_HasBuffer::init(use_reset)) {
    return false;
  }
  if (!waitBusy()) {
    return false;
  }

  startWrite(true);
  for (uint8_t i = 0; auto cmds = getInitCommands(i); i++) {
    command_list(cmds);
  }
  m_PoweredOn = true;

  setInvert(_invert);
  setRotation(_rotation);

  m_RangeOld.top = 0;
  m_RangeOld.left = 0;
  m_RangeOld.right = _cfg.panel_width - 1;
  m_RangeOld.bottom = _cfg.panel_height - 1;
  execTransfer(CMD_DTM2, m_RangeOld);
  closeTransfer();
  _range_mod = m_RangeOld;

  endWrite();
  return true;
}

void PanelUC8253::waitDisplay(void) {
  (void)waitBusy();
}

bool PanelUC8253::displayBusy(void) {
  // BUSY_N is low while the controller works (UC8253-DS page 6).
  return _cfg.pin_busy >= 0 && !lgfx::gpio_in(_cfg.pin_busy);
}

bool PanelUC8253::waitBusy(uint32_t timeout) {
  if (_cfg.pin_busy < 0) {
    return true;
  }
  const uint32_t start = lgfx::millis();
  while (!lgfx::gpio_in(_cfg.pin_busy)) {
    if (lgfx::millis() - start > timeout) {
      return false;
    }
    lgfx::delay(1);
  }
  return true;
}

void PanelUC8253::writeCdi(bool newOnly) {
  const bool inverted = _invert ^ _cfg.invert;
  uint8_t cdi;
  if (newOnly) {
    cdi = inverted ? Panel::UC8253_CDI_NEW_ONLY_INVERT : Panel::UC8253_CDI_NEW_ONLY;
  } else {
    cdi = inverted ? Panel::UC8253_CDI_INVERT : Panel::UC8253_CDI_NORMAL;
  }
  _bus->writeCommand(CMD_CDI, 8);
  _bus->writeData(cdi, 8);
}

void PanelUC8253::display(uint_fast16_t x, uint_fast16_t y, uint_fast16_t w, uint_fast16_t h) {
  if (0 < w && 0 < h) {
    _range_mod.left = std::min<int_fast16_t>(_range_mod.left, x);
    _range_mod.right = std::max<int_fast16_t>(_range_mod.right, x + w - 1);
    _range_mod.top = std::min<int_fast16_t>(_range_mod.top, y);
    _range_mod.bottom = std::max<int_fast16_t>(_range_mod.bottom, y + h - 1);
  }
  if (_range_mod.empty()) {
    return;
  }
  if (!m_PoweredOn) {
    (void)waitBusy();
    _bus->writeCommand(CMD_PON, 8);
    m_PoweredOn = true;
  }
  closeTransfer();
  m_RangeOld = _range_mod;
  while (lgfx::millis() - m_SendMs < REFRESH_GAP_MS) {
    lgfx::delay(1);
  }
  if (getEpdMode() == lgfx::epd_mode_t::epd_quality) {
    execTransfer(CMD_DTM2, _range_mod, true);
    (void)waitBusy();
    _bus->writeCommand(CMD_DRF, 8);
    const auto sent = lgfx::millis();
    lgfx::delay(QUALITY_SETTLE_MS);
    while (lgfx::millis() - sent < REFRESH_GAP_MS) {
      lgfx::delay(1);
    }
    execTransfer(CMD_DTM1, _range_mod, true);
  }
  execTransfer(CMD_DTM2, _range_mod);
  clearRange(_range_mod);

  (void)waitBusy();
  _bus->writeCommand(CMD_DRF, 8);
  m_SendMs = lgfx::millis();
}

void PanelUC8253::setInvert(bool invert) {
  startWrite();
  _invert = invert;
  (void)waitBusy();
  writeCdi(false);
  endWrite();
}

void PanelUC8253::setSleep(bool flg) {
  if (flg) {
    startWrite();
    writeCdi(true);
    (void)waitBusy();
    _bus->writeCommand(CMD_POF, 8);
    m_PoweredOn = false;
    // Deep sleep ends only on a hardware reset (UC8253-DS page 20). Without a
    // reset line the panel would stay unreachable until its supply is cut.
    if (_cfg.pin_rst >= 0) {
      (void)waitBusy();
      _bus->writeCommand(CMD_DSLP, 8);
      _bus->writeData(DSLP_CHECK, 8);
    }
    endWrite();
  } else if (_cfg.pin_rst >= 0) {
    init(true);
  } else {
    setPowerSave(false);
  }
}

void PanelUC8253::setPowerSave(bool flg) {
  startWrite();
  writeCdi(flg);
  (void)waitBusy();
  _bus->writeCommand(flg ? CMD_POF : CMD_PON, 8);
  m_PoweredOn = !flg;
  endWrite();
}

void PanelUC8253::writeFillRectPreclipped(uint_fast16_t x,
                                          uint_fast16_t y,
                                          uint_fast16_t w,
                                          uint_fast16_t h,
                                          uint32_t rawcolor) {
  uint_fast16_t xs = x;
  uint_fast16_t xe = x + w - 1;
  uint_fast16_t ys = y;
  uint_fast16_t ye = y + h - 1;
  _xs = xs;
  _ys = ys;
  _xe = xe;
  _ye = ye;
  updateTransferredRect(xs, ys, xe, ye);

  lgfx::swap565_t color;
  color.raw = rawcolor;
  const uint32_t value = luminance(color);
  const size_t line = stride(_cfg.panel_width) << 3;

  for (uint_fast16_t row = ys; row <= ye; ++row) {
    const uint8_t *threshold = &BAYER[(row & 3) << 2];
    size_t idx = line * row + xs;
    for (uint_fast16_t col = xs; col <= xe; ++col, ++idx) {
      if (256 <= value + threshold[col & 3]) {
        _buf[idx >> 3] |= 0x80 >> (idx & 7);
      } else {
        _buf[idx >> 3] &= ~(0x80 >> (idx & 7));
      }
    }
  }
}

void PanelUC8253::writeImage(uint_fast16_t x,
                             uint_fast16_t y,
                             uint_fast16_t w,
                             uint_fast16_t h,
                             lgfx::pixelcopy_t *param,
                             bool) {
  uint_fast16_t xs = x;
  uint_fast16_t xe = x + w - 1;
  uint_fast16_t ys = y;
  uint_fast16_t ye = y + h - 1;
  updateTransferredRect(xs, ys, xe, ye);

  // Copy one source row at a time through PIXEL_CHUNK pixels, so no frame
  // sized or row sized buffer is ever on the caller's stack.
  lgfx::swap565_t colors[PIXEL_CHUNK];
  const auto sx = param->src_x32;
  for (uint_fast16_t row = 0; row < h; ++row) {
    uint32_t done = 0;
    while (done < w) {
      const uint32_t count = std::min<uint32_t>(PIXEL_CHUNK, w - done);
      // fp_copy writes dst[index .. last); a zero-based window keeps the
      // chunk in bounds, and src_x32 carries the source position across calls.
      uint32_t pos = 0;
      while (pos < count) {
        const uint32_t next = param->fp_copy(colors, pos, count, param);
        for (uint32_t i = pos; i < next; ++i) {
          drawPixel(x + done + i, y + row, luminance(colors[i]));
        }
        if (next == count) {
          break;
        }
        pos = param->fp_skip(next, count, param);
      }
      done += count;
    }
    param->src_x32 = sx;
    param->src_y++;
  }
}

void PanelUC8253::writePixels(lgfx::pixelcopy_t *param, uint32_t length, bool) {
  {
    uint_fast16_t xs = _xs;
    uint_fast16_t xe = _xe;
    uint_fast16_t ys = _ys;
    uint_fast16_t ye = _ye;
    updateTransferredRect(xs, ys, xe, ye);
  }
  const uint_fast16_t xs = _xs;
  const uint_fast16_t ys = _ys;
  const uint_fast16_t xe = _xe;
  const uint_fast16_t ye = _ye;
  uint_fast16_t xpos = _xpos;
  uint_fast16_t ypos = _ypos;

  lgfx::swap565_t colors[PIXEL_CHUNK];
  size_t pos = PIXEL_CHUNK;
  while (length) {
    if (pos == PIXEL_CHUNK) {
      param->fp_copy(colors, 0, std::min<uint32_t>(length, PIXEL_CHUNK), param);
      pos = 0;
    }
    drawPixel(xpos, ypos, luminance(colors[pos++]));
    if (++xpos > xe) {
      xpos = xs;
      if (++ypos > ye) {
        ypos = ys;
      }
    }
    --length;
  }
  _xpos = xpos;
  _ypos = ypos;
}

void PanelUC8253::readRect(uint_fast16_t x,
                           uint_fast16_t y,
                           uint_fast16_t w,
                           uint_fast16_t h,
                           void *dst,
                           lgfx::pixelcopy_t *param) {
  // The chunk is the copy source only for this call; the caller's pointer is
  // put back before returning so `param` never outlives the stack buffer.
  lgfx::swap565_t colors[PIXEL_CHUNK];
  const void *const source = param->src_data;
  param->src_data = colors;
  uint32_t written = 0;
  for (uint_fast16_t row = 0; row < h; ++row) {
    uint32_t done = 0;
    while (done < w) {
      const uint32_t count = std::min<uint32_t>(PIXEL_CHUNK, w - done);
      for (uint32_t i = 0; i < count; ++i) {
        colors[i].raw = readPixel(x + done + i, y + row) ? 0xFFFF : 0;
      }
      param->src_x32 = 0;
      written = param->fp_copy(dst, written, written + count, param);
      done += count;
    }
  }
  param->src_data = source;
}

void PanelUC8253::drawPixel(uint_fast16_t x, uint_fast16_t y, uint32_t value) {
  _rotate_pos(x, y);
  const size_t idx = (stride(_cfg.panel_width) << 3) * y + x;
  if (256 <= value + BAYER[(x & 3) | (y & 3) << 2]) {
    _buf[idx >> 3] |= 0x80 >> (idx & 7);
  } else {
    _buf[idx >> 3] &= ~(0x80 >> (idx & 7));
  }
}

bool PanelUC8253::readPixel(uint_fast16_t x, uint_fast16_t y) {
  _rotate_pos(x, y);
  const size_t idx = (stride(_cfg.panel_width) << 3) * y + x;
  return (_buf[idx >> 3] & (0x80 >> (idx & 7))) != 0;
}

void PanelUC8253::execTransfer(uint8_t cmd, const lgfx::range_rect_t &range, bool invert) {
  const int32_t xs = range.left & ~7;
  const int32_t xe = range.right & ~7;

  (void)waitBusy();

  // PTIN then PTL (UC8253-DS page 37): banks of eight columns, the end byte
  // with its low three bits set, then the rows and PT_SCAN.
  _bus->writeCommand(CMD_PTIN, 8);
  _bus->writeCommand(CMD_PTL, 8);
  _bus->writeData(Panel::ptlStart(xs), 8);
  _bus->writeData(Panel::ptlEnd(xe), 8);
  _bus->writeData((range.top >> 8) & 0x01, 8);
  _bus->writeData(range.top & 0xFF, 8);
  _bus->writeData((range.bottom >> 8) & 0x01, 8);
  _bus->writeData(range.bottom & 0xFF, 8);
  _bus->writeData(PTL_SCAN_ALL, 8);

  (void)waitBusy();

  _bus->writeCommand(cmd, 8);
  const int32_t bytes = ((xe - xs) >> 3) + 1;
  const size_t add = stride(_cfg.panel_width);
  const uint8_t *row = &_buf[(xs >> 3) + add * range.top];
  for (int32_t line = range.top; line <= range.bottom; ++line, row += add) {
    if (invert) {
      for (int32_t i = 0; i < bytes; ++i) {
        _bus->writeData(static_cast<uint8_t>(~row[i]), 8);
      }
    } else {
      _bus->writeBytes(row, bytes, true, true);
    }
  }
}

void PanelUC8253::closeTransfer(void) {
  if (m_RangeOld.empty()) {
    return;
  }
  while (lgfx::millis() - m_SendMs < REFRESH_GAP_MS) {
    lgfx::delay(1);
  }
  execTransfer(CMD_DTM1, m_RangeOld);
  clearRange(m_RangeOld);
  _bus->wait();
}

void PanelUC8253::updateTransferredRect(uint_fast16_t &xs,
                                        uint_fast16_t &ys,
                                        uint_fast16_t &xe,
                                        uint_fast16_t &ye) {
  _rotate_pos(xs, ys, xe, ye);

  const int32_t x1 = xs & ~7;
  const int32_t x2 = (xe & ~7) + 7;

  if (m_RangeOld.horizon.intersectsWith(x1, x2) && m_RangeOld.vertical.intersectsWith(ys, ye)) {
    closeTransfer();
  }
  _range_mod.top = std::min<int32_t>(ys, _range_mod.top);
  _range_mod.left = std::min<int32_t>(x1, _range_mod.left);
  _range_mod.right = std::max<int32_t>(x2, _range_mod.right);
  _range_mod.bottom = std::max<int32_t>(ye, _range_mod.bottom);
}

}  // namespace Display
}  // namespace Furble

#endif  // FURBLE_HAS_PANEL_UC8253
