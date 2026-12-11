// The panel controller facts behind include/FurblePanels.h (plans/402).
//
// The panel classes need M5GFX and a bus, so no host build can construct one.
// Every number they program comes from include/FurblePanelFacts.h instead, and
// this test pins those numbers:
//
//   1. each init list decodes to its terminator in M5GFX's encoding, with the
//      command sequence and the parameters the datasheet section or vendor line
//      in the header names;
//   2. the window offset each base class applies at every rotation, against
//      the vendor's own per-rotation offsets;
//   3. the rotations each controller can drive, including the CO5300's missing
//      row/column exchange;
//   4. the flush rounder: every window it produces is aligned in the
//      controller's own coordinates and stays inside the panel.

#include "FurblePanelFacts.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using namespace Furble::Panel;

int g_Failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_Failures;
  }
}

struct Expected {
  uint8_t command;
  std::vector<uint8_t> args;
  int delayMs;  // -1 when the entry carries no delay
};

template <size_t N>
std::vector<InitCommand> decodeAll(const uint8_t (&list)[N], const char *name) {
  std::vector<InitCommand> out;
  size_t offset = 0;
  while (true) {
    InitCommand cmd {};
    const size_t next = decodeInit(list, N, offset, cmd);
    if (next == N) {
      check(offset + 2 == N, name);  // the terminator is the last two bytes
      return out;
    }
    if (next > N) {
      std::fprintf(stderr, "FAIL: %s overruns at offset %zu\n", name, offset);
      ++g_Failures;
      return out;
    }
    out.push_back(cmd);
    offset = next;
  }
}

template <size_t N>
void checkList(const uint8_t (&list)[N], const std::vector<Expected> &expected, const char *name) {
  const auto got = decodeAll(list, name);
  if (got.size() != expected.size()) {
    std::fprintf(stderr, "FAIL: %s has %zu commands, expected %zu\n", name, got.size(),
                 expected.size());
    ++g_Failures;
    return;
  }
  for (size_t i = 0; i < got.size(); ++i) {
    const auto &g = got[i];
    const auto &e = expected[i];
    const bool same = g.command == e.command && g.argCount == e.args.size()
                      && (e.args.empty() || std::memcmp(g.args, e.args.data(), e.args.size()) == 0)
                      && g.hasDelay == (e.delayMs >= 0) && (!g.hasDelay || g.delayMs == e.delayMs);
    if (!same) {
      std::fprintf(stderr, "FAIL: %s entry %zu (command 0x%02X)\n", name, i, e.command);
      ++g_Failures;
    }
  }
}

// The decoder itself: a truncated list is reported, not read past.
void testDecoder() {
  const uint8_t truncated[] = {0x2A, 4, 0x00, 0x01};
  InitCommand cmd {};
  check(decodeInit(truncated, sizeof(truncated), 0, cmd) == sizeof(truncated) + 1,
        "decoder: a truncated argument list overruns");
  const uint8_t delayed[] = {0x11, INIT_DELAY, 120, INIT_END, INIT_END};
  check(decodeInit(delayed, sizeof(delayed), 0, cmd) == 3, "decoder: delay byte consumed");
  check(cmd.hasDelay && cmd.delayMs == 120 && cmd.argCount == 0, "decoder: delay decoded");
  check(decodeInit(delayed, sizeof(delayed), 3, cmd) == sizeof(delayed),
        "decoder: terminator recognised");
}

