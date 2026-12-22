// The AXP2101 rail-plan sequencer and battery decode (src/FurbleAxpPower.cpp)
// on the lib/hal driver, against a fake AXP2101 register file.
//
// What is pinned: steps run in plan order and their waits sit between the right
// transfers; a cold-boot-only step runs on a cold boot only; a step is retried
// once and then recorded, and a NACK mid-plan leaves every later step applied,
// so the defined state is "the plan, minus the failed steps"; nothing is
// written when the identity read fails; the options run after the rails; the
// power-key latch is drained at bring-up, so a press latched before boot is not
// a first click; and the battery decode follows the register bits. Register
// values are stated from the AXP2101 datasheet (revision 1.0 and 1.4 section
// numbers in lib/hal/AXP2101.h), never from the driver's constants.

#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "AXP2101.h"
#include "FurbleAxpPower.h"
#include "HalBus.h"

using Furble::AxpPower::Plan;
using Furble::AxpPower::RailStep;
using Furble::HAL::AXP2101;
using Rail = Furble::HAL::AXP2101::Rail;

namespace {

int g_Failures = 0;

void check(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

// One log for transfers and waits, so a case can assert where a wait sits.
std::vector<std::string> g_Log;

void delayMs(uint32_t ms) {
  g_Log.push_back("wait " + std::to_string(ms));
}

/**
 * The AXP2101 register file. Reads walk the registers linearly, as the part
 * does. `nackFrom` and `nackCount` NACK a run of transfers; `nackReg` NACKs
 * every write to one register, which models a rail whose enable never takes.
 */
class FakeAxp: public Furble::HAL::RegisterBus {
 public:
  FakeAxp(void) {
    regs[0x03] = 0x4A;  // the identity XPowersLib and M5Unified compare against
    regs[0x18] = 0x08;  // REG 18 bit 3, the gauge, resets to 1 (section 6.13.2.14)
    regs[0x30] = 0x03;  // REG 30 bits 1:0, TS and VBAT channels, reset 1 (6.13.2.29)
  }

  bool read(uint8_t reg, uint8_t *data, size_t length) override {
    if (fails()) {
      g_Log.push_back("nack read " + hex(reg));
      return false;
    }
    for (size_t i = 0; i < length; ++i) {
      data[i] = regs[static_cast<uint8_t>(reg + i)];
    }
    return true;
  }

  bool write(uint8_t reg, const uint8_t *data, size_t length) override {
    if (fails() || (reg == nackReg)) {
      g_Log.push_back("nack write " + hex(reg));
      return false;
    }
    g_Log.push_back("write " + hex(reg) + "=" + hex(data[0]));
    for (size_t i = 0; i < length; ++i) {
      regs[static_cast<uint8_t>(reg + i)] = data[i];
    }
    return true;
  }

  static std::string hex(uint8_t v) {
    const char *digits = "0123456789ABCDEF";
    return std::string {digits[v >> 4], digits[v & 0x0F]};
  }

  bool bit(uint8_t reg, uint8_t mask) { return (regs[reg] & mask) != 0; }

  std::map<uint8_t, uint8_t> regs;
  int transfers = 0;
  int nackFrom = -1;
  int nackCount = 0;
  int nackReg = -1;

 private:
  bool fails(void) {
    const int n = transfers++;
    return (nackFrom >= 0) && (n >= nackFrom) && (n < nackFrom + nackCount);
  }
};

// REG 90: ALDO1 bit 0, ALDO2 bit 1, ALDO3 bit 2, ALDO4 bit 3, BLDO1 bit 4,
// BLDO2 bit 5 (section 6.13.2.75). REG 80: DCDC1 bit 0 to DCDC5 bit 4
// (6.13.2.68). REG 92 + n: the ALDO1..BLDO2 voltage, (mV - 500) / 100
// (6.13.2.77 to 6.13.2.82).
constexpr uint8_t REG_DCDC = 0x80;
constexpr uint8_t REG_LDO = 0x90;
constexpr uint8_t ALDO1 = 1U << 0;
constexpr uint8_t ALDO4 = 1U << 3;
constexpr uint8_t BLDO1 = 1U << 4;

const RailStep STEPS[] = {
    {Rail::ALDO4, 3300, true,  false, 0  },
    {Rail::ALDO1, 0,    false, true,  0  },
    {Rail::BLDO1, 0,    false, true,  250},
    {Rail::ALDO1, 3300, true,  false, 0  },
    {Rail::BLDO1, 1800, true,  false, 5  },
    {Rail::DCDC3, 0,    false, false, 0  },
};

constexpr Plan PLAN = {STEPS,
                       sizeof(STEPS) / sizeof(STEPS[0]),
                       AXP2101::railBit(Rail::DCDC1),
                       500,
                       4200,
                       Furble::AxpPower::TsPin::LEAVE,
                       false,
                       3300,
                       true,
                       Rail::ALDO4,
                       3};

size_t indexOf(const std::string &entry, size_t from = 0) {
  for (size_t i = from; i < g_Log.size(); ++i) {
    if (g_Log[i] == entry) {
      return i;
    }
  }
  return g_Log.size();
}

void checkOrderAndDelays(void) {
  g_Log.clear();
  FakeAxp bus;
  bus.regs[REG_LDO] = BLDO1;  // eFuse left BLDO1 on
  bus.regs[REG_DCDC] = 0x1F;  // and every DCDC
  bus.regs[0x49] = 0x0F;      // a press latched before boot: all four key bits
  AXP2101 pmic(bus, PLAN.protectedRails);
  const auto result = Furble::AxpPower::bringUp(pmic, PLAN, true, delayMs);
  check(result.identified && result.failedSteps == 0 && result.optionsApplied,
        "a clean cold boot completes");
  check(result.complete(), "complete() agrees");

  // ALDO4 at 3.3 V: code (3300 - 500) / 100 = 28 = 0x1C in REG 95.
  check(bus.regs[0x95] == 0x1C, "ALDO4 voltage set to 3.3 V");
  check(bus.regs[0x92] == 0x1C, "ALDO1 voltage set to 3.3 V");
  // BLDO1 at 1.8 V: code 13 = 0x0D in REG 96.
  check(bus.regs[0x96] == 0x0D, "BLDO1 voltage set to 1.8 V");
  check(bus.bit(REG_LDO, ALDO4) && bus.bit(REG_LDO, ALDO1) && bus.bit(REG_LDO, BLDO1),
        "the on steps are on");
  check(!bus.bit(REG_DCDC, 1U << 2), "DCDC3 off");
  check(bus.bit(REG_DCDC, 1U << 0), "DCDC1, the SoC rail, untouched");

  // Order: ALDO4 on before the cold cut, the 250 ms wait after the BLDO1 cut
  // and before ALDO1 comes back, and the 5 ms settle after BLDO1's second step.
  const size_t aldo4On = indexOf("write 90=" + FakeAxp::hex(BLDO1 | ALDO4));
  const size_t bldoCut = indexOf("write 90=" + FakeAxp::hex(ALDO4), aldo4On);
  const size_t wait250 = indexOf("wait 250");
  const size_t aldo1On = indexOf("write 90=" + FakeAxp::hex(ALDO4 | ALDO1), wait250);
  const size_t wait5 = indexOf("wait 5");
  check(aldo4On < bldoCut, "ALDO4 comes up first");
  check(bldoCut < wait250 && wait250 < aldo1On,
        "the bus reset waits between the cut and the restore");
  check(aldo1On < wait5 && wait5 < g_Log.size(), "the step settle follows its own step");

  // Options after the rails: charge current 500 mA is REG 62 code 8 + 3 = 11
  // (section 6.13.2.60), the backup charger off (REG 18 bit 2 clear, 6.12.2).
  check((bus.regs[0x62] & 0x1F) == 11, "charge current 500 mA");
  // REG 64 bits 2:0 = 011b, 4.2 V (revision 1.4 section 6.13.2.62), written
  // before the charge current.
  check((bus.regs[0x64] & 0x07) == 0x03, "charge target 4.2 V");
  check(indexOf("write 64=03") < indexOf("write 62=0B"), "the voltage target before the current");
  check(Furble::AxpPower::panelRailUp(PLAN, result), "the panel step read back, so its rail is up");
  check(!bus.bit(0x18, 1U << 2), "backup charger off");
  check(bus.bit(0x18, 1U << 3) && bus.bit(0x30, 1U << 0), "gauge and VBAT channel on");
  check(bus.bit(0x30, 1U << 1), "TS channel untouched when the plan keeps TS");
  check((bus.regs[0x41] & 0x0F) == 0x0F, "all four power key interrupts enabled (6.13.2.41)");
  // The latch drain: REG 49 is write 1 to clear (6.13.2.44), so the key bits
  // are written back and a phantom click cannot reach the first poll.
  check(indexOf("write 49=0F") < g_Log.size(), "the pre-boot key latch is cleared at bring-up");
  check(indexOf("write 49=0F") > indexOf("write 41=0F"), "after the interrupt enable");
}

void checkWarmBootSkipsColdSteps(void) {
  g_Log.clear();
  FakeAxp bus;
  bus.regs[REG_LDO] = ALDO1 | BLDO1;
  AXP2101 pmic(bus, PLAN.protectedRails);
  const auto result = Furble::AxpPower::bringUp(pmic, PLAN, false, delayMs);
  check(result.complete(), "a warm boot completes");
  check(indexOf("wait 250") == g_Log.size(), "a wake from deep sleep skips the bus reset wait");
  check(indexOf("write 90=" + FakeAxp::hex(ALDO4 | BLDO1)) == g_Log.size(), "and never cuts ALDO1");
}

void checkProbeFailureWritesNothing(void) {
  g_Log.clear();
  FakeAxp bus;
  bus.regs[0x03] = 0x47;  // revision 0.1's value, not the identity the probe wants
  AXP2101 pmic(bus, PLAN.protectedRails);
  const auto result = Furble::AxpPower::bringUp(pmic, PLAN, true, delayMs);
  check(!result.identified && !result.complete(), "a wrong identity is not the part");
  check(bus.transfers == Furble::AxpPower::PROBE_ATTEMPTS, "three identity reads, then stop");
  bool wrote = false;
  for (const auto &entry : g_Log) {
    wrote = wrote || (entry.rfind("write", 0) == 0);
  }
  check(!wrote, "nothing is written to a part that did not identify");
  check(indexOf("wait 2") < g_Log.size(), "the retries are spaced");

  // One lost identity read is retried; the next succeeds.
  g_Log.clear();
  FakeAxp flaky;
  flaky.nackFrom = 0;
  flaky.nackCount = 1;
  AXP2101 pmic2(flaky, PLAN.protectedRails);
  check(Furble::AxpPower::bringUp(pmic2, PLAN, true, delayMs).identified,
        "a NACK on the first identity read is retried");
}

void checkNackMidPlan(void) {
  // REG 96 (BLDO1 voltage) never takes: step 4 fails on both attempts and is
  // recorded, and step 5 still runs.
  g_Log.clear();
  FakeAxp bus;
  bus.regs[REG_DCDC] = 0x1F;
  bus.nackReg = 0x96;
  AXP2101 pmic(bus, PLAN.protectedRails);
  const auto result = Furble::AxpPower::bringUp(pmic, PLAN, true, delayMs);
  check(result.identified && !result.complete(), "a failed step makes the plan incomplete");
  check(result.failedSteps == (1UL << 4), "only step 4 is recorded");
  // The panel gate follows the panel step alone: step 3 read back, step 4 did
  // not, and a PMIC that never identified proves no rail at all.
  check(Furble::AxpPower::panelRailUp(PLAN, result), "a failure elsewhere leaves the panel up");
  Plan panelOnFailed = PLAN;
  panelOnFailed.panelStep = 4;
  check(!Furble::AxpPower::panelRailUp(panelOnFailed, result),
        "a panel step that did not read back keeps the panel dark");
  const Furble::AxpPower::Result absent = {false, 0, false};
  check(!Furble::AxpPower::panelRailUp(PLAN, absent),
        "an unidentified PMIC is not a powered panel");
  Plan noPanel = PLAN;
  noPanel.panelStep = -1;
  check(Furble::AxpPower::panelRailUp(noPanel, absent), "a plan with no panel rail never gates it");
  int attempts = 0;
  for (const auto &entry : g_Log) {
    attempts += (entry == "nack write 96") ? 1 : 0;
  }
  check(attempts == Furble::AxpPower::STEP_ATTEMPTS, "the failed step was tried twice");
  check(!bus.bit(REG_DCDC, 1U << 2), "the step after it still ran: DCDC3 is off");
  check(bus.bit(REG_LDO, ALDO1) && bus.bit(REG_LDO, ALDO4), "the steps before it stand");
  check(!bus.bit(REG_LDO, BLDO1), "the failed rail is left where the cold cut put it");
  check(result.optionsApplied, "the options still ran");

  // A transient NACK is absorbed by the step's second attempt.
  g_Log.clear();
  FakeAxp transient;
  transient.nackFrom = 2;  // after the identity read: the first ALDO4 transfer
  transient.nackCount = 1;
  AXP2101 pmic2(transient, PLAN.protectedRails);
  const auto retried = Furble::AxpPower::bringUp(pmic2, PLAN, true, delayMs);
  check(retried.complete(), "one lost transfer in a step is retried and the plan completes");

  // A step that would cut a protected rail is refused by the driver and
  // recorded, never silently skipped.
  const RailStep bad[] = {
      {Rail::DCDC1, 0, false, false, 0}
  };
  const Plan badPlan = {bad,         1,    AXP2101::railBit(Rail::DCDC1),
                        0,           0,    Furble::AxpPower::TsPin::LEAVE,
                        false,       3300, false,
                        Rail::ALDO4, -1};
  FakeAxp guarded;
  guarded.regs[REG_DCDC] = 0x01;
  AXP2101 pmic3(guarded, badPlan.protectedRails);
  const auto refused = Furble::AxpPower::bringUp(pmic3, badPlan, true, delayMs);
  check(refused.failedSteps == 1UL, "a protected-rail cut is a failed step");
  check(guarded.bit(REG_DCDC, 1U << 0), "and the SoC rail stays on");
}

void checkOptions(void) {
  // TS detach and the backup charger, when a plan asks for them.
  const Plan plan = {STEPS, 0,    0,     0,           0, Furble::AxpPower::TsPin::DETACH,
                     true,  3000, false, Rail::ALDO4, -1};
  FakeAxp bus;
  bus.regs[0x50] = 0x0C;  // REG 50 bits 3:2 TS current source on (eFuse)
  AXP2101 pmic(bus, 0);
  const auto result = Furble::AxpPower::bringUp(pmic, plan, true, delayMs);
  check(result.complete(), "a plan with no steps runs its options");
  // REG 50 bit 4 = 1 and bits 3:2 = 00 (section 6.13.2.46); REG 30 bit 1 = 0.
  check((bus.regs[0x50] & 0x1C) == 0x10 && !bus.bit(0x30, 1U << 1), "TS detached");
  // REG 6A: (3000 - 2600) / 100 = 4 (section 6.13.2.67); REG 18 bit 2 set.
  check((bus.regs[0x6A] & 0x07) == 4 && bus.bit(0x18, 1U << 2), "backup cell charged at 3.0 V");
  check(bus.regs.count(0x62) == 0, "charge current 0 leaves REG 62 alone");
  check(bus.regs.count(0x64) == 0, "charge voltage 0 leaves REG 64 alone");

  // A board with a battery NTC sets the TS channel explicitly: a previous
  // owner may have cleared REG 30 bit 1, which resets only on POR (6.13.2.29).
  const Plan ntc = {STEPS, 0,    0,     0,           0, Furble::AxpPower::TsPin::MEASURE,
                    false, 3300, false, Rail::ALDO4, -1};
  FakeAxp cleared;
  cleared.regs[0x30] = 0x01;
  cleared.regs[0x50] = 0x0C;
  AXP2101 pmic3(cleared, 0);
  check(Furble::AxpPower::bringUp(pmic3, ntc, true, delayMs).complete(), "an NTC plan completes");
  check(cleared.bit(0x30, 1U << 1), "the TS channel is enabled again");
  check(cleared.regs[0x50] == 0x0C, "and REG 50 keeps its eFuse thermistor mode");

  // A charge target that is not a REG 64 step is refused and reported.
  const Plan offStep = {STEPS, 0,    0,     0,           4288, Furble::AxpPower::TsPin::LEAVE,
                        false, 3300, false, Rail::ALDO4, -1};
  FakeAxp odd;
  AXP2101 pmic4(odd, 0);
  check(!Furble::AxpPower::bringUp(pmic4, offStep, true, delayMs).optionsApplied
            && odd.regs.count(0x64) == 0,
        "4288 mV writes nothing and the options are reported incomplete");

  // A NACK on the drain read is reported as options not applied.
  FakeAxp lossy;
  AXP2101 pmic2(lossy, 0);
  lossy.nackReg = 0x41;
  check(!Furble::AxpPower::bringUp(pmic2, plan, true, delayMs).optionsApplied,
        "a key interrupt enable that did not take is reported");
}

void checkSwitchRail(void) {
  FakeAxp bus;
  AXP2101 pmic(bus, AXP2101::railBit(Rail::DCDC1));
  check(Furble::AxpPower::switchRail(pmic, Rail::ALDO4, true), "the GPS rail switches on");
  check(bus.bit(REG_LDO, ALDO4), "and reads back on");
  check(Furble::AxpPower::switchRail(pmic, Rail::ALDO4, false) && !bus.bit(REG_LDO, ALDO4),
        "and off");
  bus.nackReg = REG_LDO;
  check(!Furble::AxpPower::switchRail(pmic, Rail::ALDO4, true), "a switch that never takes fails");
  check(!Furble::AxpPower::switchRail(pmic, Rail::DCDC1, false), "the SoC rail cannot be cut");
}

void checkBattery(void) {
  FakeAxp bus;
  AXP2101 pmic(bus, 0);
  // REG 00 bit 5 VBUS good, bit 3 battery present (section 6.13.2.1); REG 01
  // bits 6:5 = 01 charging (6.13.2.2); REG 34/35 VBAT, 14 bits in mV
  // (6.13.2.30); REG A4 the gauge percentage (6.13.2.88).
  bus.regs[0x00] = 0x28;
  bus.regs[0x01] = 0x20;
  bus.regs[0x34] = 0xC0 | 0x0F;  // bits 7:6 are not data
  bus.regs[0x35] = 0xA0;         // 0x0FA0 = 4000 mV
  bus.regs[0xA4] = 87;
  auto b = Furble::AxpPower::readBattery(pmic);
  check(b.levelValid && b.level == 87, "the gauge percentage");
  check(b.voltageValid && b.millivolts == 4000, "VBAT ignores the two debug bits");
  check(b.chargingValid && b.charging, "01b is charging");
  check(b.vbusValid && b.vbus, "VBUS good");

  bus.regs[0x01] = 0x40;  // 10b discharging
  b = Furble::AxpPower::readBattery(pmic);
  check(b.chargingValid && !b.charging, "discharging is not charging");
  bus.regs[0x01] = 0x00;  // 00b standby
  check(!Furble::AxpPower::readBattery(pmic).charging, "standby is not charging");
  bus.regs[0x01] = 0x60;  // 11b reserved
  b = Furble::AxpPower::readBattery(pmic);
  check(!b.chargingValid && !b.charging, "the reserved code is not a reading");

  bus.regs[0x00] = 0x20;  // no battery
  b = Furble::AxpPower::readBattery(pmic);
  check(!b.levelValid, "no gauge level without a battery");
  bus.regs[0x00] = 0x08;
  bus.regs[0x18] = 0x00;  // gauge off
  check(!Furble::AxpPower::readBattery(pmic).levelValid, "no gauge level with the gauge off");

  FakeAxp dead;
  dead.nackFrom = 0;
  dead.nackCount = 100;
  AXP2101 pmic2(dead, 0);
  b = Furble::AxpPower::readBattery(pmic2);
  check(!b.levelValid && !b.voltageValid && !b.chargingValid && !b.vbusValid && !b.charging,
        "a dead bus reports nothing valid and never charging");
}

}  // namespace

int main() {
  checkOrderAndDelays();
  checkWarmBootSkipsColdSteps();
  checkProbeFailureWritesNothing();
  checkNackMidPlan();
  checkOptions();
  checkSwitchRail();
  checkBattery();
  if (g_Failures == 0) {
    std::cout << "axp-power: PASS\n";
    return 0;
  }
  return 1;
}
