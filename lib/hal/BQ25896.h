#ifndef FURBLE_HAL_BQ25896_H
#define FURBLE_HAL_BQ25896_H

#include <cstdint>

#include "HalBus.h"

/*
 * Texas Instruments BQ25896 single-cell charger, the subset a board needs.
 *
 * Source: TI "bq25896 I2C Controlled Single Cell 3-A Fast Charger with
 * MaxCharge Technology for High Input Voltage and Adjustable Voltage USB
 * On-the-Go Boost Mode", SLUSC76C, July 2015, revised May 2018. Section numbers
 * below refer to that document. The register map is section 9.4 (pages 32 to
 * 48), one register per subsection, 9.4.1 REG00 to 9.4.21 REG14.
 *
 * Watchdog. The part starts in default mode after power-on reset. Any write
 * moves it to host mode and starts the I2C watchdog, 40 s by default (REG07
 * bits 5:4, section 9.4.8). When it expires the part returns to default mode
 * and every register reloads its default except IINLIM, VINDPM, VINDPM_OS,
 * BATFET_RST_EN, BATFET_DLY and BATFET_DIS (section 9.3.1, page 31). ICHG and
 * VREG are not in that list, so a missed watchdog silently restores 2048 mA
 * charge current (REG04, section 9.4.5) and 4.208 V (REG06, section 9.4.7).
 * This driver disables the watchdog (WATCHDOG = 00) rather than exposing a
 * kick. A kick needs a periodic writer that never misses 40 s across sleep,
 * a long BLE operation or a stalled task, and its failure is silent and lands
 * on the unsafe values for a small cell. With the watchdog off the host values
 * hold until power-on reset or REG_RST. The cost is that a hung host no longer
 * falls back to default mode, and default mode is the setting the board is
 * trying to leave. Call disableWatchdog() first: the write that starts host
 * mode starts the timer, so the next write must be the one that stops it.
 *
 * The order is enforced. setInputCurrentLimit(), setChargeCurrent() and
 * setChargeVoltage() read REG07 first and refuse, writing nothing, unless
 * WATCHDOG reads 00. ICHG and VREG are what an expiry reverts; IINLIM survives
 * one (section 9.3.1) but is gated too, so one rule covers every charge
 * setter. A charger power-on reset, for example a battery swap with no input,
 * reloads every default and re-enters default mode with the watchdog at 40 s.
 * WATCHDOG_FAULT (REG0C bit 7) reads 1 only in default mode (section 9.3.1).
 * A board backend therefore re-checks periodically, with watchdogDisabled()
 * or readFaults(), and when the part is back in default mode calls
 * disableWatchdog() and re-applies its settings.
 *
 * TS pin. Charging is qualified by the battery thermistor on TS (section
 * 9.2.7.5, JEITA). REG00 to REG14 hold no bit that disconnects TS from the
 * charger, so a board must bias TS with its thermistor network; an open or
 * unbiased TS reports NTC_FAULT and suspends charging (REG0C bits 2:0, section
 * 9.4.13). readFaults() decodes that field so the cause is visible.
 *
 * No retries. Every call is one read-modify-write or one read, and a false
 * return means a transfer failed. The calls are idempotent, so the caller owns
 * any retry. Section 9.2.16.6 says an undefined register address is answered
 * with a NACK, which reaches the caller the same way.
 */

namespace Furble {
namespace HAL {

class BQ25896 {
 public:
  /** 7-bit address 6BH, section 9.4 Register Maps, page 32. */
  static constexpr uint8_t ADDRESS = 0x6B;

  /** REG0B bits 7:5, section 9.4.12. Codes the table does not list are UNKNOWN. */
  enum class VbusStatus : uint8_t {
    NO_INPUT,
    USB_HOST_SDP,
    ADAPTER,
    OTG,
    UNKNOWN,
  };

  /** REG0B bits 4:3, section 9.4.12. */
  enum class ChargeStatus : uint8_t {
    NOT_CHARGING,
    PRE_CHARGE,
    FAST_CHARGING,
    DONE,
  };

  /** REG0C bits 5:4, section 9.4.13. */
  enum class ChargeFault : uint8_t {
    NORMAL,
    INPUT,
    THERMAL_SHUTDOWN,
    SAFETY_TIMER,
  };

  /** REG0C bits 2:0, section 9.4.13. Codes the table does not list are UNKNOWN. */
  enum class NtcFault : uint8_t {
    NORMAL,
    WARM,
    COOL,
    COLD,
    HOT,
    UNKNOWN,
  };

  struct Status {
    VbusStatus vbus;
    ChargeStatus charge;
    bool powerGood;       // PG_STAT, bit 2
    bool vsysRegulation;  // VSYS_STAT, bit 0: battery below SYS_MIN
  };

  struct Faults {
    bool watchdog;  // WATCHDOG_FAULT, bit 7
    bool boost;     // BOOST_FAULT, bit 6
    ChargeFault charge;
    bool battery;  // BAT_FAULT, bit 3: BATOVP
    NtcFault ntc;
  };