// ST7796 on the T-LoRa Pager.
void testSt7796() {
  // LGL src/LilyGo_LoRa_Pager.cpp st7796_init_list, with the vendor's 0x80
  // flag as a 120 ms wait and E0/E1 at the datasheet's 14 parameters.
  checkList(
      ST7796_PAGER_INIT,
      {
          {0x01, {},                                                                             120},
          {0x11, {},                                                                             120},
          {0xF0, {0xC3},                                                                         -1 },
          {0xF0, {0xC3},                                                                         -1 },
          {0xF0, {0x96},                                                                         -1 },
          {0x36, {0x48},                                                                         -1 },
          {0x3A, {0x55},                                                                         -1 },
          {0xB4, {0x01},                                                                         -1 },
          {0xB6, {0x80, 0x02, 0x3B},                                                             -1 },
          {0xE8, {0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33},                               -1 },
          {0xC1, {0x06},                                                                         -1 },
          {0xC2, {0xA7},                                                                         -1 },
          {0xC5, {0x18},                                                                         120},
          {0xE0,
           {0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F, 0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B},
           -1                                                                                       },
          {0xE1,
           {0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B, 0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B},
           120                                                                                      },
          {0xF0, {0x3C},                                                                         -1 },
          {0xF0, {0x69},                                                                         120},
          {0x21, {},                                                                             -1 },
          {0x29, {},                                                                             -1 },
  },
      "st7796 init");

  // The window sits centred in the 320 columns, which is why a column mirror
  // does not move it.
  const Geometry &g = ST7796_PAGER;
  check(g.memoryWidth - g.panelWidth == 2 * g.offsetX, "st7796: 222 columns centred in 320");

  // Vendor rotation_config: MADCTL with BGR, width, height, gap x, gap y.
  struct VendorRow {
    uint8_t madctl;
    int32_t width;
    int32_t height;
    int32_t gapX;
    int32_t gapY;
  };
  const VendorRow vendor[4] = {
      {0xE8, 480, 222, 0,  49},
      {0x48, 222, 480, 49, 0 },
      {0x28, 480, 222, 0,  49},
      {0x88, 222, 480, 49, 0 },
  };
  for (int v = 0; v < 4; ++v) {
    // Vendor rotation v is M5GFX rotation (v + 3) & 3 in this class.
    const int r = (v + 3) & 3;
    check((vendor[v].madctl & MAD_BGR) != 0, "st7796: vendor sets BGR on every row");
    check(ST7796_PAGER_BGR, "st7796: class is BGR");
    check(ST7796_PAGER_MADCTL[r] == (vendor[v].madctl & ~MAD_BGR),
          "st7796: MADCTL matches the vendor row");
    const Origin o = lcdOrigin(g, static_cast<uint8_t>(r));
    check(o.width == vendor[v].width && o.height == vendor[v].height,
          "st7796: driven size matches the vendor row");
    check(o.colStart == vendor[v].gapX && o.rowStart == vendor[v].gapY,
          "st7796: window offset matches the vendor gap");
  }

  // M5GFX Panel_LCD::getMadCtl() rows 0 to 7 without the refresh-order bits
  // (MH, ML), from M5GFX 0.2.27 src/lgfx/v1/panel/Panel_LCD.hpp.
  const uint8_t m5gfx[8] = {0x00, 0x60, 0xC0, 0xA0, 0x80, 0x20, 0x40, 0xE0};
  for (int r = 0; r < 8; ++r) {
    check(ST7796_PAGER_MADCTL[r] == (m5gfx[r] ^ MAD_MX), "st7796: M5GFX sequence with MX inverted");
    const bool swapped = (ST7796_PAGER_MADCTL[r] & MAD_MV) != 0;
    check(swapped == ((r & 1) != 0), "st7796: odd rotations are the exchanged ones");
  }
  check(ST7796_WRITE_HZ_DATASHEET <= 1000000000u / 66u,
        "st7796: TSCYCW 66 ns bounds the write clock");
}

// Round-trip every window on a grid through the rounder and check it against
// the controller's own coordinates at every supported rotation.
void checkRounder(const Geometry &g,
                  bool amoled,
                  uint8_t rotations,
                  int32_t xStep,
                  int32_t yStep,
                  const char *name) {
  for (uint8_t r = 0; r < 4; ++r) {
    if (!((rotations >> r) & 1)) {
      continue;
    }
    const Origin o = amoled ? amoledOrigin(g, r) : lcdOrigin(g, r);
    check(o.width % xStep == 0 && o.height % yStep == 0, name);
    check(o.colStart % xStep == 0 && o.rowStart % yStep == 0, name);
    check(o.colStart + o.width <= (r & 1 ? g.memoryHeight : g.memoryWidth), name);
    check(o.rowStart + o.height <= (r & 1 ? g.memoryWidth : g.memoryHeight), name);
    for (int32_t x1 = 0; x1 < o.width; x1 += 7) {
      for (int32_t w = 1; x1 + w <= o.width; w += 13) {
        for (int32_t y1 = 0; y1 < o.height; y1 += 11) {
          const int32_t h = 1 + (y1 % 5);
          if (y1 + h > o.height) {
            continue;
          }
          const Window in = {x1, y1, x1 + w - 1, y1 + h - 1};
          const Window out = alignOutward(in, xStep, yStep);
          const bool covers =
              out.x1 <= in.x1 && out.y1 <= in.y1 && out.x2 >= in.x2 && out.y2 >= in.y2;
          const bool inside = out.x1 >= 0 && out.y1 >= 0 && out.x2 < o.width && out.y2 < o.height;
          if (!covers || !inside || !controllerAligned(o, out, xStep, yStep)) {
            std::fprintf(stderr, "FAIL: %s rotation %u window %d,%d..%d,%d\n", name, r, in.x1,
                         in.y1, in.x2, in.y2);
            ++g_Failures;
            return;
          }
        }
      }
    }
  }
}

