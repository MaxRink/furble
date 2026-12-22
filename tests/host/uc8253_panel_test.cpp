// Host behavior test for PanelUC8253 (src/FurblePanels.cpp) against minimal
// M5GFX bus/panel doubles. No board enables the UC8253 class yet, so the
// firmware build compiles none of this code; these cases are its only coverage.
//
// The findings this pins are the plan 402 review threads:
//   1. sendFullFrame() must issue CMD_DRF, not just load OLD/NEW RAM;
//   2. a BUSY_N timeout in powerOn() must not mark the panel powered on;
//   3. a BUSY_N timeout inside execTransfer()/closeTransfer() must abort before
//      ignored commands and keep the pending ranges for the next refresh.

#include "FurblePanels.h"

#include <lgfx/v1/platforms/common.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

constexpr uint8_t CMD_PON = 0x04;
constexpr uint8_t CMD_DTM1 = 0x10;
constexpr uint8_t CMD_DRF = 0x12;
constexpr uint8_t CMD_DTM2 = 0x13;
constexpr uint8_t CMD_PTIN = 0x91;

int g_Failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_Failures;
  }
}

class RecordingBus: public lgfx::IBus {
 public:
  std::vector<uint8_t> commands;

  void clear(void) { commands.clear(); }

  void writeCommand(uint32_t data, uint_fast8_t) override {
    commands.push_back(static_cast<uint8_t>(data));
  }

  void writeData(uint32_t, uint_fast8_t) override {}

  void writeBytes(const uint8_t *, uint32_t length, bool, bool) override {
    byteTransfers += length;
  }

  void wait(void) override {}

  size_t countCommand(uint8_t cmd) const {
    return static_cast<size_t>(std::count(commands.begin(), commands.end(), cmd));
  }

  size_t byteTransfers = 0;
};

void setBusyHigh(void) {
  auto &clock = lgfx::hostSimClock();
  clock.nowMs = 1000;
  clock.busyPinFn = [](int_fast16_t) { return true; };
}

void setBusyLow(void) {
  lgfx::hostSimClock().busyPinFn = [](int_fast16_t) { return false; };
}

// Hold BUSY_N low until the clock is past the refresh gap plus one full busy
// timeout, so the next waitBusy() after the gap expires and the ones after it
// see a released line.
void setBusyLowForOneTimeout(void) {
  auto &clock = lgfx::hostSimClock();
  const uint32_t busyUntilMs = clock.nowMs + 320 + Furble::Panel::UC8253_BUSY_TIMEOUT_MS + 1;
  clock.busyPinFn = [busyUntilMs](int_fast16_t) {
    return lgfx::hostSimClock().nowMs > busyUntilMs;
  };
}

void configure(Furble::Display::PanelUC8253 &panel, RecordingBus &bus) {
  setBusyHigh();
  auto cfg = panel.config();
  cfg.pin_busy = 5;
  cfg.pin_rst = 6;
  panel.config(cfg);
  panel.setBus(&bus);
  panel.setEpdMode(lgfx::epd_mode_t::epd_fast);
}

void testInitSendFullFrameIssuesDrf(void) {
  RecordingBus bus;
  Furble::Display::PanelUC8253 panel;
  configure(panel, bus);
  check(panel.init(true), "init succeeds while BUSY_N is high");
  check(bus.countCommand(CMD_DTM2) >= 1, "sendFullFrame loads NEW data (DTM2)");
  check(bus.countCommand(CMD_DTM1) >= 1, "sendFullFrame loads OLD data (DTM1)");
  check(bus.countCommand(CMD_DRF) == 1,
        "sendFullFrame issues CMD_DRF so the frame reaches the glass");
  check(panel.busyTimeouts() == 0, "a healthy init records no BUSY_N timeout");
}