  /**
   * Battery monitor registers REG0E to REG12 (sections 9.4.15 to 9.4.19).
   *
   * Every field is the last completed conversion. Before the first conversion
   * the registers hold their reset value, 0000000, which decodes to the offset
   * (2304 mV, 2600 mV, 0 mA), not to a measurement.
   */
  struct Monitor {
    uint16_t batteryMv;      // REG0E BATV, 2304 mV + 20 mV per code
    uint16_t systemMv;       // REG0F SYSV, 2304 mV + 20 mV per code
    uint8_t tsCode;          // REG10 TSPCT, 21 % + 0.465 % of REGN per code
    uint16_t vbusMv;         // REG11 VBUSV, 2600 mV + 100 mV per code
    uint16_t chargeMa;       // REG12 ICHGR, 50 mA per code
    bool vbusPresent;        // REG11 VBUS_GD, bit 7
    bool thermalRegulation;  // REG0E THERM_STAT, bit 7
  };

  explicit BQ25896(RegisterBus &bus) : m_Bus(bus) {}

  /**
   * True when REG14 reads part number 000 (bits 5:3) and device revision 10b
   * (bits 1:0), the two values section 9.4.21 gives for this part. Bit 2 is
   * left out: Figure 45 shows it reset to 0 and Table 26 calls 1 the default.
   * A later silicon revision fails the probe on purpose, so an unknown part is
   * not driven with this register map. REG14 bit 7 is REG_RST; the probe only
   * reads.
   */
  bool probe(void);

  /** REG07 bits 5:4 = 00, section 9.4.8. Keeps the other REG07 bits. */
  bool disableWatchdog(void);

  /** True in `disabled` when REG07 bits 5:4 read 00 (section 9.4.8). */
  bool watchdogDisabled(bool &disabled);

  /**
   * REG00 bits 5:0 IINLIM, 100 to 3250 mA in 50 mA steps (section 9.4.1).
   * Values between steps round down. EN_HIZ and EN_ILIM are kept.
   *
   * The effective limit is the lower of this value and the ILIM pin, and the
   * part rewrites IINLIM itself after input source detection, so a later
   * plug-in can replace the value set here. Refused unless the watchdog is
   * disabled.
   */
  bool setInputCurrentLimit(uint16_t milliamps);

  /**
   * REG04 bits 6:0 ICHG, 0 to 3008 mA in 64 mA steps (section 9.4.5).
   *
   * 0 is the datasheet's charge disable. Values from 1 to 63 mA are refused
   * rather than rounded down to that disable; other values between steps round
   * down. EN_PUMPX (bit 7) is kept. Refused unless the watchdog is disabled.
   */
  bool setChargeCurrent(uint16_t milliamps);

  /**
   * REG06 bits 7:2 VREG, 3840 to 4608 mV in 16 mV steps (section 9.4.7).
   * Values between steps round down. BATLOWV and VRECHG are kept. Refused
   * unless the watchdog is disabled.
   */
  bool setChargeVoltage(uint16_t millivolts);

  /**
   * Start the battery monitor (REG02, section 9.4.3; section 9.2.8).
   *
   * One shot sets CONV_START with CONV_RATE 0; the part clears CONV_START when
   * the result is ready, at most tCONV = 1000 ms later (section 8.6, page 12).
   * Continuous sets CONV_RATE, and a result arrives every second until
   * stopConversion(). In battery-only mode the monitor runs only while VBAT is
   * above SYS_MIN (section 9.2.8). FORCE_DPDM (bit 1) is written 0, so a read
   * that catches it set does not restart input detection.
   */
  bool startConversion(bool continuous);

  /** Clear CONV_RATE and CONV_START (REG02 bits 6 and 7): one-shot mode, nothing started. */
  bool stopConversion(void);

  /**
   * REG02 bit 7 CONV_START. True while a conversion or input detection runs.
   * Poll this after a one-shot start instead of waiting a fixed time: tCONV
   * is a maximum, and the bit is the documented level.
   */
  bool conversionBusy(bool &busy);

  /** One five-byte read of REG0E to REG12. REG0C, which refuses multi-read, is outside it. */
  bool readMonitor(Monitor &monitor);

  /** REG0B, section 9.4.12. */
  bool readStatus(Status &status);

  /**
   * REG0C, read twice as section 9.2.9.3 requires: the first read returns the
   * faults latched since the last read, the second the present state. REG0C
   * does not support multi-read (section 9.2.16.7), so these are two single
   * reads. NTC_FAULT always reports the live TS condition.
   */
  bool readFaults(Faults &latched, Faults &present);

  /**
   * BATFET off, ship mode (REG09 bit 5 BATFET_DIS, section 9.4.10).
   *
   * delayed sets BATFET_DLY (bit 3) in the same write, so the BATFET opens
   * tSM_DLY, 10 to 15 s, later (section 8.6, page 12) and the host can finish
   * first. Refused while REG0B reports an input (PG_STAT or a non-zero
   * VBUS_STAT): adapter plug-in is one of the exits section 9.2.10.2 lists, and
   * with an input present the system stays supplied through the converter, so
   * the call cannot power the device off. FORCE_ICO (bit 7), PUMPX_UP (bit 1)
   * and PUMPX_DN (bit 0) are written 0.
   */
  bool shipMode(bool delayed);

 private:
  /** watchdogDisabled() that folds a failed read into a refusal. */
  bool hostModeHeld(void);

  RegisterBus &m_Bus;
};

}  // namespace HAL
}  // namespace Furble

#endif
