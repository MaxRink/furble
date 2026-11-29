#ifndef FURBLE_AXP_POWER_H
#define FURBLE_AXP_POWER_H

#include <cstdint>

#include "AXP2101.h"

/**
 * The AXP2101 power backend a LilyGO facts row drives.
 *
 * A board states its power path as data: an ordered rail plan plus the charger
 * and key options, in its `LilyGo::Facts` row. This file runs that data on the
 * lib/hal driver and decodes what the platform reports from it. It knows no
 * bus, no board and no clock: the platform hands it a driver on the shared I2C
 * adapter and a delay, and `tests/host/axp_power_test.cpp` hands it a fake
 * register file. The register facts are the driver's, cited there.
 *
 * Failure is defined, not fatal. A step that does not read back after
 * `STEP_ATTEMPTS` is recorded in `Result::failedSteps` and the plan goes on:
 * every later step is still attempted, so one lost transfer leaves every other
 * rail where the plan puts it rather than at whatever the eFuse or the last
 * owner left. The caller decides what a failed step means: the platform keeps
 * the panel dark when the plan's panel step failed (panelRailUp()), and the
 * plan never stops half way.
 */
namespace Furble {
namespace AxpPower {

using Rail = HAL::AXP2101::Rail;

/** One rail plan step: switch `rail`, then wait `settleMs`. */
struct RailStep {
  Rail rail;
  // The output voltage to set before switching on, 0 to leave the register as
  // it is. Only ALDO1-4 and BLDO1-2 take one (AXP2101::setLdoVoltage()).
  uint16_t millivolts;
  bool on;
  // Run only on a cold boot (no deep sleep wake cause). The T-Beam's vendor
  // bus reset power-cycles three rails this way.
  bool coldBootOnly;
  uint16_t settleMs;
};

/** The most steps one plan may carry: Result::failedSteps is one bit per step. */
constexpr uint8_t MAX_STEPS = 32;

/** What the plan does with the TS pin. */
enum class TsPin : uint8_t {
  LEAVE,    // write nothing: REG 30 bit 1 and REG 50 keep their reset and eFuse values
  DETACH,   // no thermistor on TS: AXP2101::disableTsPin()
  MEASURE,  // a battery NTC on TS: AXP2101::enableTsMeasure()
};

/** A board's AXP2101 power path. */
struct Plan {
  const RailStep *steps;
  uint8_t count;
  // railBit() mask of outputs the driver must never switch off, at least the
  // rail that feeds the SoC.
  uint16_t protectedRails;
  // Constant charge current, 100 to 1000 mA (AXP2101::setChargeCurrent()). 0
  // leaves the eFuse value.
  uint16_t chargeCurrentMa;
  // Constant voltage charge target, one of the REG 64 steps
  // (AXP2101::setChargeVoltage()). 0 leaves the register, which resets only on
  // a PMIC power-on reset, so a board that charges a cell sets it.
  uint16_t chargeMillivolts;
  TsPin ts;
  // The VBACKUP button-cell charger, written either way, and its termination
  // voltage when on (AXP2101::setBackupCharge()).
  bool backupCharge;
  uint16_t backupMillivolts;
  // The rail the GNSS receiver hangs from, when the board can cut it.
  bool hasGpsRail;
  Rail gpsRail;
  // The step that switches the panel's rail on, -1 when the panel has no PMIC
  // rail. The platform leaves the panel dark when that step did not read back.
  int8_t panelStep;
};

/** Identity read attempts at bring-up, and the gap between them. */
constexpr uint8_t PROBE_ATTEMPTS = 3;
constexpr uint32_t PROBE_RETRY_MS = 2;
/** Write-and-read-back attempts per rail step and per runtime switch. */
constexpr uint8_t STEP_ATTEMPTS = 2;

/** What bringUp() did. */
struct Result {
  bool identified;
  // Bit n is set when step n did not read back after STEP_ATTEMPTS.
  uint32_t failedSteps;
  // Every option below the rails was written: the battery monitor, the TS
  // choice, the charge current, the backup charger, the key interrupt and the
  // drain of its latch.
  bool optionsApplied;

  bool complete(void) const { return identified && (failedSteps == 0) && optionsApplied; }
};

/**
 * True when the panel's rail is known to be on: the plan names no panel step,
 * or the PMIC identified and the panel step ran and read back. A PMIC that did
 * not identify leaves the rail unknown, which is not "on".
 */
bool panelRailUp(const Plan &plan, const Result &result);

using DelayMs = void (*)(uint32_t ms);

/**
 * Probe the PMIC, run every step of the plan in order, then apply the options.
 *
 * Nothing is written when the identity read fails. The options run after the
 * rails in this order: the battery voltage channel and gauge
 * (enableBatteryMonitor()), the TS pin as the plan says, the charge voltage
 * and then the charge current when the plan sets them, the backup charger, then
 * the power key
 * interrupt and one discarded readPowerKey(). That last read is the latch
 * clear: REG 49 holds the press that powered the board on, or the release
 * after the previous soft power off, and a first poll would otherwise report
 * a click nobody made on this boot (AXP2101.h, powerOff()).
 */
Result bringUp(HAL::AXP2101 &pmic, const Plan &plan, bool coldBoot, DelayMs delay);

/**
 * Switch one rail and read its enable bit back, up to STEP_ATTEMPTS times.
 * `millivolts` as in RailStep. True only when the read-back matches.
 */
bool switchRail(HAL::AXP2101 &pmic, Rail rail, bool on, uint16_t millivolts = 0);

/** One battery reading, each field valid only when its read succeeded. */
struct Battery {
  bool levelValid;
  uint8_t level;
  bool voltageValid;
  uint16_t millivolts;
  bool chargingValid;
  bool charging;
  bool vbusValid;
  bool vbus;
};

/**
 * Read the gauge, the battery voltage, the charge direction and VBUS good.
 *
 * The level is the E-gauge percentage, which the driver refuses with no
 * battery or with the gauge off. Charging is REG 01's CHARGING direction only:
 * standby and discharging both read as not charging.
 */
Battery readBattery(HAL::AXP2101 &pmic);

}  // namespace AxpPower
}  // namespace Furble

#endif