void testPowerOnTimeoutLeavesPanelUnpowered(void) {
  RecordingBus bus;
  Furble::Display::PanelUC8253 panel;
  configure(panel, bus);
  check(panel.init(true), "init succeeds before the power-save case");

  panel.setPowerSave(true);
  bus.clear();
  setBusyLow();
  panel.display(0, 0, 16, 16);
  check(bus.countCommand(CMD_PON) == 0, "a timed-out powerOn sends no ignored CMD_PON");
  check(bus.countCommand(CMD_DRF) == 0, "a timed-out powerOn aborts the refresh");
  check(panel.busyTimeouts() == 1, "the timed-out powerOn records one BUSY_N timeout");

  // The panel state stayed false, so the next display retries the power-on and
  // still flushes the dirty range it retained.
  bus.clear();
  setBusyHigh();
  panel.display(0, 0, 0, 0);
  check(bus.countCommand(CMD_PON) == 1, "the next display retries CMD_PON");
  check(bus.countCommand(CMD_DTM2) == 1, "the next display sends the retained dirty range");
  check(bus.countCommand(CMD_DRF) == 1, "the next display refreshes it");
}

void testTransferTimeoutAbortsAndRetainsRange(void) {
  RecordingBus bus;
  Furble::Display::PanelUC8253 panel;
  configure(panel, bus);
  check(panel.init(true), "init succeeds before the transfer timeout case");

  bus.clear();
  setBusyLowForOneTimeout();
  panel.display(8, 8, 16, 16);
  check(bus.countCommand(CMD_PTIN) == 0,
        "a failed wait aborts execTransfer before the ignored window command");
  check(bus.countCommand(CMD_DTM2) == 0,
        "a failed wait aborts execTransfer before the ignored data command");
  check(bus.countCommand(CMD_DRF) == 0, "display issues no CMD_DRF after a failed transfer");
  check(panel.busyTimeouts() == 1, "the failed transfer records one BUSY_N timeout");

  bus.clear();
  setBusyHigh();
  panel.display(0, 0, 0, 0);
  check(bus.countCommand(CMD_DTM2) == 1,
        "the next display resends the dirty range the failed transfer kept");
  check(bus.countCommand(CMD_DRF) == 1, "the resent range is refreshed");
}

void testCloseTransferTimeoutRetainsOldRange(void) {
  RecordingBus bus;
  Furble::Display::PanelUC8253 panel;
  configure(panel, bus);
  check(panel.init(true), "init succeeds before the close-transfer case");

  panel.writeFillRectPreclipped(0, 0, 16, 16, 0);
  bus.clear();
  panel.display(0, 0, 16, 16);
  check(bus.countCommand(CMD_DTM2) == 1 && bus.countCommand(CMD_DRF) == 1,
        "a normal partial display loads and refreshes its range");

  // An overlapping draw tries to flush the previous frame as OLD first. Hold
  // BUSY_N low so that closeTransfer() fails, then let the draw continue.
  bus.clear();
  setBusyLowForOneTimeout();
  panel.writeFillRectPreclipped(0, 0, 16, 16, 0xFFFF);
  check(panel.busyTimeouts() == 1, "the overlapping draw records the closeTransfer timeout");

  // The failed OLD flush kept m_RangeOld, so the next refresh resends it before
  // the NEW data instead of dropping it.
  bus.clear();
  setBusyHigh();
  panel.display(0, 0, 0, 0);
  check(bus.countCommand(CMD_DTM1) == 1, "the next display resends the kept OLD range");
  check(bus.countCommand(CMD_DTM2) == 1, "the next display sends the retained NEW range");
  check(bus.countCommand(CMD_DRF) == 1, "the next display refreshes the frame");
}

}  // namespace

int main(void) {
  testInitSendFullFrameIssuesDrf();
  testPowerOnTimeoutLeavesPanelUnpowered();
  testTransferTimeoutAbortsAndRetainsRange();
  testCloseTransferTimeoutRetainsOldRange();
  if (g_Failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_Failures);
    return EXIT_FAILURE;
  }
  std::printf("uc8253_panel_test: PASS\n");
  return EXIT_SUCCESS;
}
