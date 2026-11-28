#ifndef FURBLE_HAL_TCA9554_H
#define FURBLE_HAL_TCA9554_H

#include <cstdint>

#include "HalBus.h"

/*
 * Texas Instruments TCA9554 8-bit I2C IO expander.
 *
 * Source: TI "TCA9554 Low Voltage 8-Bit I2C and SMBus Low-Power I/O Expander
 * With Interrupt Output and Configuration Registers", SCPS233E, March 2012,
 * revised February 2017. Section numbers below refer to that document.
 *
 * Address byte 0100 A2 A1 A0, so 7-bit addresses 0x20 to 0x27 (section 8.6.1,
 * Table 2). Command bytes 0x00 input, 0x01 output, 0x02 polarity inversion,
 * 0x03 configuration (section 8.6.2, Table 3). A configuration bit of 1 is an
 * input with a 100 kOhm pull-up to VCC, 0 an output (sections 8.3.1 and
 * 8.6.3, Table 7). Power-up defaults: output 0xFF, polarity 0x00,
 * configuration 0xFF, so every pin starts as an input (Table 3).
 *
 * The command byte does not auto-increment (sections 8.6.3.1.1 and
 * 8.6.3.1.2): a multi-byte write stores the last byte and a multi-byte read
 * repeats the same register. Every access here is one byte.
 *
 * Every call is a read-modify-write of the live register, so the driver holds
 * no cache that a power cycle could invalidate. A read of the input register
 * also clears INT (section 8.3.2).
 */

namespace Furble {
namespace HAL {

class TCA9554 {
 public:
  /** A2 A1 A0 all low; up to 0x27 (section 8.6.1, Table 2). */
  static constexpr uint8_t ADDRESS_BASE = 0x20;
  static constexpr uint8_t PIN_COUNT = 8;

  explicit TCA9554(RegisterBus &bus) : m_Bus(bus) {}

  /** Configure pin as an input (high impedance with the 100 kOhm pull-up). */
  bool setInput(uint8_t pin);

  /**
   * Configure pin as an output driving level.
   *
   * The output register is written before the direction, so the pin never
   * drives the power-up output level (1, Table 5) for a moment. That matters
   * for an active-low reset such as a GNSS RESET line.
   */
  bool setOutput(uint8_t pin, bool level);

  /** Change the level of a pin already configured as an output. */
  bool write(uint8_t pin, bool level);

  /**
   * Read the pin level from the input register. The input register reflects
   * every pin, output or input (section 8.6.3), and an input pin with its
   * polarity bit set reads inverted (Table 6).
   */
  bool read(uint8_t pin, bool &level);

  /** Set or clear the polarity inversion of an input pin (Table 6). */
  bool setPolarity(uint8_t pin, bool inverted);

 private:
  RegisterBus &m_Bus;
};

}  // namespace HAL
}  // namespace Furble

#endif
