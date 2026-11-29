#ifndef FURBLE_HAL_AXP2101_H
#define FURBLE_HAL_AXP2101_H

#include <cstdint>

#include "HalBus.h"

/*
 * X-Powers AXP2101 PMIC, the subset a non-M5 board needs.
 *
 * Source: X-Powers "AXP2101 Single Cell NVDC PMU with E-gauge" datasheet,
 * revision 1.0, 2021-05-31. Section numbers below refer to that document.
 * Boards that the board support library already drives (Core2 v1.1, CoreS3)
 * keep that path; this driver is for boards it does not know.
 *
 * VRTC (RTCLDO1) has no enable bit anywhere in the section 6.13 register map.
 * It stays on while either VBAT or the VBACKUP cell supplies the chip, and it
 * survives soft power off (section 6.5.4: in the off state every output except
 * RTCLDO is turned off). A GNSS backup pin fed from VRTC
 * therefore keeps its almanac when the GNSS main rail is switched off, and
 * powerOff() does not cut it. Rail deliberately has no VRTC member.
 */

namespace Furble {
namespace HAL {

class AXP2101 {
 public:
  /*
   * 7-bit TWSI address. Section 6.3 gives the default slave address as
   * 0x68/0x69 in 8-bit form, so 0x34 is that address shifted right by one.
   */
  static constexpr uint8_t ADDRESS = 0x34;

  /** Switchable outputs. VRTC is not one, see the header comment. */
  enum class Rail : uint8_t {
    DCDC1,
    DCDC2,
    DCDC3,
    DCDC4,
    DCDC5,
    ALDO1,
    ALDO2,
    ALDO3,
    ALDO4,
    BLDO1,
    BLDO2,
    CPUSLDO,
    DLDO1,
    DLDO2,
  };
  static constexpr uint8_t RAIL_COUNT = 14;

  /** Bit for Rail r in a protected-rail mask. */
  static constexpr uint16_t railBit(Rail r) {
    return static_cast<uint16_t>(1U << static_cast<uint8_t>(r));
  }

  /** Battery current direction, REG 01 bits 6:5 (section 6.13.2.2). */
  enum class Charge : uint8_t {
    STANDBY,
    CHARGING,
    DISCHARGING,
  };

  /**
   * Power key events latched in REG 49 bits 3:0 (section 6.13.2.44): short
   * press (bit 3), long press (bit 2), falling edge (bit 1) and rising edge
   * (bit 0). REG 41 bits 3:0 enable them one for one (section 6.13.2.41).
   */
  struct PowerKey {
    bool shortPress;
    bool longPress;
    bool falling;
    bool rising;
  };

  /**
   * @param protectedRails railBit() mask of outputs that setRail() must never
   * switch off, for example the rail feeding the SoC. There is no default:
   * every board states its mask, even when it is 0.
   */
  explicit AXP2101(RegisterBus &bus, uint16_t protectedRails)
      : m_Bus(bus), m_ProtectedRails(protectedRails) {}

  /**
   * True when the chip answers with the AXP2101 identity.
   *
   * REG 03 is not in the revision 1.0 register map. The 0x4A identity is the
   * value X-Powers' reference library XPowersLib checks.
   */
  bool probe(void);

  /** REG 00 bit 3, battery present (section 6.13.2.1). */
  bool batteryPresent(bool &present);

  /** REG 00 bit 5, VBUS good (section 6.13.2.1). */
  bool vbusGood(bool &good);

  /** REG 34/35, 14-bit VBAT in 1 mV steps (sections 6.10 and 6.13.2.30). */
  bool batteryVoltage(uint16_t &millivolts);

  /**
   * REG A4 fuel gauge percentage (section 6.13.2.88).
   *
   * Returns false without a battery or with the gauge disabled (REG 18 bit 3),
   * because the register then holds a stale or meaningless value.
   */
  bool batteryPercent(uint8_t &percent);

  /** REG 01 bits 6:5 (section 6.13.2.2). */
  bool chargeState(Charge &state);

