#include "FurbleAxpPower.h"

/*
 * The AXP2101 rail-plan sequencer and the battery decode. Pure: the driver is
 * the only I/O, and the delay is the caller's. The host test drives it through
 * a fake register file, so every rule here is pinned without a board.
 */
namespace Furble {
namespace AxpPower {

namespace {

bool attempt(HAL::AXP2101 &pmic, Rail rail, bool on, uint16_t millivolts) {
  if (on && (millivolts != 0) && !pmic.setLdoVoltage(rail, millivolts)) {
    return false;
  }
  bool state = !on;
  return pmic.setRail(rail, on) && pmic.railEnabled(rail, state) && (state == on);
}

}  // namespace

bool switchRail(HAL::AXP2101 &pmic, Rail rail, bool on, uint16_t millivolts) {
  for (uint8_t i = 0; i < STEP_ATTEMPTS; ++i) {
    if (attempt(pmic, rail, on, millivolts)) {
      return true;
    }
  }
  return false;
}

Result bringUp(HAL::AXP2101 &pmic, const Plan &plan, bool coldBoot, DelayMs delay) {
  Result result = {false, 0, false};
  // The first transaction after an idle bus can be the one that fails, and a
  // lost identity read costs every rail, the gauge and power off for the
  // session, so the probe retries where a step does not need to.
  for (uint8_t i = 0; (i < PROBE_ATTEMPTS) && !result.identified; ++i) {
    result.identified = pmic.probe();
    if (!result.identified && (delay != nullptr)) {
      delay(PROBE_RETRY_MS);
    }
  }
  if (!result.identified) {
    return result;
  }

  const uint8_t count = (plan.count > MAX_STEPS) ? MAX_STEPS : plan.count;
  for (uint8_t i = 0; i < count; ++i) {
    const RailStep &step = plan.steps[i];
    if (step.coldBootOnly && !coldBoot) {
      continue;
    }
    if (!switchRail(pmic, step.rail, step.on, step.millivolts)) {
      result.failedSteps |= 1UL << i;
    }
    if ((step.settleMs != 0) && (delay != nullptr)) {
      delay(step.settleMs);
    }
  }

  bool options = pmic.enableBatteryMonitor();
  if (plan.detachTsPin) {
    options = pmic.disableTsPin() && options;
  }
  if (plan.chargeCurrentMa != 0) {
    options = pmic.setChargeCurrent(plan.chargeCurrentMa) && options;
  }
  options = pmic.setBackupCharge(plan.backupCharge, plan.backupMillivolts) && options;
  options = pmic.enablePowerKeyIrq(true) && options;
  HAL::AXP2101::PowerKey stale = {};
  options = pmic.readPowerKey(stale) && options;
  result.optionsApplied = options;
  return result;
}

Battery readBattery(HAL::AXP2101 &pmic) {
  Battery battery = {};
  battery.levelValid = pmic.batteryPercent(battery.level);
  battery.voltageValid = pmic.batteryVoltage(battery.millivolts);
  HAL::AXP2101::Charge charge = HAL::AXP2101::Charge::STANDBY;
  battery.chargingValid = pmic.chargeState(charge);
  battery.charging = battery.chargingValid && (charge == HAL::AXP2101::Charge::CHARGING);
  battery.vbusValid = pmic.vbusGood(battery.vbus);
  return battery;
}

}  // namespace AxpPower
}  // namespace Furble
