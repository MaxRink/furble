#ifndef FURBLE_BATTERY_ADC_H
#define FURBLE_BATTERY_ADC_H

#include <cstdint>

/**
 * Battery voltage from a resistor divider read by an ADC.
 *
 * The T-Deck and T-Deck Plus route the cell through a 2:1 divider to GPIO4.
 * The pin is a vendor fact (LilyGo T-Deck wiki and T-Deck utilities.h
 * BAT_ADC_PIN), while the 2:1 ratio comes from the vendor example
 * `readAdcVoltage(BAT_ADC_PIN) * 2` in T-Deck examples/UnitTest/utilities.h
 * (plans/387-lilygo-family-port.md S10). It is a vendor-example value, not a
 * datasheet or schematic fact, and stays UNVERIFIED until a bench measurement.
 *
 * Only voltage is decoded. The divider carries no charge-status signal and no
 * percentage curve is invented here: level, current and charging stay false in
 * the board row, so the Low battery and Auto off policies stay off.
 */
namespace Furble {
namespace BatteryAdc {

/** The vendor example's 2:1 divider multiplier. UNVERIFIED on the bench. */
constexpr uint32_t DIVIDER_MULTIPLIER = 2;

/** Decode a calibrated pin reading in millivolts to battery millivolts. */
constexpr uint16_t decodeMillivolts(uint16_t pinMillivolts) {
  return static_cast<uint16_t>(static_cast<uint32_t>(pinMillivolts) * DIVIDER_MULTIPLIER);
}

/**
 * Testable ADC port seam. The firmware supplies an ESP-IDF oneshot/calibration
 * adapter; tests and the simulator use a plain double.
 */
class Port {
 public:
  virtual ~Port() = default;

  /** Read the divider pin in calibrated millivolts. False on a driver error. */
  virtual bool readMillivolts(uint16_t &millivolts) = 0;
};

/**
 * Read one battery voltage through `port`. On failure returns false and leaves
 * `batteryMillivolts` untouched.
 */
inline bool readMillivolts(Port &port, uint16_t &batteryMillivolts) {
  uint16_t pinMillivolts = 0;
  if (!port.readMillivolts(pinMillivolts)) {
    return false;
  }
  batteryMillivolts = decodeMillivolts(pinMillivolts);
  return true;
}

}  // namespace BatteryAdc
}  // namespace Furble

#endif
