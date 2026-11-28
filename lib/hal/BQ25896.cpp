#include "BQ25896.h"

namespace Furble {
namespace HAL {

namespace {
// Register addresses, TI SLUSC76C (revised May 2018), section 9.4 Register
// Maps: REG00 section 9.4.1, REG02 9.4.3, REG04 9.4.5, REG06 9.4.7, REG07
// 9.4.8, REG09 9.4.10, REG0B 9.4.12, REG0C 9.4.13, REG0E 9.4.15 (the first of
// the five monitor registers, REG0E to REG12, sections 9.4.15 to 9.4.19) and
// REG14 9.4.21.
constexpr uint8_t REG_INPUT_LIMIT = 0x00;
constexpr uint8_t REG_ADC_CONTROL = 0x02;
constexpr uint8_t REG_CHARGE_CURRENT = 0x04;
constexpr uint8_t REG_CHARGE_VOLTAGE = 0x06;
constexpr uint8_t REG_TIMER_CONTROL = 0x07;
constexpr uint8_t REG_BATFET_CONTROL = 0x09;
constexpr uint8_t REG_STATUS = 0x0B;
constexpr uint8_t REG_FAULT = 0x0C;
constexpr uint8_t REG_MONITOR_FIRST = 0x0E;
constexpr uint8_t REG_PART_INFO = 0x14;

// REG00 Table 6: IINLIM bits 5:0, offset 100 mA, 50 mA per code.
constexpr uint8_t IINLIM_MASK = 0x3F;
// REG02 Table 8: CONV_START bit 7, CONV_RATE bit 6, FORCE_DPDM bit 1.
constexpr uint8_t CONV_START = 1U << 7;
constexpr uint8_t CONV_RATE = 1U << 6;
constexpr uint8_t FORCE_DPDM = 1U << 1;
// REG04 Table 10: ICHG bits 6:0, 64 mA per code.
constexpr uint8_t ICHG_MASK = 0x7F;
// REG06 Table 12: VREG bits 7:2, offset 3840 mV, 16 mV per code.
constexpr uint8_t VREG_MASK = 0xFC;
// REG07 Table 13: WATCHDOG bits 5:4.
constexpr uint8_t WATCHDOG_MASK = 0x30;
// REG09 Table 15: FORCE_ICO bit 7, BATFET_DIS bit 5, BATFET_DLY bit 3,
// PUMPX_UP bit 1, PUMPX_DN bit 0.
constexpr uint8_t FORCE_ICO = 1U << 7;
constexpr uint8_t BATFET_DIS = 1U << 5;
constexpr uint8_t BATFET_DLY = 1U << 3;
constexpr uint8_t PUMPX_UP = 1U << 1;
constexpr uint8_t PUMPX_DN = 1U << 0;
// REG0B Table 17: VBUS_STAT bits 7:5, CHRG_STAT bits 4:3, PG_STAT bit 2,
// VSYS_STAT bit 0.
constexpr uint8_t PG_STAT = 1U << 2;
constexpr uint8_t VSYS_STAT = 1U << 0;
// REG14 Table 26: PN bits 5:3 = 000 for bq25896, DEV_REV bits 1:0 = 10.
constexpr uint8_t PN_MASK = 0x38;
constexpr uint8_t DEV_REV_MASK = 0x03;
constexpr uint8_t DEV_REV = 0x02;

BQ25896::VbusStatus vbusStatus(uint8_t status) {
  switch ((status >> 5) & 0x07U) {
    case 0x0:
      return BQ25896::VbusStatus::NO_INPUT;
    case 0x1:
      return BQ25896::VbusStatus::USB_HOST_SDP;
    case 0x2:
      return BQ25896::VbusStatus::ADAPTER;
    case 0x7:
      return BQ25896::VbusStatus::OTG;
    default:
      // Section 9.4.12 lists 000, 001, 010 and 111 only.
      return BQ25896::VbusStatus::UNKNOWN;
  }
}

BQ25896::NtcFault ntcFault(uint8_t fault) {
  switch (fault & 0x07U) {
    case 0x0:
      return BQ25896::NtcFault::NORMAL;
    case 0x2:
      return BQ25896::NtcFault::WARM;
    case 0x3:
      return BQ25896::NtcFault::COOL;
    case 0x5:
      return BQ25896::NtcFault::COLD;
    case 0x6:
      return BQ25896::NtcFault::HOT;
    default:
      // Section 9.4.13 lists 000, 010, 011, 101 and 110 only.
      return BQ25896::NtcFault::UNKNOWN;
  }
}

BQ25896::Faults faults(uint8_t fault) {
  BQ25896::Faults f = {};
  f.watchdog = (fault & 0x80U) != 0;
  f.boost = (fault & 0x40U) != 0;
  f.charge = static_cast<BQ25896::ChargeFault>((fault >> 4) & 0x03U);
  f.battery = (fault & 0x08U) != 0;
  f.ntc = ntcFault(fault);
  return f;
}
}  // namespace

bool BQ25896::probe(void) {
  uint8_t info = 0;
  return m_Bus.read8(REG_PART_INFO, info) && ((info & PN_MASK) == 0)
         && ((info & DEV_REV_MASK) == DEV_REV);
}

bool BQ25896::disableWatchdog(void) {
  return m_Bus.update8(REG_TIMER_CONTROL, WATCHDOG_MASK, 0);
}

bool BQ25896::watchdogDisabled(bool &disabled) {
  uint8_t timer = 0;
  if (!m_Bus.read8(REG_TIMER_CONTROL, timer)) {
    return false;
  }
  disabled = (timer & WATCHDOG_MASK) == 0;
  return true;
}

bool BQ25896::hostModeHeld(void) {
  // Section 9.3.1: an expiry would revert the value about to be written, so a
  // setter only writes while WATCHDOG reads 00.
  bool disabled = false;
  return watchdogDisabled(disabled) && disabled;
}

bool BQ25896::setInputCurrentLimit(uint16_t milliamps) {
  if ((milliamps < 100) || (milliamps > 3250) || !hostModeHeld()) {
    return false;
  }
  const uint8_t code = static_cast<uint8_t>((milliamps - 100) / 50);
  return m_Bus.update8(REG_INPUT_LIMIT, IINLIM_MASK, code);
}

bool BQ25896::setChargeCurrent(uint16_t milliamps) {
  if (((milliamps > 0) && (milliamps < 64)) || (milliamps > 3008) || !hostModeHeld()) {
    return false;
  }
  const uint8_t code = static_cast<uint8_t>(milliamps / 64);
  return m_Bus.update8(REG_CHARGE_CURRENT, ICHG_MASK, code);
}

bool BQ25896::setChargeVoltage(uint16_t millivolts) {
  if ((millivolts < 3840) || (millivolts > 4608) || !hostModeHeld()) {
    return false;
  }
  const uint8_t code = static_cast<uint8_t>((millivolts - 3840) / 16);
  return m_Bus.update8(REG_CHARGE_VOLTAGE, VREG_MASK, static_cast<uint8_t>(code << 2));
}

bool BQ25896::startConversion(bool continuous) {
  // FORCE_DPDM is in the mask and 0 in the value, so a read-modify-write that
  // catches an input detection in progress does not start another one.
  return m_Bus.update8(REG_ADC_CONTROL, CONV_START | CONV_RATE | FORCE_DPDM,
                       continuous ? CONV_RATE : CONV_START);
}

bool BQ25896::stopConversion(void) {
  // CONV_START reads 1 while a conversion runs (Table 8), so it is in the mask
  // and written 0: a write-back of 1 with CONV_RATE cleared would start a
  // one-shot conversion.
  return m_Bus.update8(REG_ADC_CONTROL, CONV_START | CONV_RATE | FORCE_DPDM, 0);
}

bool BQ25896::conversionBusy(bool &busy) {
  uint8_t control = 0;
  if (!m_Bus.read8(REG_ADC_CONTROL, control)) {
    return false;
  }
  busy = (control & CONV_START) != 0;
  return true;
}

bool BQ25896::readMonitor(Monitor &monitor) {
  uint8_t raw[5] = {};
  if (!m_Bus.read(REG_MONITOR_FIRST, raw, sizeof(raw))) {
    return false;
  }
  Monitor m = {};
  m.thermalRegulation = (raw[0] & 0x80U) != 0;
  m.batteryMv = static_cast<uint16_t>(2304 + 20 * (raw[0] & 0x7FU));
  m.systemMv = static_cast<uint16_t>(2304 + 20 * (raw[1] & 0x7FU));
  m.tsCode = static_cast<uint8_t>(raw[2] & 0x7FU);
  m.vbusPresent = (raw[3] & 0x80U) != 0;
  m.vbusMv = static_cast<uint16_t>(2600 + 100 * (raw[3] & 0x7FU));
  m.chargeMa = static_cast<uint16_t>(50 * (raw[4] & 0x7FU));
  monitor = m;
  return true;
}

bool BQ25896::readStatus(Status &status) {
  uint8_t value = 0;
  if (!m_Bus.read8(REG_STATUS, value)) {
    return false;
  }
  status.vbus = vbusStatus(value);
  status.charge = static_cast<ChargeStatus>((value >> 3) & 0x03U);
  status.powerGood = (value & PG_STAT) != 0;
  status.vsysRegulation = (value & VSYS_STAT) != 0;
  return true;
}

bool BQ25896::readFaults(Faults &latched, Faults &present) {
  uint8_t first = 0;
  uint8_t second = 0;
  if (!m_Bus.read8(REG_FAULT, first) || !m_Bus.read8(REG_FAULT, second)) {
    return false;
  }
  latched = faults(first);
  present = faults(second);
  return true;
}

bool BQ25896::shipMode(bool delayed) {
  uint8_t status = 0;
  if (!m_Bus.read8(REG_STATUS, status)) {
    return false;
  }
  if (((status & PG_STAT) != 0) || (vbusStatus(status) != VbusStatus::NO_INPUT)) {
    return false;
  }
  // FORCE_ICO, PUMPX_UP and PUMPX_DN are commands that read 1 while they run
  // (Table 15), so they are written 0 rather than written back.
  return m_Bus.update8(REG_BATFET_CONTROL,
                       FORCE_ICO | BATFET_DIS | BATFET_DLY | PUMPX_UP | PUMPX_DN,
                       static_cast<uint8_t>(BATFET_DIS | (delayed ? BATFET_DLY : 0)));
}

}  // namespace HAL
}  // namespace Furble
