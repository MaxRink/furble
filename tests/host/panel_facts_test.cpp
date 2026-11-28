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
                      && std::memcmp(g.args, e.args.data(), e.args.size()) == 0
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
                {0x3A, {0x55}, -1 },
                {0x51, {0x00}, -1 },
                {0x29, {},     120},
                {0x51, {0xD0}, -1 },
  },
            "rm67162 init");
  // COLMOD IFPF[2:0] = 101 is 16 bits per pixel (RM67162-DS page 90).
  check((RM67162_INIT[8] & 0x07) == 0x05, "rm67162: COLMOD IFPF is 16 bpp");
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

  // MADCTL has MY and MX only (CO5300-DS 7.5.29 p172).
  const uint8_t expected[8] = {0, 0, 2, 2, 4, 4, 6, 6};
  for (uint8_t r = 0; r < 8; ++r) {
    check(constrainRotation(CO5300_ROTATIONS, r) == expected[r],
          "co5300-466: odd rotations fall back");
  }
  for (uint8_t r = 0; r < 8; ++r) {
    check(constrainRotation(ROTATIONS_ALL, r) == r, "constrainRotation keeps a supported rotation");
  }
  checkRounder(g, true, CO5300_ROTATIONS, CO5300_ALIGN_X, CO5300_ALIGN_Y, "co5300-466 rounder");
  check(CO5300_WRITE_HZ_DATASHEET == 50000000u, "co5300: note 3 caps quad SPI at 50 MHz");
}

void testUc8253() {
  checkList(UC8253_GDEQ031T10_INIT,
            {
                {0x00, {0x1E, 0x0D},       1 },
                {0x00, {0x1F, 0x0D},       -1},
                {0x61, {0xF0, 0x01, 0x40}, -1},
                {0x50, {0xD7},             -1},
                {0x04, {},                 -1},
  },
            "uc8253 init");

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
  if (g_Failures != 0) {
    std::fprintf(stderr, "panel-facts: %d failure(s)\n", g_Failures);
    return EXIT_FAILURE;
  }
  std::printf("panel-facts: PASS\n");
  return EXIT_SUCCESS;
}