void testRm67162() {
  checkList(RM67162_INIT,
            {
                {0xFE, {0x00}, -1 },
                {0x11, {},     120},
                {0x3A, {0x75}, -1 },
                {0x51, {0x00}, -1 },
                {0x29, {},     120},
                {0x51, {0xD0}, -1 },
  },
            "rm67162 init");
  // COLMOD is 0, 111, 0, then IFPF[2:0] (RM67162-DS page 90): 101 is 16 bits.
  check(RM67162_INIT[8] == rm67162Colmod(16), "rm67162: init COLMOD is the 16 bpp pattern");
  check(rm67162Colmod(16) == 0x75 && rm67162Colmod(18) == 0x76 && rm67162Colmod(24) == 0x77,
        "rm67162: COLMOD 16, 18 and 24 bpp");
  check(rm67162Colmod(8) == 0 && rm67162Colmod(12) == 0, "rm67162: no COLMOD for other widths");
  for (int bits : {16, 18, 24}) {
    check((rm67162Colmod(bits) & 0xF8) == 0x70, "rm67162: the fixed 0111 0 bits");
  }
  check(RM67162_ROTATIONS == ROTATIONS_ALL, "rm67162: MV present, four rotations");
  checkRounder(RM67162_TDS3, true, RM67162_ROTATIONS, RM67162_ALIGN_X, RM67162_ALIGN_Y,
               "rm67162 rounder");
  check(RM67162_WRITE_HZ_DATASHEET <= 1000000000u / 20u, "rm67162: TSCYC 20 ns bounds the clock");
}

void testCo5300() {
  checkList(CO5300_466_INIT,
            {
                {0x11, {},     120},
                {0xFE, {0x00}, -1 },
                {0xC4, {0x80}, -1 },
                {0x3A, {0x55}, -1 },
                {0x53, {0x20}, -1 },
                {0x63, {0xFF}, -1 },
                {0x29, {},     -1 },
                {0x51, {0xD0}, -1 },
                {0x58, {0x00}, 10 },
  },
            "co5300-466 init");
  // No window is programmed in the init list: the T-Watch Ultra's 22..431
  // columns must not leak into a 466-wide panel.
  for (const auto &c : decodeAll(CO5300_466_INIT, "co5300-466 init")) {
    check(c.command != 0x2A && c.command != 0x2B, "co5300-466: no CASET/RASET in init");
  }

  const Geometry &g = CO5300_466;
  check(g.offsetX + g.panelWidth <= g.memoryWidth, "co5300-466: window inside 480 sources");
  check(g.offsetX % CO5300_ALIGN_X == 0, "co5300-466: offset keeps CASET even");

  // Rotation 0 only: no MV (CO5300-DS 7.5.29 p172), and rotation 2 would need
  // a mirrored offset Panel_AMOLED does not apply. Every request, flips
  // included, is driven as 0.
  for (uint8_t r = 0; r < 8; ++r) {
    check(constrainRotation(CO5300_ROTATIONS, r) == 0, "co5300-466: every rotation drives as 0");
  }
  // What rotation 2 would need, for the bench that enables it: MY and MX
  // mirror the 480x480 memory, so the window starts at 8 and 14, while
  // Panel_AMOLED keeps 6 and 0.
  const Origin mirrored = lcdOrigin(g, 2);
  check(mirrored.colStart == CO5300_466_MIRROR_COL && mirrored.rowStart == CO5300_466_MIRROR_ROW,
        "co5300-466: mirrored window start");
  check(CO5300_466_MIRROR_COL == 8 && CO5300_466_MIRROR_ROW == 14, "co5300-466: 8 and 14");
  const Origin kept = amoledOrigin(g, 2);
  check(kept.colStart != mirrored.colStart && kept.rowStart != mirrored.rowStart,
        "co5300-466: the base class offset is wrong at rotation 2");

  for (uint8_t r = 0; r < 8; ++r) {
    check(constrainRotation(ROTATIONS_ALL, r) == r, "constrainRotation keeps a supported rotation");
  }
  // A class with 0 and 2 and flips: odd requests fall back on the same axis.
  const uint8_t evenFlips = 0x05 | ROTATION_FLIPS;
  const uint8_t evenExpected[8] = {0, 0, 2, 2, 4, 4, 6, 6};
  for (uint8_t r = 0; r < 8; ++r) {
    check(constrainRotation(evenFlips, r) == evenExpected[r], "constrainRotation: odd falls back");
  }
  // Without the flip bit a flipped request loses the flip.
  check(constrainRotation(0x0F, 6) == 2, "constrainRotation: unsupported flip dropped");
  checkRounder(g, true, CO5300_ROTATIONS, CO5300_ALIGN_X, CO5300_ALIGN_Y, "co5300-466 rounder");
  check(CO5300_WRITE_HZ_DATASHEET == 50000000u, "co5300: note 3 caps quad SPI at 50 MHz");
}

