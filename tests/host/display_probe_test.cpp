// The T-Beam Supreme display: the address probe and the panel geometry.
//
// Three things on the display path are decisions rather than wiring, and none
// can be seen on a device without a panel that misbehaves:
//
//   1. which address the driver talks to after probing 0x3C and 0x3D, where a
//      NACK on the first must not be read as an ACK and a NACK on both must
//      leave the display unready;
//   2. the init stream the 128x64 module gets, whose multiplex ratio M5GFX's
//      class default sets for 128 rows;
//   3. the paired-window rounder the CO5300 needs, where a window starting on
//      an odd column or spanning an odd width is dropped by M5GFX.
//
// All three live in include/FurbleDisplay.h, and src/FurbleDisplay.cpp and
// src/FurbleUI.cpp call exactly these: Sh1106Panel::start() runs
// Detail::probePanel() with Detail::probeAddress() over the lgfx::i2c begin and
// end calls, Sh1106Panel64 returns Detail::SH1106_128X64_INIT, and the UI's
// LV_EVENT_INVALIDATE_AREA handler calls Detail::roundToPairs(). The bus double
// answers the begin and the stop separately, because M5GFX reports a NACK
// through the stop, and the earlier probe bug read the begin alone.

#include "FurbleDisplay.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

namespace {

int g_Failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_Failures;
  }
}

// A two-address I2C bus with one device, or none. The driver's probe is an
// address-only begin followed by a stop. M5GFX queues the address on begin and
// learns the acknowledgement in i2c_wait(), so the begin always succeeds and
// the stop carries the NACK, which is a `false` return here exactly as it is
// from the endTransaction() result.
class FakeBus {
 public:
  FakeBus(std::initializer_list<int> devices) : m_Devices(devices.begin(), devices.end()) {}

  bool begin(uint8_t address) {
    m_Probes.push_back(address);
    m_Pending = address;
    return true;
  }

  bool end(void) {
    for (const int device : m_Devices) {
      if (device == m_Pending) {
        return true;
      }
    }
    return false;
  }

  // The production probe, over this bus.
  bool probe(uint8_t address) {
    return Furble::Display::Detail::probeAddress([this, address]() { return begin(address); },
                                                 [this]() { return end(); });
  }

  const std::vector<uint8_t> &probes(void) const { return m_Probes; }

 private:
  // Copied, not referenced: the initializer_list temporary dies at the end of
  // the constructor call, and holding it is a use-after-scope the sanitized
  // host build catches (display-probe aborted under ASan).
  std::vector<int> m_Devices;
  std::vector<uint8_t> m_Probes;
  int m_Pending = -1;
};

// The production probe order and decision, over the double.
uint8_t probeBoth(FakeBus &bus) {
  return Furble::Display::Detail::probePanel(
      [&bus](uint8_t address) { return bus.probe(address); });
}

void testPanelAtPrimary(void) {
  FakeBus bus({0x3C});
  const uint8_t address = probeBoth(bus);
  check(address == 0x3C, "a panel at 0x3C with nothing at 0x3D is taken at 0x3C");
  check(bus.probes().size() == 2, "both addresses are probed even when the first answers");
  check(bus.probes()[0] == 0x3C && bus.probes()[1] == 0x3D, "0x3C is probed before 0x3D");
}

void testPanelAtSecondary(void) {
  // The case the pre-review found: 0x3C NACKs and the panel is at 0x3D. A probe
  // that treated a failed transaction as an ACK would return 0x3C here, drive a
  // device that is not there, and never reach the panel.
  FakeBus bus({0x3D});
  const uint8_t address = probeBoth(bus);
  check(address == 0x3D, "a NACK at 0x3C falls through to 0x3D");
  check(bus.probes().size() == 2, "the second address is probed after the first NACKs");
}

void testMagnetometerAtPrimary(void) {
  // The variant where the magnetometer straps to 0x3C and the panel to 0x3D.
  // Both answer; the panel is the one the row can draw through.
  FakeBus bus({0x3C, 0x3D});
  check(probeBoth(bus) == 0x3D, "both addresses answering selects the 0x3D panel");
}

void testNoPanel(void) {
  FakeBus bus({});
  const uint8_t address = probeBoth(bus);
  check(address == 0, "no device answering leaves no address, so begin() fails closed");
  check(bus.probes().size() == 2, "both addresses are probed before giving up");
}

void testGeometry(void) {
  using Furble::Display::Detail::sh1106MuxRatio;
  check(Furble::Display::TBEAM_PANEL_WIDTH == 128, "the panel is 128 pixels wide");
  check(Furble::Display::TBEAM_PANEL_HEIGHT == 64, "the panel is 64 rows tall");
  check(sh1106MuxRatio(Furble::Display::TBEAM_PANEL_HEIGHT) == 0x3F,
        "a 64-row panel takes multiplex 0x3F, not M5GFX's 128-row 0x7F");
  check(sh1106MuxRatio(128) == 0x7F, "the same expression reproduces the 128-row default");
}