  /**
   * Switch one output. Refuses to switch off a protected rail.
   *
   * Enable bits are REG 80 (DCDC, section 6.13.2.68) and REG 90/91 (LDO,
   * sections 6.13.2.75 and 6.13.2.76).
   */
  bool setRail(Rail rail, bool on);

  bool railEnabled(Rail rail, bool &on);

  /**
   * Set an ALDO1-4 or BLDO1-2 output voltage, 500 to 3500 mV in 100 mV steps
   * (REG 92-97, sections 6.13.2.77 to 6.13.2.82). Other rails return false.
   * Values between steps round down.
   */
  bool setLdoVoltage(Rail rail, uint16_t millivolts);

  /**
   * Charge a VBACKUP cell (REG 18 bit 2, section 6.12.2) and set its
   * termination voltage, 2600 to 3300 mV in 100 mV steps (REG 6A, section
   * 6.13.2.67). Enable only when a rechargeable cell is fitted.
   */
  bool setBackupCharge(bool enable, uint16_t millivolts = 3300);

  /**
   * Enable or disable all four power key event interrupts (REG 41 bits 3:0).
   *
   * All four bits are written together because section 6.12.1 sets a status
   * bit only when its enable bit is set, and section 6.13.2.41 leaves bits 1:0
   * at 0. Enabling bits 3:2 alone would leave PowerKey::falling and
   * PowerKey::rising latched never, so the API would promise two events the
   * part cannot deliver.
   *
   * Cost of the two edge interrupts: REG 49 bits are latches and the IRQ pin
   * carries their level, not an edge (sections 6.13.2.44 and 6.12.1), so one
   * latched bit holds the line asserted until readPowerKey() writes it back. A
   * board that wires the PMIC IRQ pin to a GPIO level interrupt or a wake input
   * re-enters its handler for as long as a bit stays set, and sees two
   * assertions per press, once as the key falls and once as it rises. Draining
   * REG 49 is therefore part of every entry, not a tidy-up after the first
   * one: a handler that returns with a bit still set runs again immediately,
   * and a wake-on-IRQ design counts two wake events per press. The alternative,
   * enabling only bits 3:2, has no edges to report.
   */
  bool enablePowerKeyIrq(bool enable);

  /**
   * Read and clear the latched power key events (REG 49, write 1 to clear).
   *
   * Only the four key bits are decoded and cleared (REG 49 bits 3:0); the
   * battery and VBUS bits stay for whoever else reads them. A field can only
   * be true if enablePowerKeyIrq() turned its bit on, see section 6.12.1.
   */
  bool readPowerKey(PowerKey &key);

  /**
   * Soft power off, REG 10 bit 0 (section 6.13.2.7). VRTC stays up.
   *
   * This does not drain REG 49. The press that reaches here has already latched
   * its falling edge and its short or long press there, and the release after
   * the rails drop latches a rising edge. If REG 49 survives soft power off,
   * as VRTC staying up allows, the next boot's readPowerKey() reports that
   * release as a phantom rising edge of a press nobody made on this boot. A
   * board that powers off from the key should clear REG 49 first, or ignore the
   * first read after boot.
   */
  bool powerOff(void);

  /*
   * Charger, converter and monitor setup added by plan 401. Each register
   * below was read in revision 1.0 and again in revision 1.4 (2022-10-13,
   * <https://raw.githubusercontent.com/eggfly/AXP2101/main/AXP2101_Datasheet_V1.4.pdf>),
   * the newest copy found. Where the two differ the driver follows 1.4 and
   * says so.
   */

  /**
   * REG 62 bits 4:0, constant current charge limit (section 6.13.2.60): 25 mA
   * per code to 200 mA (codes 4 to 8), then 100 mA per code to 1000 mA (code
   * 16). Codes 1 to 3 and above 16 are reserved, and the reset value is set by
   * eFuse, so a board must write the limit its cell takes. 100 to 1000 mA;
   * values between steps round down. Identical in revisions 1.0 and 1.4.
   */
  bool setChargeCurrent(uint16_t milliamps);