// One pixel through Panel_HasBuffer::_rotate_pos(x, y), M5GFX 0.2.27
// src/lgfx/v1/panel/Panel_HasBuffer.cpp, as an independent reference.
void rotatePoint(uint8_t r, int32_t w, int32_t h, int32_t &x, int32_t &y) {
  if (r == 0) {
    return;
  }
  if (r & 1) {
    const int32_t t = x;
    x = y;
    y = t;
  }
  const uint32_t rb = 1u << r;
  if (rb & 0xC6u) {
    x = w - 1 - x;
  }
  if (rb & 0x9Cu) {
    y = h - 1 - y;
  }
}

void testUc8253Windows() {
  const Geometry &g = UC8253_GDEQ031T10;
  const int32_t lastBank = (g.panelWidth - 1) >> 3;
  check(lastBank == 0x1D, "uc8253: 240 columns are banks 00h to 1Dh");

  // Every rotation: a logical window maps to a native one whose corners are
  // the per-pixel map of the logical corners, and the full logical screen
  // maps to the full native panel, never past bank 1Dh or row 319.
  for (uint8_t r = 0; r < 8; ++r) {
    const bool swap = (r & 1) != 0;
    const int32_t lw = swap ? g.panelHeight : g.panelWidth;
    const int32_t lh = swap ? g.panelWidth : g.panelHeight;
    const Window full = rotateToNative(r, g.panelWidth, g.panelHeight, {0, 0, lw - 1, lh - 1});
    check(
        full.x1 == 0 && full.y1 == 0 && full.x2 == g.panelWidth - 1 && full.y2 == g.panelHeight - 1,
        "uc8253: full logical screen is the full native panel");
    for (int32_t x = 0; x < lw; x += 37) {
      for (int32_t y = 0; y < lh; y += 29) {
        const int32_t x2 = std::min(lw - 1, x + 23);
        const int32_t y2 = std::min(lh - 1, y + 11);
        const Window n = rotateToNative(r, g.panelWidth, g.panelHeight, {x, y, x2, y2});
        int32_t ax = x, ay = y, bx = x2, by = y2;
        rotatePoint(r, g.panelWidth, g.panelHeight, ax, ay);
        rotatePoint(r, g.panelWidth, g.panelHeight, bx, by);
        const bool corners = n.x1 == std::min(ax, bx) && n.x2 == std::max(ax, bx)
                             && n.y1 == std::min(ay, by) && n.y2 == std::max(ay, by);
        const bool inside = n.x1 >= 0 && n.y1 >= 0 && n.x2 < g.panelWidth && n.y2 < g.panelHeight;
        if (!corners || !inside) {
          std::fprintf(stderr, "FAIL: uc8253 rotation %u window %d,%d..%d,%d\n", r, x, y, x2, y2);
          ++g_Failures;
        }
        const PtlWindow p = ptlWindow(n.x1, n.y1, n.x2, n.y2, g.panelWidth, g.panelHeight);
        check((p.xe >> 3) <= 0x1D && p.ye <= 0x1DF && p.ye < g.panelHeight,
              "uc8253: rotated window inside the PTL ranges");
      }
    }
  }

  // PTL needs HRED > HRST and VRED > VRST (page 37), checked as bank and row
  // numbers, and the window must cover what was asked for and stay inside.
  auto valid = [&](const PtlWindow &p, int32_t l, int32_t t, int32_t rr, int32_t b) {
    return (p.xe >> 3) > (p.xs >> 3) && p.ye > p.ys && (p.xs & 7) == 0 && (p.xe & 7) == 7
           && p.xs <= l && p.xe >= rr && p.ys <= t && p.ye >= b && p.xs >= 0 && p.ys >= 0
           && p.xe < g.panelWidth && p.ye < g.panelHeight;
  };
  // One bank, one row, at the start, in the middle and at the far edges.
  struct Case {
    int32_t l, t, r, b;
  };
  const Case cases[] = {
      {0,   0,   0,   0  },
      {3,   5,   6,   5  },
      {100, 200, 103, 200},
      {239, 319, 239, 319},
      {232, 0,   239, 0  },
      {0,   319, 7,   319},
      {8,   10,  15,  40 },
      {0,   0,   239, 319},
  };
  for (const Case &c : cases) {
    const PtlWindow p = ptlWindow(c.l, c.t, c.r, c.b, g.panelWidth, g.panelHeight);
    if (!valid(p, c.l, c.t, c.r, c.b)) {
      std::fprintf(stderr, "FAIL: uc8253 PTL window for %d,%d..%d,%d\n", c.l, c.t, c.r, c.b);
      ++g_Failures;
    }
  }
  // Exhaustive over single banks and single rows.
  for (int32_t bank = 0; bank <= lastBank; ++bank) {
    for (int32_t row = 0; row < g.panelHeight; ++row) {
      const PtlWindow p =
          ptlWindow(bank << 3, row, (bank << 3) + 7, row, g.panelWidth, g.panelHeight);
      if (!valid(p, bank << 3, row, (bank << 3) + 7, row)) {
        std::fprintf(stderr, "FAIL: uc8253 PTL bank %d row %d\n", bank, row);
        ++g_Failures;
        return;
      }
    }
  }
  // A window already two banks and two rows wide is left alone.
  const PtlWindow keep = ptlWindow(16, 30, 31, 31, g.panelWidth, g.panelHeight);
  check(keep.xs == 16 && keep.xe == 31 && keep.ys == 30 && keep.ye == 31,
        "uc8253: a valid window is unchanged");

  // The seven PTL bytes for the far corner, page 37.
  const PtlBytes bytes = ptlBytes(ptlWindow(239, 319, 239, 319, g.panelWidth, g.panelHeight));
  const uint8_t expected[7] = {0xE0, 0xEF, 0x01, 0x3E, 0x01, 0x3F, 0x01};
  check(std::memcmp(bytes.b, expected, sizeof(expected)) == 0, "uc8253: PTL bytes at the corner");
}