void testInitStream(void) {
  using Furble::Display::Detail::SH1106_128X64_INIT;
  constexpr size_t n = sizeof(SH1106_128X64_INIT);
  check(SH1106_128X64_INIT[0] == 0xAE, "the init stream starts with the display off");
  check(n >= 2 && SH1106_128X64_INIT[n - 2] == 0xFF && SH1106_128X64_INIT[n - 1] == 0xFF,
        "the init stream ends with the 0xFF 0xFF terminator Panel_SH110x reads");
  check(SH1106_128X64_INIT[n - 3] == 0xAF, "the display is switched on last");
  int multiplex = -1;
  for (size_t i = 0; i + 1 < n; ++i) {
    if (SH1106_128X64_INIT[i] == 0xA8) {  // CMD_SETMULTIPLEX
      multiplex = SH1106_128X64_INIT[i + 1];
      break;
    }
  }
  check(multiplex == 0x3F, "the stream the panel is sent programs multiplex 0x3F for 64 rows");
}

void testRoundToPairs(void) {
  using Furble::Display::Detail::roundToPairs;
  // An odd start and an odd span, both of which M5GFX's Panel_AMOLED drops.
  int32_t x1 = 3, y1 = 7, x2 = 10, y2 = 7;
  roundToPairs(x1, y1, x2, y2);
  check(x1 == 2 && y1 == 6 && x2 == 11 && y2 == 7, "an odd area widens to the enclosing pairs");
  check((x1 % 2) == 0 && ((x2 - x1 + 1) % 2) == 0, "the column start and width are even");
  check((y1 % 2) == 0 && ((y2 - y1 + 1) % 2) == 0, "the row start and height are even");

  // An area already in pairs is left alone, so a full frame stays a full frame.
  x1 = 0, y1 = 0, x2 = 409, y2 = 501;
  roundToPairs(x1, y1, x2, y2);
  check(x1 == 0 && y1 == 0 && x2 == 409 && y2 == 501,
        "a full 410x502 frame is already pairs and stays inside the panel");

  // A single pixel becomes a 2x2 block, never an empty or inverted area.
  x1 = 5, y1 = 5, x2 = 5, y2 = 5;
  roundToPairs(x1, y1, x2, y2);
  check(x1 == 4 && x2 == 5 && y1 == 4 && y2 == 5, "a single pixel becomes its 2x2 pair");

  // Every rounded area covers the original and is even in both axes.
  for (int32_t a = 0; a < 8; ++a) {
    for (int32_t b = a; b < 12; ++b) {
      int32_t rx1 = a, ry1 = a, rx2 = b, ry2 = b;
      roundToPairs(rx1, ry1, rx2, ry2);
      check(rx1 <= a && rx2 >= b, "the rounded columns cover the dirty ones");
      check((rx1 % 2) == 0 && ((rx2 - rx1 + 1) % 2) == 0, "every rounded column span is a pair");
    }
  }
}

void testPanelRailGate(void) {
  using Furble::Display::Detail::panelStartAllowed;
  check(!panelStartAllowed(false),
        "a panel whose PMIC rail step failed may not be started or have its supply enabled");
  check(panelStartAllowed(true), "a powered panel rail allows the panel to start");
}

void testResolveExtent(void) {
  using Furble::Display::Detail::Extent;
  using Furble::Display::Detail::resolveExtent;

  // Ready panel with live dimensions uses the reported panel size.
  const Extent ready = resolveExtent(true, 320, 240, 128, 64);
  check(ready.width == 320 && ready.height == 240,
        "a ready panel uses its reported width and height");

  // Unready panel (failed Display::begin(), M5GFX reports 0x0) falls back to
  // the board's nominal geometry rather than sizing LVGL to 0x0.
  const Extent failed = resolveExtent(false, 0, 0, Furble::Display::TBEAM_PANEL_WIDTH,
                                      Furble::Display::TBEAM_PANEL_HEIGHT);
  check(failed.width == 128 && failed.height == 64,
        "an unready panel falls back to the board's nominal geometry");

  // Even if an unready panel reports stale non-zero values, !ready still uses
  // the fallback geometry.
  const Extent unreadyNonZero = resolveExtent(false, 240, 320, 128, 64);
  check(unreadyNonZero.width == 128 && unreadyNonZero.height == 64,
        "an unready panel ignores uninitialised panel dimensions");

  // Degenerate fallback dimensions still clamp to positive 1x1.
  const Extent clamped = resolveExtent(false, 0, 0, 0, -5);
  check(clamped.width == 1 && clamped.height == 1,
        "degenerate fallback dimensions clamp to a positive 1x1 extent");
}

}  // namespace

int main() {
  testPanelAtPrimary();
  testPanelAtSecondary();
  testMagnetometerAtPrimary();
  testNoPanel();
  testGeometry();
  testInitStream();
  testRoundToPairs();
  testPanelRailGate();
  testResolveExtent();
  if (g_Failures != 0) {
    std::fprintf(stderr, "%d display probe check(s) failed\n", g_Failures);
    return EXIT_FAILURE;
  }
  std::printf("display-probe PASS: address probe, 128x64 init stream and paired windows\n");
  return EXIT_SUCCESS;
}