  /**
   * Set the DCDC3 (REG 84, section 6.13.2.72) or DCDC4 (REG 85, section
   * 6.13.2.73) output voltage, bits 6:0, and keep bit 7. Other rails return
   * false, and so does a protected rail: a rail the board cannot lose keeps the
   * voltage the eFuse gave it. Values between steps round down.
   *
   * DCDC3: 500 to 1200 mV in 10 mV steps (codes 0 to 70), then 1220 to 1540 mV
   * in 20 mV steps (codes 71 to 87). Revision 1.0 also lists 1600 to 3400 mV in
   * 100 mV steps, and is not self-consistent there: it says 19 steps from
   * 1011000 (1.60 V), which ends at code 106, but labels 1101011 (code 107)
   * 3.40 V and reserves from 1101100. Revision 1.4, whose history entry reads
   * "Update description of DCDC3", marks codes 88 and above reserved and its
   * feature list and electrical table end the range at 1.54 V. The driver
   * follows 1.4 and refuses anything above 1540 mV. A board that needs DCDC3
   * at 3.3 V (an early T-Watch S3 GNSS rail) has to settle that against the
   * part first; see docs/components/axp2101.md.
   *
   * DCDC4: 500 to 1200 mV in 10 mV steps (codes 0 to 70), then 1220 to 1840 mV
   * in 20 mV steps (codes 71 to 102). Identical in revisions 1.0 and 1.4.
   */
  bool setDcdcVoltage(Rail rail, uint16_t millivolts);

  /**
   * Detach the TS pin from the charger: REG 50 bit 4 = 1 ("TS pin is the
   * external fixed input and doesn't affect the charger") and bits 3:2 = 00
   * (TS current source off), section 6.13.2.46, then REG 30 bit 1 = 0 (TS ADC
   * channel off), section 6.13.2.29. REG 50 bits 4:2 reset from eFuse, so the
   * driver cannot assume either state. Neither revision says what the charger
   * does with an open TS in thermistor mode; XPowersLib and the LilyGO
   * examples detach TS on boards without a thermistor and report that the part
   * otherwise refuses to charge, which is vendor code, UNVERIFIED here. Only
   * for a board with no battery NTC on TS.
   */
  bool disableTsPin(void);

  /**
   * Enable the battery voltage ADC channel (REG 30 bit 0, section 6.13.2.29)
   * and the fuel gauge (REG 18 bit 3, section 6.13.2.14). Both reset to 1, so
   * this only undoes a previous owner that cleared them. batteryVoltage()
   * reads REG 34/35 and batteryPercent() refuses with the gauge off.
   */
  bool enableBatteryMonitor(void);

  /*
   * Charger voltage and TS measurement, added by plan 394. Read in revision
   * 1.4 (2022-10-13); revision 1.0 has the same bit layout for both.
   */

  /**
   * REG 64 bits 2:0, the constant voltage charge target (section 6.13.2.62):
   * 001 4.0 V, 010 4.1 V, 011 4.2 V, 100 4.35 V, 101 4.4 V. Bits 7:3 are kept.
   * Code 000 (5.0 V) and the reserved codes 11X are refused, as is any value
   * between steps: a charge target is never rounded. The register resets on a
   * PMIC power-on reset only ("POR", reset 011b), so a value a previous
   * firmware wrote survives an ESP32 reset and a board must write its own.
   */
  bool setChargeVoltage(uint16_t millivolts);

  /**
   * Enable the TS ADC channel (REG 30 bit 1, section 6.13.2.29), the battery
   * thermistor measurement. It resets to 1, so this undoes a previous owner
   * that cleared it, as a TS detach does. REG 50, the TS function select and
   * current source, is left as the eFuse set it: the AXP2101 protects the
   * battery temperature only with REG 50 bit 4 at 0 (section 6.7.4.4).
   */
  bool enableTsMeasure(void);

 private:
  RegisterBus &m_Bus;
  const uint16_t m_ProtectedRails;
};

}  // namespace HAL
}  // namespace Furble

#endif