void testUc8253() {
  // The module flow (GDEQ-DS p16): reset, power on, then panel setup, with a
  // BUSY_N wait after each list.
  checkList(UC8253_INIT_RESET,
            {
                {0x00, {0x1E, 0x0D}, 1},
  },
            "uc8253 reset");
  checkList(UC8253_INIT_POWER,
            {
                {0x04, {}, -1},
  },
            "uc8253 power");
  checkList(UC8253_INIT_PANEL,
            {
                {0x00, {0x1F, 0x0D},       -1},
                {0x61, {0xF0, 0x01, 0x40}, -1},
                {0x50, {0xD7},             -1},
  },
            "uc8253 panel");

  // CDI for each driver state (pages 29 and 30): the normal value after any
  // power on, the power-down value only while powering down.
  check(uc8253Cdi(false, false) == 0xD7 && uc8253Cdi(false, true) == 0xC7,
        "uc8253: CDI normal and inverted");
  check(uc8253Cdi(true, false) == 0xF7 && uc8253Cdi(true, true) == 0xE7,
        "uc8253: CDI power down, normal and inverted");
  check(UC8253_INIT_PANEL[sizeof(UC8253_INIT_PANEL) - 3] == uc8253Cdi(false, false),
        "uc8253: init leaves the normal CDI");
  check(UC8253_RESET_SETTLE_MS > 1 && UC8253_RESET_LOW_MS * 1000 >= 50,
        "uc8253: reset pulse 50 us low, more than 1 ms settle");

  // PSR bits, UC8253-DS page 14: RES1 RES0 REG KW/R UD SHL SHD_N RST_N.
  check((UC8253_PSR_KW & 0x10) != 0, "uc8253: KW mode, so DTM1 is OLD and DTM2 is NEW");
  check((UC8253_PSR_KW & 0x20) == 0, "uc8253: LUT from OTP");
  check((UC8253_PSR_KW & 0x01) != 0, "uc8253: no soft reset in the working PSR");
  check((UC8253_PSR_SOFT_RESET ^ UC8253_PSR_KW) == 0x01, "uc8253: soft reset clears RST_N only");

  // TRES and PTL encodings.
  check(
      tresHorizontal(240) == 0xF0 && tresVerticalHigh(320) == 0x01 && tresVerticalLow(320) == 0x40,
      "uc8253: TRES 240x320");
  for (int32_t x = 0; x < 240; ++x) {
    check((ptlStart(x) & 0x07) == 0, "uc8253: HRST low bits are 000");
    check((ptlEnd(x) & 0x07) == 0x07, "uc8253: HRED low bits are 111");
    check((ptlEnd(x) & 0xF8) == (ptlStart(x) & 0xF8), "uc8253: same bank");
  }
  // CDI: only DDX moves between the four values (page 29).
  check((UC8253_CDI_NORMAL & 0xCF) == (UC8253_CDI_INVERT & 0xCF), "uc8253: CDI invert is DDX only");
  check((UC8253_CDI_NEW_ONLY & 0x20) != 0 && (UC8253_CDI_NORMAL & 0x20) == 0,
        "uc8253: DDX[1] drops the OLD data");

  checkRounder(UC8253_GDEQ031T10, false, UC8253_ROTATIONS, UC8253_ALIGN_X, UC8253_ALIGN_Y,
               "uc8253 rounder");
  check(UC8253_BUSY_TIMEOUT_MS > UC8253_FULL_REFRESH_MS,
        "uc8253: busy bound exceeds a full refresh");
  check(UC8253_WRITE_HZ_DATASHEET <= 1000000000u / 100u,
        "uc8253: 4-SPI TSCYCW 100 ns bounds the clock");
}

void testOrigins() {
  // Panel_AMOLED never mirrors the offset; Panel_LCD mirrors it inside memory.
  const Geometry skew = {320, 480, 200, 400, 10, 30};
  const Origin a1 = amoledOrigin(skew, 1);
  check(a1.width == 400 && a1.height == 200 && a1.colStart == 30 && a1.rowStart == 10,
        "amoled origin swaps size and offset");
  const Origin l2 = lcdOrigin(skew, 2);
  check(l2.colStart == 320 - (200 + 10) && l2.rowStart == 480 - (400 + 30),
        "lcd origin mirrors both axes at rotation 2");
  const Origin l1 = lcdOrigin(skew, 1);
  check(l1.colStart == 30 && l1.rowStart == 320 - (200 + 10), "lcd origin at rotation 1");
}

}  // namespace

int main() {
  testDecoder();
  testOrigins();
  testSt7796();
  testRm67162();
  testCo5300();
  testUc8253();
  testUc8253Windows();
  if (g_Failures != 0) {
    std::fprintf(stderr, "panel-facts: %d failure(s)\n", g_Failures);
    return EXIT_FAILURE;
  }
  std::printf("panel-facts: PASS\n");
  return EXIT_SUCCESS;
}
