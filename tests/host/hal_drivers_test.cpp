// Register-level coverage for the pure chip drivers in lib/hal.
//
// Every expected register, bit and command byte below is taken from the
// datasheet cited in the driver header, not from the driver, so a typo in a
// driver constant fails here:
//
//   AXP2101  X-Powers AXP2101 datasheet revision 1.0, sections 6.12.1 and
//            6.13.2
//   BQ27220  TI SLUUBD4A, revised November 2022, sections 2.1 to 2.21, 5.3 and
//            Tables 2-1 and 2-6
//   XL9555   XINLUDA XL9535/XL9555 datasheet Rev 2.3, section 9.2
//   SX1262   Semtech DS.SX1261-2.W.APP Rev 2.2, sections 8.1, 9.3, 13.1.1 and
//            Table 8-2
//   BQ25896  TI SLUSC76C, revised May 2018, sections 9.2.9.3, 9.2.16.7, 9.3.1
//            and 9.4.1 to 9.4.21
//   TCA8418  TI SCPS215G, revised June 2018, sections 8.3.1, 8.6.2 and 8.6.4,
//            Tables 1 to 9
//   TCA9554  TI SCPS233E, revised February 2017, section 8.6, Tables 2 to 7
//   CST9217  Hynitron CST9217 V1.0, sections 10.2, 10.4 and 10.5, plus the
//            vendor register protocol of SensorLib TouchDrvCST92xx at commit
//            93d109d3, which no Hynitron document states
//
// The new AXP2101 registers (REG 30, 50, 62, 84 and 85) are pinned from
// revision 1.4 as well as 1.0, and where the two differ (REG 84) from 1.4.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "AXP2101.h"
#include "BQ25896.h"
#include "BQ27220.h"
#include "CST9217.h"
#include "GT911.h"
#include "SX1262.h"
#include "TCA8418.h"
#include "TCA9554.h"
#include "XL9555.h"

using Furble::HAL::AXP2101;
using Furble::HAL::BQ25896;
using Furble::HAL::BQ27220;
using Furble::HAL::CST9217;
using Furble::HAL::GT911;
using Furble::HAL::RegisterBus;
using Furble::HAL::SX1262;
using Furble::HAL::TCA8418;
using Furble::HAL::TCA9554;
using Furble::HAL::XL9555;

namespace {

int g_Failures = 0;
int g_Checks = 0;

void check(bool condition, const std::string &message) {
  g_Checks++;
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

/**
 * How a part maps the bytes of one transfer onto its register file.
 *
 * The fake honours each part's own addressing rule instead of walking up the
 * register file, because a linear walk answers bytes the silicon cannot:
 *
 * LINEAR     the next register holds the next byte. The AXP2101 reads REG 34
 *            and 35 as one 16-bit value (section 6.13.2.30).
 * WORD       one standard command is a 16-bit word whose code is even, and the
 *            command pointer stays inside that word (BQ27220 section 2.1,
 *            Table 2-1).
 * PORT_PAIR  the address pointer walks a 16-bit port pair and wraps back
 *            inside it (XL9555 section 9.2.1, Table 6), so 0x03 then 0x02, not
 *            0x03 then 0x04.
 * FIXED      the command byte never increments (TCA9554 sections 8.6.3.1.1
 *            and 8.6.3.1.2): every byte of a transfer is the same register,
 *            and a write keeps only the last byte. A driver that relies on a
 *            multi-byte access here is a misuse.
 */
enum class AddressMode {
  LINEAR,
  WORD,
  PORT_PAIR,
  FIXED,
};

/** Two hex digits, so an event names a register the way the test reads it. */
std::string hex(uint8_t value) {
  constexpr char DIGITS[] = "0123456789ABCDEF";
  std::string out;
  out.push_back(DIGITS[value >> 4]);
  out.push_back(DIGITS[value & 0x0FU]);
  return out;
}

/**
 * Register file with one interleaved event log.
 *
 * `events` records every transfer and every pacing wait in the order the driver
 * issued them, as FakeRadio does: "read 08 2", "delay 66", "read 0A 2". A case
 * can then assert where a wait sits, not only that one happened. Separate read
 * and delay logs cannot: a driver that spends all four gaps before the first
 * packet, or drops the gap before the last, fills them the same way as a
 * correct one.
 *
 * `writes` stays as a total for the cases that only ask whether anything was
 * written. `misuses` collects every transfer the part's addressing rule cannot
 * serve, such as an odd BQ27220 command code or a read that would have to leave
 * a 16-bit pair; a passing case asserts it stays empty.
 */
class FakeBus final: public RegisterBus {
 public:
  explicit FakeBus(AddressMode mode = AddressMode::LINEAR) : m_Mode(mode) {}

  std::map<uint8_t, uint8_t> regs;
  std::vector<std::pair<uint8_t, uint8_t>> writes;
  std::vector<std::string> events;
  std::vector<std::string> misuses;
  bool fail = false;
  // Index of the one transfer that NACKs, counting reads and writes from 0, or
  // -1 for none. Lets a case fail the second packet of a sequence.
  int failAt = -1;
  // Registers a part refuses to serve inside a multi-byte transfer (BQ25896
  // REG0C, section 9.2.16.7). Touching one with length > 1 is a misuse.
  std::set<uint8_t> singleByte;
  // Values a single-byte read of a register returns in turn before it falls
  // back to `regs`, for latches that change between reads (BQ25896 REG0C,
  // section 9.2.9.3).
  std::map<uint8_t, std::deque<uint8_t>> script;

  bool read(uint8_t reg, uint8_t *data, size_t length) override {
    if (refuse()) {
      return false;
    }
    note(reg, length);
    events.push_back("read " + hex(reg) + ' ' + std::to_string(length));
    auto queued = script.find(reg);
    if ((length == 1) && (queued != script.end()) && !queued->second.empty()) {
      data[0] = queued->second.front();
      queued->second.pop_front();
      return true;
    }
    for (size_t i = 0; i < length; i++) {
      data[i] = regs[address(reg, i)];
    }
    return true;
  }

  bool write(uint8_t reg, const uint8_t *data, size_t length) override {
    if (refuse()) {
      return false;
    }
    note(reg, length);
    events.push_back("write " + hex(reg) + ' ' + std::to_string(length));
    for (size_t i = 0; i < length; i++) {
      const uint8_t r = address(reg, i);
      regs[r] = data[i];
      writes.emplace_back(r, data[i]);
    }
    return true;
  }

  void delayUs(uint32_t us) override { events.push_back("delay " + std::to_string(us)); }

  /** Transfers attempted so far, the index the next one gets for failAt. */
  int transfers(void) const { return m_Transfers; }

 private:
  bool refuse(void) {
    const int index = m_Transfers++;
    return fail || (index == failAt);
  }

  /** Register that holds byte `i` of a transfer started at `reg`. */
  uint8_t address(uint8_t reg, size_t i) const {
    switch (m_Mode) {
      case AddressMode::WORD:
        return static_cast<uint8_t>((reg & 0xFEU) + (i % 2));
      case AddressMode::PORT_PAIR:
        return static_cast<uint8_t>((i % 2) == 0 ? reg : (reg ^ 0x01U));
      case AddressMode::FIXED:
        return reg;
      case AddressMode::LINEAR:
      default:
        return static_cast<uint8_t>(reg + i);
    }
  }

  void note(uint8_t reg, size_t length) {
    if (length > 1) {
      for (size_t i = 0; i < length; i++) {
        if (singleByte.count(address(reg, i)) != 0) {
          misuses.push_back("multi-byte transfer over single-byte register "
                            + hex(address(reg, i)));
        }
      }
    }
    if (m_Mode == AddressMode::WORD) {
      if ((reg & 0x01U) != 0) {
        misuses.push_back("odd standard command code " + std::to_string(reg));
      }
      if (length > 2) {
        misuses.push_back("standard command read wider than its word");
      }
    } else if ((m_Mode == AddressMode::PORT_PAIR) && (length > 2)) {
      misuses.push_back("XL9555 transfer wider than one port pair");
    } else if ((m_Mode == AddressMode::FIXED) && (length > 1)) {
      misuses.push_back("multi-byte transfer to a register that does not increment");
    }
  }

  const AddressMode m_Mode;
  int m_Transfers = 0;
};

/** The log with each delay's length dropped, so only the placement shows. */
std::vector<std::string> eventKinds(const std::vector<std::string> &events) {
  std::vector<std::string> kinds;
  for (const auto &event : events) {
    kinds.push_back(event.rfind("delay ", 0) == 0 ? "delay" : event);
  }
  return kinds;
}

/** The read events of a log, in the order the driver issued them. */
std::vector<std::string> readEvents(const std::vector<std::string> &events) {
  std::vector<std::string> reads;
  for (const auto &event : events) {
    if (event.rfind("read ", 0) == 0) {
      reads.push_back(event);
    }
  }
  return reads;
}

/**
 * Protected mask for DCDC1. Rail order puts DCDC1 first and its enable is REG
 * 80 bit 0 (section 6.13.2.68), so the mask names it with bit 0 of the
 * uint16_t rather than with a register bit.
 */
constexpr uint16_t PROTECTED_DCDC1 = 0x0001;

bool sameKey(const AXP2101::PowerKey &a, const AXP2101::PowerKey &b) {
  return (a.shortPress == b.shortPress) && (a.longPress == b.longPress) && (a.falling == b.falling)
         && (a.rising == b.rising);
}

/** Datasheet register pairs map onto the fake's own addressing rule. */
void testBusModel(void) {
  // BQ27220 section 2.1: a standard command is a two-byte word, least
  // significant byte first, and Table 2-1 lists it at an even command code. A
  // third byte re-reads the word instead of moving to the next command.
  FakeBus word(AddressMode::WORD);
  word.regs[0x08] = 0x68;
  word.regs[0x09] = 0x10;
  word.regs[0x0A] = 0x09;
  word.regs[0x0B] = 0x00;
  uint8_t data[4] = {};
  check(word.read(0x08, data, 3) && data[0] == 0x68 && data[1] == 0x10 && data[2] == 0x68,
        "fake bus wraps inside a BQ27220 command word");
  check(word.misuses.size() == 1, "fake bus flags a read wider than one command word");
  word.regs[0x16] = 0x16;
  word.regs[0x17] = 0x17;
  word.regs[0x18] = 0xAA;
  check(word.read(0x17, data, 2) && data[0] == 0x16 && data[1] == 0x17,
        "fake bus does not walk an odd command code into the next command");
  check(word.misuses.size() == 2, "fake bus flags an odd BQ27220 command code");

  // XL9555 section 9.2.1: the pointer wraps inside the register pair, so a
  // two-byte read from 0x03 answers both output ports.
  FakeBus port(AddressMode::PORT_PAIR);
  port.regs[0x02] = 0xA5;
  port.regs[0x03] = 0x5A;
  port.regs[0x04] = 0xEE;  // polarity port 0, never part of the output pair
  check(port.read(0x03, data, 2) && data[0] == 0x5A && data[1] == 0xA5,
        "fake bus wraps the XL9555 output pair");
  check(port.misuses.empty(), "fake bus serves the XL9555 pair without a misuse");

  // AXP2101 section 6.13.2.30: REG 34 and 35 are one 16-bit value.
  FakeBus linear;
  linear.regs[0x34] = 0x10;
  linear.regs[0x35] = 0x68;
  check(linear.read(0x34, data, 2) && data[0] == 0x10 && data[1] == 0x68,
        "fake bus walks the AXP2101 VBAT word linearly");
}

void testAxp2101(void) {
  FakeBus bus;
  AXP2101 pmic(bus, PROTECTED_DCDC1);

  bus.regs[0x03] = 0x4A;
  check(pmic.probe(), "axp2101 probe accepts 0x4A");
  bus.regs[0x03] = 0x47;
  check(!pmic.probe(), "axp2101 probe rejects another chip");

  // REG 34 bits 7:6 are the debug channel select and must be masked off.
  bus.regs[0x34] = 0xC0 | 0x10;
  bus.regs[0x35] = 0x68;
  uint16_t mv = 0;
  check(pmic.batteryVoltage(mv) && mv == 0x1068, "axp2101 vbat is 14-bit mV");

  // The percentage is only valid with a battery and the gauge on.
  uint8_t pct = 0;
  bus.regs[0xA4] = 77;
  bus.regs[0x00] = 0x00;
  bus.regs[0x18] = 0x0A;
  check(!pmic.batteryPercent(pct), "axp2101 percent refused without battery");
  bus.regs[0x00] = 0x08;
  check(pmic.batteryPercent(pct) && pct == 77, "axp2101 percent with battery and gauge");
  bus.regs[0x18] = 0x02;
  check(!pmic.batteryPercent(pct), "axp2101 percent refused with gauge off");
  bus.regs[0x18] = 0x0A;
  bus.regs[0xA4] = 0xFF;
  check(pmic.batteryPercent(pct) && pct == 100, "axp2101 percent clamps to 100");

  bool good = false;
  bus.regs[0x00] = 0x20;
  check(pmic.vbusGood(good) && good, "axp2101 vbus good bit 5");

  AXP2101::Charge state = AXP2101::Charge::STANDBY;
  bus.regs[0x01] = 0x20;
  check(pmic.chargeState(state) && state == AXP2101::Charge::CHARGING, "axp2101 01b charging");
  bus.regs[0x01] = 0x40;
  check(pmic.chargeState(state) && state == AXP2101::Charge::DISCHARGING,
        "axp2101 10b discharging");
  bus.regs[0x01] = 0x00;
  check(pmic.chargeState(state) && state == AXP2101::Charge::STANDBY, "axp2101 00b standby");
  bus.regs[0x01] = 0x60;
  check(!pmic.chargeState(state), "axp2101 11b reserved is refused");

  // Rail enable bits: REG 80 bits 4:0 DCDC1-5, REG 90 ALDO1-4, BLDO1-2,
  // CPUSLDO, DLDO1, REG 91 bit 0 DLDO2.
  struct RailCase {
    AXP2101::Rail rail;
    uint8_t reg;
    uint8_t bit;
  };
  const RailCase rails[] = {
      {AXP2101::Rail::DCDC2,   0x80, 0x02},
      {AXP2101::Rail::DCDC3,   0x80, 0x04},
      {AXP2101::Rail::DCDC4,   0x80, 0x08},
      {AXP2101::Rail::DCDC5,   0x80, 0x10},
      {AXP2101::Rail::ALDO1,   0x90, 0x01},
      {AXP2101::Rail::ALDO2,   0x90, 0x02},
      {AXP2101::Rail::ALDO3,   0x90, 0x04},
      {AXP2101::Rail::ALDO4,   0x90, 0x08},
      {AXP2101::Rail::BLDO1,   0x90, 0x10},
      {AXP2101::Rail::BLDO2,   0x90, 0x20},
      {AXP2101::Rail::CPUSLDO, 0x90, 0x40},
      {AXP2101::Rail::DLDO1,   0x90, 0x80},
      {AXP2101::Rail::DLDO2,   0x91, 0x01},
  };
  for (const auto &c : rails) {
    bus.regs[c.reg] = 0x00;
    bool on = false;
    check(pmic.setRail(c.rail, true) && bus.regs[c.reg] == c.bit && pmic.railEnabled(c.rail, on)
              && on,
          "axp2101 rail on reg " + std::to_string(c.reg) + " bit " + std::to_string(c.bit));
    bus.regs[c.reg] = 0xFF;
    check(pmic.setRail(c.rail, false) && bus.regs[c.reg] == static_cast<uint8_t>(~c.bit),
          "axp2101 rail off keeps neighbours " + std::to_string(c.bit));
  }

  // A protected rail is never switched off, and nothing is written. DCDC1 is
  // the first rail the mask can name and its enable is REG 80 bit 0
  // (section 6.13.2.68).
  bus.regs[0x80] = 0x01;
  bus.writes.clear();
  check(!pmic.setRail(AXP2101::Rail::DCDC1, false) && bus.writes.empty() && bus.regs[0x80] == 0x01,
        "axp2101 protected rail stays on");
  check(pmic.setRail(AXP2101::Rail::DCDC1, true), "axp2101 protected rail may be enabled");

  // LDO voltage: 500 mV + 100 mV per code, bits 4:0, ALDO1 at 0x92 .. BLDO2 at 0x97.
  bus.regs[0x95] = 0xE0;
  check(pmic.setLdoVoltage(AXP2101::Rail::ALDO4, 3300) && bus.regs[0x95] == (0xE0 | 28),
        "axp2101 aldo4 3.3 V is code 28 in REG 95");
  check(pmic.setLdoVoltage(AXP2101::Rail::BLDO2, 3500) && bus.regs[0x97] == 30,
        "axp2101 bldo2 3.5 V is code 30 in REG 97");
  check(!pmic.setLdoVoltage(AXP2101::Rail::ALDO1, 3600), "axp2101 ldo above 3.5 V refused");
  check(!pmic.setLdoVoltage(AXP2101::Rail::DCDC1, 3300), "axp2101 dcdc voltage not handled");
  check(!pmic.setLdoVoltage(AXP2101::Rail::DLDO1, 3300), "axp2101 dldo voltage not handled");

  // Backup cell: REG 18 bit 2 and REG 6A bits 2:0 (2.6 V + 100 mV per code).
  bus.regs[0x18] = 0x0A;
  bus.regs[0x6A] = 0x03;
  check(pmic.setBackupCharge(true, 3300) && bus.regs[0x6A] == 0x07 && bus.regs[0x18] == 0x0E,
        "axp2101 backup charge 3.3 V enabled");
  check(pmic.setBackupCharge(false) && bus.regs[0x18] == 0x0A, "axp2101 backup charge off");
  check(!pmic.setBackupCharge(true, 3400), "axp2101 backup above 3.3 V refused");

  // Power key: REG 41 bits 3:0 enable the four events REG 49 bits 3:0 latch
  // (sections 6.13.2.41 and 6.13.2.44). Section 6.13.2.41 leaves bits 1:0 at
  // 0 and section 6.12.1 sets a status bit only when its enable bit is set, so
  // an enable of bits 3:2 alone would leave the two edge events unreachable.
  constexpr uint8_t KEY_EVENTS = 0x0F;
  bus.regs[0x41] = 0xF0;
  check(pmic.enablePowerKeyIrq(true) && bus.regs[0x41] == 0xFF,
        "axp2101 pek irq enables all four key bits");
  check(pmic.enablePowerKeyIrq(false) && bus.regs[0x41] == 0xF0,
        "axp2101 pek irq off clears only the key bits");

  struct KeyBit {
    uint8_t bit;
    bool AXP2101::PowerKey::*field;
    const char *name;
  };
  const KeyBit keyBits[] = {
      {0x01, &AXP2101::PowerKey::rising,     "rising edge" },
      {0x02, &AXP2101::PowerKey::falling,    "falling edge"},
      {0x04, &AXP2101::PowerKey::longPress,  "long press"  },
      {0x08, &AXP2101::PowerKey::shortPress, "short press" },
  };

  // The enable mask and the decoded bits must agree, or the API offers an
  // event the part never latches.
  check(pmic.enablePowerKeyIrq(true), "axp2101 pek irq enabled for the decode cases");
  uint8_t enabledMask = 0;
  for (const auto &c : keyBits) {
    enabledMask = static_cast<uint8_t>(enabledMask | c.bit);
  }
  check((bus.regs[0x41] & KEY_EVENTS) == enabledMask, "axp2101 enables every bit it decodes");
  check((bus.regs[0x41] & 0xF0) == 0xF0, "axp2101 leaves the other REG 41 bits alone");

  for (const auto &c : keyBits) {
    // Bit 7 of REG 49 is another event, not a power key one.
    bus.regs[0x49] = static_cast<uint8_t>(0x80 | c.bit);
    bus.writes.clear();
    AXP2101::PowerKey key = {};
    AXP2101::PowerKey expected = {};
    expected.*c.field = true;
    check(pmic.readPowerKey(key) && sameKey(key, expected),
          std::string("axp2101 decodes ") + c.name);
    check(bus.writes.size() == 1 && bus.writes[0] == std::pair<uint8_t, uint8_t>(0x49, c.bit),
          std::string("axp2101 clears only the ") + c.name + " bit");
  }

  bus.regs[0x49] = 0x80 | 0x08 | 0x02;
  bus.writes.clear();
  AXP2101::PowerKey key = {};
  check(pmic.readPowerKey(key) && key.shortPress && !key.longPress && key.falling && !key.rising,
        "axp2101 pek decode");
  check(bus.writes.size() == 1 && bus.writes[0] == std::pair<uint8_t, uint8_t>(0x49, 0x0A),
        "axp2101 pek clears only key bits");
  bus.regs[0x49] = 0x80;
  bus.writes.clear();
  check(pmic.readPowerKey(key) && bus.writes.empty(), "axp2101 pek idle writes nothing");

  // Section 6.13.2.7: soft power off is REG 10 bit 0 and nothing else. The key
  // latches are not drained here (see powerOff() in the header), so the press
  // that powers the device off stays in REG 49 for the next boot to read.
  bus.regs[0x10] = 0x30;
  bus.regs[0x49] = 0x0B;
  bus.writes.clear();
  check(pmic.powerOff() && bus.regs[0x10] == 0x31, "axp2101 soft power off REG 10 bit 0");
  check(bus.regs[0x49] == 0x0B && bus.writes.size() == 1
            && bus.writes[0] == std::pair<uint8_t, uint8_t>(0x10, 0x31),
        "axp2101 power off does not drain the key latches");

  bus.fail = true;
  check(!pmic.batteryVoltage(mv) && !pmic.setRail(AXP2101::Rail::ALDO2, true),
        "axp2101 bus error is reported");
}

void testBq27220(void) {
  FakeBus bus(AddressMode::WORD);
  BQ27220 gauge(bus);
  // Words are little endian at the command code pair, Table 2-1.
  bus.regs[0x08] = 0x68;  // 4200 mV
  bus.regs[0x09] = 0x10;
  bus.regs[0x0A] = 0x09;  // BATTPRES | DSG
  bus.regs[0x0B] = 0x00;
  bus.regs[0x0C] = 0x38;  // -200 mA
  bus.regs[0x0D] = 0xFF;
  bus.regs[0x16] = 0x2C;  // 300 min
  bus.regs[0x17] = 0x01;
  bus.regs[0x2C] = 64;
  bus.regs[0x2D] = 0;

  BQ27220::Reading r = {};
  check(gauge.read(r), "bq27220 read");
  check(r.voltageMv == 4200, "bq27220 voltage 0x08");
  check(r.currentMa == -200, "bq27220 current 0x0C signed");
  check(r.percent == 64, "bq27220 soc 0x2C");
  check(r.timeToEmptyMin == 300, "bq27220 tte 0x16");
  check(r.present && r.discharging, "bq27220 status BATTPRES and DSG");
  check(bus.writes.empty(), "bq27220 never writes the gauge");
  check(bus.misuses.empty(), "bq27220 stays inside one command word per packet");

  // The five standard commands of Table 2-1, each a two-byte word.
  const std::vector<std::string> packets = {"read 08 2", "read 0A 2", "read 0C 2", "read 16 2",
                                            "read 2C 2"};
  check(readEvents(bus.events) == packets, "bq27220 reads the five standard commands once each");

  // Section 5.3: 66 us of bus-free time between packets, so the log has to
  // alternate packet and gap, read then delay then read. One interleaved log is
  // what separates "before each packet" from "somewhere in the read": four gaps
  // ahead of the first packet, and a missing gap before the last, both fill
  // separate read and delay logs exactly as a correct driver does.
  const std::vector<std::string> paced = {"read 08 2", "delay",     "read 0A 2",
                                          "delay",     "read 0C 2", "delay",
                                          "read 16 2", "delay",     "read 2C 2"};
  check(eventKinds(bus.events) == paced,
        "bq27220 leaves a gap before every packet after the first");

  // Four waits for five packets, each at least the document's 66 us.
  size_t gaps = 0;
  for (const auto &event : bus.events) {
    if (event.rfind("delay ", 0) == 0) {
      gaps++;
      check(std::stoul(event.substr(6)) >= 66, "bq27220 leaves the bus free at least 66 us");
    }
  }
  check(gaps == 4, "bq27220 waits between packets only");
  // Section 5.3 also caps the poll rate at twice a second, which the driver
  // states rather than enforces.
  check(BQ27220::MIN_POLL_INTERVAL_MS >= 500, "bq27220 poll interval honours the 2 Hz cap");

  bus.regs[0x0A] = 0x00;
  bus.regs[0x16] = 0xFF;
  bus.regs[0x17] = 0xFF;
  // Section 2.11: 0xFFFF means the gauge has no time-to-empty estimate.
  check(gauge.read(r) && !r.present && !r.discharging && r.timeToEmptyMin == 0xFFFF,
        "bq27220 no battery, no estimate");

  // Section 2.21, page 25: StateOfCharge() is a percentage "with a range of 0
  // to 100". The manual gives this field no out-of-range sentinel, unlike
  // TimeToEmpty() in section 2.11, so a word outside the range is not a reading
  // and the call must not clamp it: 100 percent is a full battery, and an
  // all-ones word from a gauge that is not estimating would report exactly
  // that forever.
  BQ27220::Reading socKept = {4200, -200, 64, 300, true, true};
  bus.regs[0x2C] = 101;
  bus.regs[0x2D] = 0;
  check(!gauge.read(socKept) && socKept.percent == 64, "bq27220 soc above 100 is not a reading");
  bus.regs[0x2C] = 0xFF;
  bus.regs[0x2D] = 0xFF;
  check(!gauge.read(socKept) && socKept.percent == 64, "bq27220 soc 0xFFFF is not a reading");
  bus.regs[0x2C] = 100;
  bus.regs[0x2D] = 0;
  check(gauge.read(socKept) && socKept.percent == 100, "bq27220 soc 100 is a reading");

  BQ27220::Reading kept = {4200, -200, 64, 300, true, true};
  bus.fail = true;
  check(!gauge.read(kept) && kept.voltageMv == 4200 && kept.percent == 64,
        "bq27220 leaves the reading untouched on a bus error");
}

void testXl9555(void) {
  FakeBus bus(AddressMode::PORT_PAIR);
  XL9555 io(bus);
  // Power-on defaults: output 0xFF, config 0xFF (Table 6).
  bus.regs[0x02] = 0xFF;
  bus.regs[0x03] = 0xFF;
  bus.regs[0x06] = 0xFF;
  bus.regs[0x07] = 0xFF;

  check(io.setOutput(9, false), "xl9555 set output");
  check(bus.writes.size() == 2 && bus.writes[0] == std::make_pair<uint8_t, uint8_t>(0x03, 0xFD)
            && bus.writes[1] == std::make_pair<uint8_t, uint8_t>(0x07, 0xFD),
        "xl9555 writes the level before the direction, port 1");
  check(io.write(9, true) && bus.regs[0x03] == 0xFF, "xl9555 write high");
  check(io.setInput(9) && bus.regs[0x07] == 0xFF, "xl9555 back to input");

  bus.regs[0x00] = 0x10;
  bool level = false;
  check(io.read(4, level) && level, "xl9555 read port 0 pin 4");
  check(io.read(5, level) && !level, "xl9555 read port 0 pin 5");
  check(!io.read(16, level) && !io.setOutput(16, true) && !io.setInput(16),
        "xl9555 pin 16 refused");
  check(bus.misuses.empty(), "xl9555 accesses stay inside one register pair");
}

class FakeRadio final: public SX1262::Port {
 public:
  std::vector<std::string> events;
  uint32_t busyPolls = 3;          // polls with BUSY high before it drops after reset
  uint32_t sleepConfirmPolls = 0;  // polls with BUSY still low after SetSleep
  // Polls after the reset release that still read low. Section 8.3.1 documents
  // BUSY high while the chip calibrates and low in STDBY_RC, and no table
  // bounds the rise, so a part that has not raised it yet is healthy.
  uint32_t busyLowPollsAfterReset = 0;
  bool busyNeverRises = false;
  bool asleep = false;
  bool honourSleep = true;
  bool spiOk = true;
  uint32_t delayed = 0;

  void setReset(bool asserted) override {
    events.push_back(asserted ? "reset-low" : "reset-high");
    asleep = false;
    resetPolls = 0;
  }
  bool busy(void) override {
    if (asleep) {
      if (sleepConfirmPolls > 0) {
        sleepConfirmPolls--;
        return false;
      }
      return true;
    }
    if (resetPolls < busyLowPollsAfterReset) {
      resetPolls++;
      return false;
    }
    if (busyNeverRises) {
      return false;
    }
    if (busyPolls > 0) {
      busyPolls--;
      return true;
    }
    return false;
  }
  bool transfer(const uint8_t *tx, size_t length) override {
    std::string s = "spi";
    for (size_t i = 0; i < length; i++) {
      s += " " + std::to_string(tx[i]);
    }
    events.push_back(s);
    if (spiOk && honourSleep && length == 2 && tx[0] == 0x84) {
      asleep = true;
    }
    return spiOk;
  }
  void delayUs(uint32_t us) override {
    delayed += us;
    events.push_back("delay " + std::to_string(us));
  }

 private:
  uint32_t resetPolls = 0;
};

uint32_t delayAfter(const std::vector<std::string> &events, const std::string &marker) {
  for (size_t i = 0; i + 1 < events.size(); i++) {
    if ((events[i] == marker) && (events[i + 1].rfind("delay ", 0) == 0)) {
      return static_cast<uint32_t>(std::stoul(events[i + 1].substr(6)));
    }
  }
  return 0;
}

/**
 * The board's power-off path allows 20 ms between rail decisions, so the whole
 * sleep sequence must end inside that. Neither Table 8-2 nor section 13.1.1
 * bounds the standby-to-sleep time, so this is the only stated limit.
 */
constexpr uint32_t SLEEP_SEQUENCE_BUDGET_US = 20'000;

/**
 * The bound SX1262.h states for the whole sequence: 200 us of reset, 1,000 us
 * waiting for BUSY to rise, 10,000 us waiting for the post-reset calibration,
 * 500 us of no-SPI settle and 5,000 us confirming sleep, so 16,700 us at worst.
 *
 * The 500 us is section 13.1.1's figure and the 200 us reset pulse is twice
 * section 8.1's 100 us minimum; the 10 ms ready budget covers Table 8-2's 3.5 ms
 * cold start with room, and the 1,000 us BUSY-rise budget and the 5,000 us
 * sleep-confirm budget are the two no table bounds. The header's total is the
 * contract a board budgets its power-off path against. Summing the header's own
 * constants against that total keeps the paragraph honest: with no such check a
 * 9,000 us confirm budget or a 14,000 us ready budget passes every other case
 * here and quietly contradicts the document.
 */
constexpr uint32_t DOCUMENTED_SLEEP_BOUND_US = 16'700;
constexpr uint32_t HEADER_SLEEP_BOUND_US = SX1262::RESET_PULSE_US + SX1262::BUSY_ASSERT_BUDGET_US
                                           + SX1262::READY_BUDGET_US + SX1262::SLEEP_SETTLE_US
                                           + SX1262::SLEEP_CONFIRM_BUDGET_US;

void testSx1262(void) {
  // The five budgets the header's steps name, then their sum against the total
  // it states.
  check(SX1262::RESET_PULSE_US == 200 && SX1262::BUSY_ASSERT_BUDGET_US == 1'000
            && SX1262::READY_BUDGET_US == 10'000 && SX1262::SLEEP_SETTLE_US == 500
            && SX1262::SLEEP_CONFIRM_BUDGET_US == 5'000,
        "sx1262 budgets are the numbers the header states");
  check(HEADER_SLEEP_BOUND_US == DOCUMENTED_SLEEP_BOUND_US,
        "sx1262 header total bound is the documented 16,700 us");

  FakeRadio radio;
  check(SX1262::sleep(radio), "sx1262 sleep succeeds");
  check(radio.events.size() >= 4 && radio.events[0] == "reset-low"
            && radio.events[1].rfind("delay ", 0) == 0 && radio.events[2] == "reset-high",
        "sx1262 reset pulse first");
  // Section 8.1 needs typically 100 us of NRESET, so a zero-width pulse would
  // leave the part in whatever state the previous owner left it.
  check(delayAfter(radio.events, "reset-low") >= 100, "sx1262 reset pulse is at least 100 us");
  // SetSleep is opcode 0x84 with sleepConfig 0x00 (cold start, RTC off).
  int spi = 0;
  for (const auto &e : radio.events) {
    if (e.rfind("spi", 0) == 0) {
      spi++;
      check(e == "spi 132 0", "sx1262 SetSleep bytes are 0x84 0x00");
    }
  }
  check(spi == 1, "sx1262 exactly one SPI command");
  // Section 13.1.1: the chip must not see SPI for 500 us after SetSleep.
  check(delayAfter(radio.events, "spi 132 0") >= 500, "sx1262 keeps SPI off for 500 us");
  check(radio.delayed <= SLEEP_SEQUENCE_BUDGET_US, "sx1262 sequence inside the stated bound");

  // Table 8-2 tabulates no standby-to-sleep time, so BUSY may arrive late; a
  // part that asserts it after the settle window is healthy. The calibration
  // level itself must still be seen. Section 9.1, page 60, sets BUSY high in
  // STARTUP at power-up or after a reset, so one poll of it is enough for the
  // rise wait, and a part whose line is already high costs nothing.
  FakeRadio late;
  late.busyPolls = 1;
  late.sleepConfirmPolls = 10;  // BUSY stays low for 1 ms after SetSleep
  check(SX1262::sleep(late), "sx1262 sleep tolerates a late BUSY");
  check(late.delayed <= SLEEP_SEQUENCE_BUDGET_US, "sx1262 late BUSY stays inside the bound");

  FakeRadio stuck;
  stuck.busyPolls = 1000000;
  check(!SX1262::sleep(stuck), "sx1262 BUSY stuck high fails");
  for (const auto &e : stuck.events) {
    check(e.rfind("spi", 0) != 0, "sx1262 no command while BUSY is high");
  }
  // A stuck BUSY spends the reset pulse plus the whole ready budget and returns
  // before SetSleep, so 10,200 us is its real cost: the rise wait is satisfied
  // by BUSY already being high and never delays, so the 1 ms assert budget is
  // not spent. The header states that sum, and this case pins it exactly rather
  // than only bounding it, because 11,200 us (reset plus both waits) was stated
  // once and nothing noticed.
  constexpr uint32_t STUCK_HIGH_SPEND_US = SX1262::RESET_PULSE_US + SX1262::READY_BUDGET_US;
  check(STUCK_HIGH_SPEND_US == 10'200,
        "sx1262 stuck-high spend is the reset pulse plus the ready budget");
  check(stuck.delayed == STUCK_HIGH_SPEND_US,
        "sx1262 stuck BUSY spends reset plus the ready budget, 10,200 us");
  // The bound here is the documented total on purpose: the first version
  // restated the driver's own constants, and the four cold starts plus reset
  // bound that replaced them (14,200 us from Table 8-2) was looser than the
  // path it guarded, so a 14,000 us ready budget fitted it. The two checks
  // above are what hold the header at 16,700 us; this case proves the wait
  // stops inside it.
  check(stuck.delayed <= DOCUMENTED_SLEEP_BOUND_US,
        "sx1262 stuck BUSY stays inside the documented total");

  // BUSY is high while the chip calibrates and no table bounds the rise, so a
  // part that has not raised it yet is healthy. The window between the reset
  // release and the start of the calibration is inferred rather than
  // documented, but a ready wait alone would pass in it and send SetSleep from
  // a state section 13.1.1 does not accept it in, which is what this case
  // models.
  FakeRadio slowStart;
  slowStart.busyLowPollsAfterReset = 5;  // BUSY rises 500 us after the release
  check(SX1262::sleep(slowStart), "sx1262 waits for BUSY to rise after reset");
  {
    size_t busySamples = 0;
    for (const auto &e : slowStart.events) {
      if (e.rfind("spi", 0) == 0) {
        break;
      }
      if ((e.rfind("delay ", 0) == 0) && (e != "delay 200")) {
        busySamples++;
      }
    }
    check(busySamples >= 5, "sx1262 polls BUSY until it rises before SetSleep");
  }

  FakeRadio neverRises;
  neverRises.busyNeverRises = true;
  check(!SX1262::sleep(neverRises), "sx1262 BUSY that never rises fails");
  for (const auto &e : neverRises.events) {
    check(e.rfind("spi", 0) != 0, "sx1262 no command before BUSY has risen");
  }
  check(neverRises.delayed == SX1262::RESET_PULSE_US + SX1262::BUSY_ASSERT_BUDGET_US,
        "sx1262 BUSY that never rises stops inside the assert budget");

  FakeRadio ignored;
  ignored.honourSleep = false;
  check(!SX1262::sleep(ignored), "sx1262 BUSY low after SetSleep fails");
  check(ignored.delayed <= SLEEP_SEQUENCE_BUDGET_US, "sx1262 confirms BUSY high inside the bound");

  FakeRadio broken;
  broken.spiOk = false;
  check(!SX1262::sleep(broken), "sx1262 SPI failure fails");
}

/** The writes of a log as (register, value) pairs, for order assertions. */
using WriteLog = std::vector<std::pair<uint8_t, uint8_t>>;

void testAxp2101Additions(void) {
  FakeBus bus;
  AXP2101 pmic(bus, PROTECTED_DCDC1);

  // REG 62 bits 4:0 (section 6.13.2.60, the same in revisions 1.0 and 1.4):
  // 00100 100 mA, 00101 125 mA, 01000 200 mA, 01001 300 mA, 01100 600 mA,
  // 10000 1000 mA. Codes 1 to 3 and above 16 are reserved.
  struct ChargeCase {
    uint16_t ma;
    uint8_t code;
  };
  const ChargeCase charges[] = {
      {100,  0x04},
      {125,  0x05},
      {200,  0x08},
      {250,  0x08}, // between 200 and 300, rounds down
      {300,  0x09},
      {650,  0x0C}, // rounds down to 600
      {1000, 0x10},
  };
  for (const auto &c : charges) {
    bus.regs[0x62] = 0xE0;
    check(pmic.setChargeCurrent(c.ma) && bus.regs[0x62] == (0xE0 | c.code),
          "axp2101 REG 62 code for " + std::to_string(c.ma) + " mA");
  }
  bus.writes.clear();
  check(!pmic.setChargeCurrent(0) && !pmic.setChargeCurrent(99) && !pmic.setChargeCurrent(1001)
            && bus.writes.empty(),
        "axp2101 charge current outside 100 to 1000 mA is refused with no write");

  // REG 84 DCDC3 (section 6.13.2.72): 1000110 1.20 V, 1000111 1.22 V, 1010111
  // 1.54 V. Revision 1.4 marks 1011000 and above reserved, so 1.6 to 3.4 V is
  // refused even though revision 1.0 listed it. Bit 7 (DVM) is kept.
  struct VoltCase {
    AXP2101::Rail rail;
    uint8_t reg;
    uint16_t mv;
    uint8_t code;
  };
  const VoltCase volts[] = {
      {AXP2101::Rail::DCDC3, 0x84, 500,  0x00},
      {AXP2101::Rail::DCDC3, 0x84, 1200, 0x46},
      {AXP2101::Rail::DCDC3, 0x84, 1210, 0x46}, // rounds down to 1.20 V
      {AXP2101::Rail::DCDC3, 0x84, 1220, 0x47},
      {AXP2101::Rail::DCDC3, 0x84, 1530, 0x56},
      {AXP2101::Rail::DCDC3, 0x84, 1540, 0x57},
      // REG 85 DCDC4 (section 6.13.2.73): 1100110 1.84 V; 0.85 V is code 35.
      {AXP2101::Rail::DCDC4, 0x85, 850,  0x23},
      {AXP2101::Rail::DCDC4, 0x85, 1840, 0x66},
  };
  for (const auto &c : volts) {
    bus.regs[c.reg] = 0x80;
    check(pmic.setDcdcVoltage(c.rail, c.mv) && bus.regs[c.reg] == (0x80 | c.code),
          "axp2101 REG " + hex(c.reg) + " code for " + std::to_string(c.mv) + " mV");
  }
  bus.writes.clear();
  check(!pmic.setDcdcVoltage(AXP2101::Rail::DCDC3, 1550)
            && !pmic.setDcdcVoltage(AXP2101::Rail::DCDC3, 3300)
            && !pmic.setDcdcVoltage(AXP2101::Rail::DCDC3, 499)
            && !pmic.setDcdcVoltage(AXP2101::Rail::DCDC4, 1850)
            && !pmic.setDcdcVoltage(AXP2101::Rail::DCDC2, 1000)
            && !pmic.setDcdcVoltage(AXP2101::Rail::ALDO1, 1000)
            && !pmic.setDcdcVoltage(static_cast<AXP2101::Rail>(255), 1000) && bus.writes.empty(),
        "axp2101 dcdc voltage refused above revision 1.4's range and on other rails");

  // A protected rail keeps its eFuse voltage: nothing is written.
  FakeBus guarded;
  AXP2101 guardedPmic(guarded, AXP2101::railBit(AXP2101::Rail::DCDC3));
  check(!guardedPmic.setDcdcVoltage(AXP2101::Rail::DCDC3, 1200) && guarded.writes.empty(),
        "axp2101 refuses a voltage change on a protected rail");

  // REG 50 bit 4 = 1 (external fixed input) and bits 3:2 = 00 (current
  // source off), bits 1:0 kept (section 6.13.2.46); then REG 30 bit 1 = 0, the
  // TS channel, with bit 0 (VBAT) kept (section 6.13.2.29).
  bus.regs[0x50] = 0x0E;
  bus.regs[0x30] = 0x03;
  bus.writes.clear();
  check(pmic.disableTsPin() && bus.regs[0x50] == 0x12 && bus.regs[0x30] == 0x01,
        "axp2101 detaches TS from the charger and stops its ADC channel");
  check(bus.writes == WriteLog {{0x50, 0x12}, {0x30, 0x01}},
        "axp2101 writes REG 50 before REG 30");

  // REG 30 bit 0 battery voltage channel and REG 18 bit 3 gauge.
  bus.regs[0x30] = 0x02;
  bus.regs[0x18] = 0x02;
  check(pmic.enableBatteryMonitor() && bus.regs[0x30] == 0x03 && bus.regs[0x18] == 0x0A,
        "axp2101 enables the VBAT channel and the gauge");
  bus.regs[0x00] = 0x08;
  bus.regs[0xA4] = 55;
  uint8_t pct = 0;
  check(pmic.batteryPercent(pct) && pct == 55, "axp2101 percent readable after the enable");

  bus.failAt = bus.transfers() + 3;  // read 50, write 50, read 30, then the REG 30 write fails
  check(!pmic.disableTsPin(), "axp2101 TS disable reports a failed REG 30 write");
  bus.failAt = -1;

  // REG 64 bits 2:0 (revision 1.4 section 6.13.2.62): 001 4.0 V, 010 4.1 V,
  // 011 4.2 V, 100 4.35 V, 101 4.4 V; 000 is 5.0 V and 11X reserved. Bits 7:3
  // are kept.
  struct CvCase {
    uint16_t mv;
    uint8_t code;
  };
  const CvCase targets[] = {
      {4000, 0x01},
      {4100, 0x02},
      {4200, 0x03},
      {4350, 0x04},
      {4400, 0x05}
  };
  for (const auto &c : targets) {
    bus.regs[0x64] = 0xF8 | 0x06;
    check(pmic.setChargeVoltage(c.mv) && bus.regs[0x64] == (0xF8 | c.code),
          "axp2101 REG 64 code for " + std::to_string(c.mv) + " mV");
  }
  bus.writes.clear();
  check(!pmic.setChargeVoltage(5000) && !pmic.setChargeVoltage(4288) && !pmic.setChargeVoltage(4199)
            && !pmic.setChargeVoltage(0) && bus.writes.empty(),
        "axp2101 refuses 5.0 V and every target between steps, with no write");

  // REG 30 bit 1, the TS channel, with bit 0 kept.
  bus.regs[0x30] = 0x01;
  bus.writes.clear();
  check(pmic.enableTsMeasure() && bus.regs[0x30] == 0x03 && bus.writes == WriteLog {{0x30, 0x03}},
        "axp2101 enables the TS channel and touches only REG 30");
}

void testBq25896(void) {
  FakeBus bus;
  bus.singleByte = {0x0C};
  BQ25896 charger(bus);

  // REG14 Table 26: PN bits 5:3 000 is bq25896, DEV_REV bits 1:0 is 10.
  bus.regs[0x14] = 0x02;
  check(charger.probe(), "bq25896 probe accepts PN 000 and revision 10");
  bus.regs[0x14] = 0x06;
  check(charger.probe(), "bq25896 probe ignores the TS_PROFILE bit");
  bus.regs[0x14] = 0x0A;
  check(!charger.probe(), "bq25896 probe rejects another part number");
  bus.regs[0x14] = 0x03;
  check(!charger.probe(), "bq25896 probe rejects another revision");
  check(bus.writes.empty(), "bq25896 probe never writes REG14 (REG_RST is bit 7)");

  // REG07 reset value 1001 1101 (Figure 32); WATCHDOG is bits 5:4.
  bus.regs[0x07] = 0x9D;
  check(charger.disableWatchdog() && bus.regs[0x07] == 0x8D,
        "bq25896 watchdog off is WATCHDOG 00, other REG07 bits kept");
  check(bus.writes == WriteLog {{0x07, 0x8D}}, "bq25896 watchdog disable is one REG07 write");
  bool disabled = false;
  check(charger.watchdogDisabled(disabled) && disabled, "bq25896 WATCHDOG 00 reads as disabled");

  // Section 9.3.1: an expiry reverts ICHG and VREG, so the charge setters
  // refuse, writing nothing, until REG07 WATCHDOG reads 00. A NACKed disable
  // leaves the 40 s default (Figure 32, 1001 1101) and the setters refuse.
  {
    FakeBus fresh;
    BQ25896 cold(fresh);
    fresh.regs[0x07] = 0x9D;
    fresh.regs[0x04] = 0x20;
    fresh.failAt = 1;  // read 07 passes, the write 07 NACKs
    check(!cold.disableWatchdog() && fresh.regs[0x07] == 0x9D, "bq25896 NACKed watchdog disable");
    fresh.writes.clear();
    check(!cold.setChargeCurrent(704) && fresh.regs[0x04] == 0x20 && fresh.writes.empty(),
          "bq25896 charge current refused while the watchdog runs");
    check(!cold.setChargeVoltage(4288) && !cold.setInputCurrentLimit(1500) && fresh.writes.empty(),
          "bq25896 charge voltage and input limit refused while the watchdog runs");
    check(cold.watchdogDisabled(disabled) && !disabled, "bq25896 WATCHDOG 01 reads as running");
    check(cold.disableWatchdog() && cold.setChargeCurrent(704) && fresh.regs[0x04] == 11,
          "bq25896 charge current accepted once the watchdog is off");
    // A charger power-on reset puts WATCHDOG back to 01; 10 and 11 are timers
    // too. Every one of them makes the setters refuse again.
    for (uint8_t timer : {0x9D, 0xAD, 0xBD}) {
      fresh.regs[0x07] = timer;
      fresh.writes.clear();
      check(!cold.setChargeCurrent(1024) && !cold.setChargeVoltage(4208)
                && !cold.setInputCurrentLimit(500) && fresh.writes.empty(),
            "bq25896 setters refuse with WATCHDOG bits " + hex(timer & 0x30));
    }
    fresh.regs[0x07] = 0x8D;
    fresh.failAt = fresh.transfers();  // the REG07 read itself fails
    check(!cold.setChargeCurrent(704), "bq25896 setter refuses when REG07 cannot be read");
  }

  // REG00 IINLIM bits 5:0, 100 mA offset, 50 mA per code; EN_HIZ and EN_ILIM
  // in bits 7:6 kept.
  bus.regs[0x00] = 0xC8;
  check(charger.setInputCurrentLimit(1500) && bus.regs[0x00] == (0xC0 | 28),
        "bq25896 1500 mA input limit is IINLIM 28");
  check(charger.setInputCurrentLimit(525) && bus.regs[0x00] == (0xC0 | 8),
        "bq25896 input limit rounds down to 500 mA");
  check(charger.setInputCurrentLimit(3250) && bus.regs[0x00] == 0xFF,
        "bq25896 3250 mA is IINLIM 111111");
  bus.writes.clear();
  check(!charger.setInputCurrentLimit(99) && !charger.setInputCurrentLimit(3251)
            && bus.writes.empty(),
        "bq25896 input limit outside 100 to 3250 mA refused");

  // REG04 ICHG bits 6:0, 64 mA per code, reset 0100000 (2048 mA); EN_PUMPX
  // bit 7 kept. 704 mA is the T-LoRa Pager vendor value, code 11.
  bus.regs[0x04] = 0xA0;
  check(charger.setChargeCurrent(704) && bus.regs[0x04] == (0x80 | 11),
        "bq25896 704 mA is ICHG 11, EN_PUMPX kept");
  check(charger.setChargeCurrent(3008) && bus.regs[0x04] == (0x80 | 0x2F),
        "bq25896 3008 mA is ICHG 0101111");
  check(charger.setChargeCurrent(0) && bus.regs[0x04] == 0x80,
        "bq25896 0 mA is the documented charge disable");
  bus.writes.clear();
  check(!charger.setChargeCurrent(1) && !charger.setChargeCurrent(63)
            && !charger.setChargeCurrent(3009) && bus.writes.empty(),
        "bq25896 charge current 1 to 63 mA and above 3008 mA refused");

  // REG06 VREG bits 7:2, 3840 mV offset, 16 mV per code; reset 0101 1110 so
  // BATLOWV (bit 1) is 1 and VRECHG (bit 0) is 0.
  bus.regs[0x06] = 0x5E;
  check(charger.setChargeVoltage(4288) && bus.regs[0x06] == ((28 << 2) | 0x02),
        "bq25896 4288 mV is VREG 28, BATLOWV kept");
  check(charger.setChargeVoltage(4608) && bus.regs[0x06] == ((48 << 2) | 0x02),
        "bq25896 4608 mV is VREG 110000");
  check(charger.setChargeVoltage(4220) && bus.regs[0x06] == ((23 << 2) | 0x02),
        "bq25896 charge voltage rounds down to 4208 mV");
  bus.writes.clear();
  check(!charger.setChargeVoltage(3839) && !charger.setChargeVoltage(4609) && bus.writes.empty(),
        "bq25896 charge voltage outside 3840 to 4608 mV refused");

  // REG02 reset 0001 0001: CONV_START bit 7, CONV_RATE bit 6, FORCE_DPDM bit 1.
  bus.regs[0x02] = 0x11;
  check(charger.startConversion(false) && bus.regs[0x02] == 0x91,
        "bq25896 one-shot sets CONV_START only");
  bool busy = false;
  check(charger.conversionBusy(busy) && busy, "bq25896 CONV_START high is busy");
  bus.regs[0x02] = 0x11;
  check(charger.conversionBusy(busy) && !busy, "bq25896 CONV_START low is done");
  check(charger.startConversion(true) && bus.regs[0x02] == 0x51,
        "bq25896 continuous sets CONV_RATE");
  check(charger.stopConversion() && bus.regs[0x02] == 0x11, "bq25896 stop clears CONV_RATE");
  // A continuous conversion in progress reads CONV_START high (Table 8):
  // 1101 0001. Writing that bit back with CONV_RATE cleared would start a
  // one-shot conversion, so stop must write it 0.
  bus.regs[0x02] = 0xD1;
  check(charger.stopConversion() && bus.regs[0x02] == 0x11,
        "bq25896 stop during a conversion writes CONV_START 0");
  bus.regs[0x02] = 0x13;
  check(charger.startConversion(false) && bus.regs[0x02] == 0x91,
        "bq25896 start never writes FORCE_DPDM back");

  // REG0E to REG12 (sections 9.4.15 to 9.4.19): BATV and SYSV 2304 mV + 20 mV,
  // VBUSV 2600 mV + 100 mV with VBUS_GD in bit 7, ICHGR 50 mA per code.
  bus.regs[0x0E] = 0x80 | 95;
  bus.regs[0x0F] = 90;
  bus.regs[0x10] = 64;
  bus.regs[0x11] = 0x80 | 24;
  bus.regs[0x12] = 14;
  bus.events.clear();
  BQ25896::Monitor m = {};
  check(charger.readMonitor(m), "bq25896 monitor read");
  check(m.batteryMv == 4204 && m.thermalRegulation, "bq25896 REG0E BATV and THERM_STAT");
  check(m.systemMv == 4104, "bq25896 REG0F SYSV");
  check(m.tsCode == 64, "bq25896 REG10 TSPCT code");
  check(m.vbusMv == 5000 && m.vbusPresent, "bq25896 REG11 VBUSV and VBUS_GD");
  check(m.chargeMa == 700, "bq25896 REG12 ICHGR");
  check(bus.events == std::vector<std::string> {"read 0E 5"},
        "bq25896 monitor is one multi-read from REG0E");

  // REG0B Table 17.
  struct StatusCase {
    uint8_t raw;
    BQ25896::VbusStatus vbus;
    BQ25896::ChargeStatus charge;
    bool pg;
    bool vsys;
  };
  const StatusCase statuses[] = {
      {0x00, BQ25896::VbusStatus::NO_INPUT,     BQ25896::ChargeStatus::NOT_CHARGING,  false, false},
      {0x2A, BQ25896::VbusStatus::USB_HOST_SDP, BQ25896::ChargeStatus::PRE_CHARGE,    false, false},
      {0x57, BQ25896::VbusStatus::ADAPTER,      BQ25896::ChargeStatus::FAST_CHARGING, true,  true },
      {0xFA, BQ25896::VbusStatus::OTG,          BQ25896::ChargeStatus::DONE,          false, false},
      {0x60, BQ25896::VbusStatus::UNKNOWN,      BQ25896::ChargeStatus::NOT_CHARGING,  false, false},
  };
  for (const auto &c : statuses) {
    bus.regs[0x0B] = c.raw;
    BQ25896::Status s = {};
    check(charger.readStatus(s) && s.vbus == c.vbus && s.charge == c.charge && s.powerGood == c.pg
              && s.vsysRegulation == c.vsys,
          "bq25896 REG0B decode " + hex(c.raw));
  }

  // REG0C read twice (section 9.2.9.3): the first is the latch, the second the
  // present state. Table 18: bit 7 watchdog, bit 6 boost, bits 5:4 charge
  // fault, bit 3 battery, bits 2:0 NTC.
  bus.script[0x0C] = {0xB5, 0x00};
  bus.events.clear();
  BQ25896::Faults latched = {};
  BQ25896::Faults present = {};
  check(charger.readFaults(latched, present), "bq25896 fault read");
  check(latched.watchdog && !latched.boost && latched.charge == BQ25896::ChargeFault::SAFETY_TIMER
            && latched.battery == false && latched.ntc == BQ25896::NtcFault::COLD,
        "bq25896 latched faults decoded");
  check(!present.watchdog && present.charge == BQ25896::ChargeFault::NORMAL
            && present.ntc == BQ25896::NtcFault::NORMAL,
        "bq25896 present faults decoded from the second read");
  check(bus.events == std::vector<std::string> {"read 0C 1", "read 0C 1"},
        "bq25896 REG0C is two single-byte reads");
  struct FaultCase {
    uint8_t raw;
    BQ25896::ChargeFault charge;
    BQ25896::NtcFault ntc;
  };
  const FaultCase faultCases[] = {
      {0x10, BQ25896::ChargeFault::INPUT,            BQ25896::NtcFault::NORMAL },
      {0x22, BQ25896::ChargeFault::THERMAL_SHUTDOWN, BQ25896::NtcFault::WARM   },
      {0x03, BQ25896::ChargeFault::NORMAL,           BQ25896::NtcFault::COOL   },
      {0x06, BQ25896::ChargeFault::NORMAL,           BQ25896::NtcFault::HOT    },
      {0x01, BQ25896::ChargeFault::NORMAL,           BQ25896::NtcFault::UNKNOWN},
      {0x04, BQ25896::ChargeFault::NORMAL,           BQ25896::NtcFault::UNKNOWN},
      {0x07, BQ25896::ChargeFault::NORMAL,           BQ25896::NtcFault::UNKNOWN},
  };
  for (const auto &c : faultCases) {
    bus.script[0x0C] = {c.raw, c.raw};
    check(
        charger.readFaults(latched, present) && present.charge == c.charge && present.ntc == c.ntc,
        "bq25896 REG0C decode " + hex(c.raw));
  }
  bus.script[0x0C] = {0x48, 0x48};
  check(charger.readFaults(latched, present) && present.boost && present.battery,
        "bq25896 boost and battery fault bits");

  // A failed second REG0C read leaves both outputs as they were.
  BQ25896::Faults keptLatched = {true, true, BQ25896::ChargeFault::INPUT, true,
                                 BQ25896::NtcFault::HOT};
  BQ25896::Faults keptPresent = keptLatched;
  bus.failAt = bus.transfers() + 1;
  check(!charger.readFaults(keptLatched, keptPresent) && keptLatched.ntc == BQ25896::NtcFault::HOT
            && keptPresent.charge == BQ25896::ChargeFault::INPUT,
        "bq25896 fault read failure leaves the outputs untouched");
  bus.failAt = -1;

  // Ship mode: REG09 BATFET_DIS bit 5, BATFET_DLY bit 3, FORCE_ICO bit 7
  // written 0. Reset value 0100 0100; FORCE_ICO set here to catch a write back.
  bus.regs[0x0B] = 0x02;  // bit 1 always reads 1, no input
  bus.regs[0x09] = 0xC4;
  check(charger.shipMode(false) && bus.regs[0x09] == 0x64, "bq25896 ship mode now");
  bus.regs[0x09] = 0xC4;
  check(charger.shipMode(true) && bus.regs[0x09] == 0x6C, "bq25896 ship mode after tSM_DLY");
  // PUMPX_UP (bit 1) and PUMPX_DN (bit 0) read 1 while a pulse sequence runs.
  bus.regs[0x09] = 0xC7;
  check(charger.shipMode(false) && bus.regs[0x09] == 0x64,
        "bq25896 ship mode writes FORCE_ICO and PUMPX 0");
  bus.regs[0x09] = 0x44;
  bus.writes.clear();
  bus.regs[0x0B] = 0x06;  // PG_STAT
  check(!charger.shipMode(false) && bus.writes.empty(), "bq25896 ship mode refused on power good");
  bus.regs[0x0B] = 0x22;  // VBUS_STAT 001
  check(!charger.shipMode(false) && bus.writes.empty(), "bq25896 ship mode refused on an input");
  check(bus.misuses.empty(), "bq25896 never reads REG0C inside a multi-byte transfer");

  bus.fail = true;
  BQ25896::Monitor keptMonitor = {1, 2, 3, 4, 5, true, true};
  check(!charger.probe() && !charger.disableWatchdog() && !charger.readMonitor(keptMonitor)
            && keptMonitor.batteryMv == 1 && !charger.shipMode(false),
        "bq25896 bus error is reported and the monitor is untouched");
}

void testTca9554(void) {
  FakeBus bus(AddressMode::FIXED);
  TCA9554 io(bus);
  // Power-up defaults, Table 3: output 0xFF, polarity 0x00, configuration 0xFF.
  bus.regs[0x01] = 0xFF;
  bus.regs[0x02] = 0x00;
  bus.regs[0x03] = 0xFF;

  check(io.setOutput(7, false), "tca9554 set output");
  check(bus.writes == WriteLog {{0x01, 0x7F}, {0x03, 0x7F}},
        "tca9554 writes the level (0x01) before the direction (0x03)");
  check(io.write(7, true) && bus.regs[0x01] == 0xFF, "tca9554 write high");
  check(io.setInput(7) && bus.regs[0x03] == 0xFF, "tca9554 back to input");
  check(io.setPolarity(3, true) && bus.regs[0x02] == 0x08, "tca9554 polarity bit 3");
  check(io.setPolarity(3, false) && bus.regs[0x02] == 0x00, "tca9554 polarity cleared");

  bus.regs[0x00] = 0x08;
  bool level = false;
  check(io.read(3, level) && level, "tca9554 read input bit 3");
  check(io.read(2, level) && !level, "tca9554 read input bit 2");

  bus.writes.clear();
  check(!io.read(8, level) && !io.setOutput(8, true) && !io.setInput(8) && !io.write(8, false)
            && !io.setPolarity(8, true) && bus.writes.empty(),
        "tca9554 pin 8 refused with no write");

  // A NACK on the direction write leaves the pin an input: the level went
  // first, so the pin never drove a stale value.
  bus.regs[0x01] = 0xFF;
  bus.regs[0x03] = 0xFF;
  bus.failAt = bus.transfers() + 2;  // read 01, write 01, read 03 fails
  check(!io.setOutput(0, false) && bus.regs[0x01] == 0xFE && bus.regs[0x03] == 0xFF,
        "tca9554 failed direction write leaves the pin an input");
  check(bus.misuses.empty(), "tca9554 every access is one byte");
}

/**
 * TCA8418 model: one byte per transfer, the FIFO pops on a KEY_EVENT_A read
 * (section 8.6.2.4), KEY_LCK_EC reports the count (section 8.6.2.3), INT_STAT
 * clears on a written 1 except K_INT while events are queued (section
 * 8.6.2.2), and an overflow follows Table 6 with the erratum of section
 * 8.6.4.1: OVR_FLOW_INT latches only when OVR_FLOW_M and OVR_FLOW_IEN are both
 * set in CFG.
 */
class FakeKeypad final: public RegisterBus {
 public:
  std::map<uint8_t, uint8_t> regs;
  std::deque<uint8_t> fifo;
  std::vector<std::string> events;
  WriteLog writes;
  std::vector<std::string> misuses;
  uint8_t intStat = 0;
  bool locked = false;
  int failAt = -1;
  // After this many pops, push `late` into the FIFO, to model an event that
  // arrives during a drain.
  int pushAfterPops = -1;
  uint8_t late = 0;

  void press(uint8_t raw) {
    intStat |= 0x01;
    if (fifo.size() < 10) {
      fifo.push_back(raw);
      return;
    }
    const uint8_t cfg = regs[0x01];
    if ((cfg & 0x20) != 0) {
      fifo.pop_front();
      fifo.push_back(raw);
    }
    if ((cfg & 0x28) == 0x28) {
      intStat |= 0x08;
    }
  }

  bool read(uint8_t reg, uint8_t *data, size_t length) override {
    if (m_Transfers++ == failAt) {
      return false;
    }
    if (length != 1) {
      misuses.push_back("multi-byte read of " + hex(reg));
    }
    events.push_back("read " + hex(reg));
    switch (reg) {
      case 0x02:
        data[0] = intStat;
        break;
      case 0x03:
        data[0] = static_cast<uint8_t>((locked ? 0x40 : 0) | fifo.size());
        break;
      case 0x04:
        data[0] = 0;
        if (!fifo.empty()) {
          data[0] = fifo.front();
          fifo.pop_front();
          if (++m_Pops == pushAfterPops) {
            press(late);
          }
        }
        break;
      default:
        data[0] = regs[reg];
        break;
    }
    return true;
  }

  bool write(uint8_t reg, const uint8_t *data, size_t length) override {
    if (m_Transfers++ == failAt) {
      return false;
    }
    if (length != 1) {
      misuses.push_back("multi-byte write of " + hex(reg));
    }
    events.push_back("write " + hex(reg));
    writes.emplace_back(reg, data[0]);
    if (reg == 0x02) {
      intStat = static_cast<uint8_t>(intStat & ~(data[0] & 0x1F));
      if (!fifo.empty()) {
        intStat |= 0x01;
      }
    } else if (reg == 0x03) {
      locked = (data[0] & 0x40) != 0;
    } else {
      regs[reg] = data[0];
    }
    return true;
  }

  int transfers(void) const { return m_Transfers; }
  int pops(void) const { return m_Pops; }

 private:
  int m_Transfers = 0;
  int m_Pops = 0;
};

void testTca8418(void) {
  // Table 1, 2 and 3 values, with bit 7 the press flag (section 8.3.1.3).
  struct DecodeCase {
    uint8_t raw;
    bool press;
    TCA8418::Source source;
    uint8_t row;
    uint8_t column;
  };
  const DecodeCase decodes[] = {
      {0x81, true,  TCA8418::Source::MATRIX,     0, 0}, // key 1, R0 C0
      {0xA0, true,  TCA8418::Source::MATRIX,     3, 1}, // key 32, Table 5
      {0x2D, false, TCA8418::Source::MATRIX,     4, 4}, // key 45 release
      {0x0A, false, TCA8418::Source::MATRIX,     0, 9}, // key 10, R0 C9
      {0xD0, true,  TCA8418::Source::MATRIX,     7, 9}, // key 80, R7 C9
      {0xE1, true,  TCA8418::Source::GPI_ROW,    0, 0}, // 97, R0
      {0x68, false, TCA8418::Source::GPI_ROW,    7, 0}, // 104, R7
      {0xE9, true,  TCA8418::Source::GPI_COLUMN, 0, 0}, // 105, C0
      {0x72, false, TCA8418::Source::GPI_COLUMN, 0, 9}, // 114, C9
  };
  for (const auto &c : decodes) {
    TCA8418::Event e = {};
    check(TCA8418::decode(c.raw, e) && e.press == c.press && e.source == c.source && e.row == c.row
              && e.column == c.column && e.code == (c.raw & 0x7F),
          "tca8418 decode " + hex(c.raw));
  }
  for (uint8_t raw : {0x00, 0x80, 0x51, 0x60, 0xE0, 0x73, 0x7F}) {
    TCA8418::Event e = {};
    check(!TCA8418::decode(raw, e), "tca8418 rejects code " + hex(raw));
  }

  // begin(): KP_GPIO1 0x1D rows, KP_GPIO2 0x1E columns 0-7, KP_GPIO3 0x1F
  // columns 8-9, then CFG 0x01 with OVR_FLOW_M (bit 5), OVR_FLOW_IEN (bit 3)
  // and KE_IEN (bit 0).
  FakeKeypad pad;
  pad.locked = true;
  pad.press(0x81);
  pad.press(0x01);
  check(TCA8418(pad).begin(4, 10), "tca8418 begin 4 x 10");
  check(pad.regs[0x1D] == 0x0F && pad.regs[0x1E] == 0xFF && pad.regs[0x1F] == 0x03,
        "tca8418 matrix R0-R3, C0-C9");
  check(pad.regs[0x01] == 0x29, "tca8418 CFG enables key events and the overflow pair");
  // Enable what you decode: K_INT (bit 0) and OVR_FLOW_INT (bit 3) of
  // INT_STAT are the two bits read() decodes, and CFG enables both. The
  // overflow interrupt needs OVR_FLOW_M as well (section 8.6.4.1).
  check(((pad.regs[0x01] & 0x01) != 0) && ((pad.regs[0x01] & 0x28) == 0x28),
        "tca8418 enabled interrupts match the decoded status bits");
  check(!pad.locked && pad.fifo.empty() && pad.intStat == 0,
        "tca8418 begin unlocks, drains stale events and clears INT_STAT");
  check(!pad.writes.empty() && pad.writes.back() == std::pair<uint8_t, uint8_t>(0x02, 0x1F),
        "tca8418 begin ends by clearing every INT_STAT bit");

  FakeKeypad narrow;
  check(TCA8418(narrow).begin(8, 8) && narrow.regs[0x1D] == 0xFF && narrow.regs[0x1E] == 0xFF
            && narrow.regs[0x1F] == 0x00,
        "tca8418 begin 8 x 8 leaves C8 and C9 GPIO");
  FakeKeypad refused;
  TCA8418 refusedPad(refused);
  check(!refusedPad.begin(0, 4) && !refusedPad.begin(9, 4) && !refusedPad.begin(4, 0)
            && !refusedPad.begin(4, 11) && refused.transfers() == 0,
        "tca8418 begin refuses a matrix outside 8 x 10 with no transfer");

  // Section 8.3.1.3 with the Table 5 sequence.
  TCA8418 keypad(pad);
  const uint8_t sequence[] = {0x81, 0xA0, 0x01, 0x20, 0x97, 0x17, 0xAD, 0xA9, 0x29, 0x2D};
  for (uint8_t raw : sequence) {
    pad.press(raw);
  }
  pad.events.clear();
  pad.writes.clear();
  TCA8418::Batch batch = {};
  check(keypad.read(batch) && batch.count == 10 && !batch.overflow, "tca8418 reads ten events");
  bool same = true;
  for (uint8_t i = 0; i < batch.count; i++) {
    same = same && (batch.events[i].code == (sequence[i] & 0x7F))
           && (batch.events[i].press == ((sequence[i] & 0x80) != 0));
  }
  check(same, "tca8418 events in FIFO order");
  std::vector<std::string> expected = {"read 02", "read 03"};
  for (int i = 0; i < 10; i++) {
    expected.push_back("read 04");
  }
  expected.push_back("write 02");
  check(pad.events == expected, "tca8418 INT_STAT, KEY_LCK_EC, ten KEY_EVENT_A pops, clear");
  check(pad.writes == WriteLog {{0x02, 0x01}} && pad.intStat == 0,
        "tca8418 clears K_INT once the FIFO is empty");

  // Empty FIFO: nothing pending, nothing to clear.
  pad.events.clear();
  check(keypad.read(batch) && batch.count == 0 && !batch.overflow
            && pad.events == std::vector<std::string> {"read 02", "read 03"},
        "tca8418 empty read writes nothing");

  // Overflow, Table 6 with OVR_FLOW_M = 1: the eleventh event pushes the first
  // out and OVR_FLOW_INT latches.
  for (uint8_t raw : sequence) {
    pad.press(raw);
  }
  pad.press(0x82);
  pad.writes.clear();
  check(keypad.read(batch) && batch.count == 10 && batch.overflow && batch.events[0].code == 32
            && batch.events[9].code == 2,
        "tca8418 overflow keeps the newest ten and reports it");
  check(pad.writes == WriteLog {{0x02, 0x09}} && pad.intStat == 0,
        "tca8418 clears OVR_FLOW_INT with K_INT");

  // An undecodable code is popped and dropped.
  pad.press(0x51);
  pad.press(0x81);
  check(keypad.read(batch) && batch.count == 1 && batch.events[0].code == 1 && pad.fifo.empty(),
        "tca8418 drops a code outside the event tables");

  // An event that lands during the drain keeps K_INT, so INT stays asserted.
  pad.press(0x81);
  pad.press(0x01);
  pad.pushAfterPops = pad.pops() + 1;  // right after the first pop of this read
  pad.late = 0x82;
  check(keypad.read(batch) && batch.count == 2 && (pad.intStat & 0x01) != 0 && pad.fifo.size() == 1,
        "tca8418 an event during the drain keeps K_INT set");

  // A NACK part way through the drain delivers nothing.
  TCA8418::Batch kept = {};
  kept.count = 7;
  pad.press(0x81);
  pad.failAt = pad.transfers() + 2;  // INT_STAT, KEY_LCK_EC, then the first pop fails
  check(!keypad.read(kept) && kept.count == 7, "tca8418 failed drain leaves the batch untouched");
  pad.failAt = -1;
  pad.fifo.clear();
  pad.press(0x81);
  pad.failAt = pad.transfers() + 3;  // the INT_STAT clear fails
  check(keypad.read(kept) && kept.count == 1 && kept.events[0].code == 1 && kept.clearFailed
            && (pad.intStat & 0x01) != 0,
        "tca8418 failed clear still delivers the drained events and reports it");
  pad.failAt = -1;
  check(keypad.read(kept) && kept.count == 0 && !kept.clearFailed && pad.intStat == 0,
        "tca8418 the next read clears the latched K_INT");
  check(pad.misuses.empty(), "tca8418 every access is one byte");
}

/**
 * CST9217 model. RSTn low resets the part; after release it NACKs every
 * packet until 100 ms (TRON, section 10.5) of driver waits have passed, so a
 * driver that skips the wait fails. The attribute block answers only in
 * command mode (entered by writing D1 01, vendor protocol), otherwise it reads
 * zeros. Every packet, its Tbuf gap and each reset edge share one log.
 */
class FakeTouch final: public CST9217::Port {
 public:
  std::vector<std::string> events;
  std::map<uint16_t, std::vector<uint8_t>> attributes;
  std::deque<std::vector<uint8_t>> frames;
  std::set<int> failTransfers;  // packet indices that NACK
  bool echoHandshake = true;
  bool echoCommand = true;
  bool asleep = false;
  int resets = 0;
  uint32_t delayed = 0;

  bool write(const uint8_t *tx, size_t length) override {
    std::string s = "write";
    for (size_t i = 0; i < length; i++) {
      s += ' ' + hex(tx[i]);
    }
    events.push_back(s);
    if (!accept()) {
      return false;
    }
    if ((length == 2) && (tx[0] == 0xD1)) {
      if (tx[1] == 0x01) {
        m_Command = true;
        m_Mode = echoCommand ? 0x01 : 0x00;
      } else if (tx[1] == 0x1E) {
        m_Mode = echoHandshake ? 0x1E : 0x00;
      } else if (tx[1] == 0x05) {
        asleep = true;
      }
    }
    return true;
  }

  bool writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength) override {
    std::string s = "read";
    for (size_t i = 0; i < txLength; i++) {
      s += ' ' + hex(tx[i]);
    }
    events.push_back(s + ' ' + std::to_string(rxLength));
    if (!accept() || (txLength != 2)) {
      return false;
    }
    const uint16_t reg = static_cast<uint16_t>((tx[0] << 8) | tx[1]);
    std::vector<uint8_t> reply(rxLength, 0);
    if (reg == 0xD000) {
      if (!frames.empty()) {
        reply = frames.front();
        frames.pop_front();
      }
    } else if (reg == 0x0002) {
      reply[1] = m_Mode;
    } else if (m_Command && (attributes.count(reg) != 0)) {
      reply = attributes[reg];
    }
    for (size_t i = 0; i < rxLength; i++) {
      rx[i] = (i < reply.size()) ? reply[i] : 0;
    }
    return true;
  }

  void setReset(bool asserted) override {
    events.push_back(asserted ? "reset-low" : "reset-high");
    if (asserted) {
      resets++;
      m_Command = false;
      asleep = false;
      m_Mode = 0;
    }
    m_SinceRelease = 0;
    m_InReset = asserted;
  }

  void delayUs(uint32_t us) override {
    delayed += us;
    m_SinceRelease += us;
    events.push_back("delay " + std::to_string(us));
  }

 private:
  bool accept(void) {
    const int index = m_Packets++;
    return !m_InReset && (m_SinceRelease >= 100'000) && (failTransfers.count(index) == 0);
  }

  int m_Packets = 0;
  uint32_t m_SinceRelease = 100'000;  // powered up long ago
  bool m_InReset = false;
  bool m_Command = false;
  uint8_t m_Mode = 0;
};

void loadIdentity(FakeTouch &touch, uint16_t chip, uint32_t firmware) {
  // Little-endian words, SensorLib getAttribute(): checkcode with 0xCACA in
  // its high half, 466 x 466, project 0x1234, chip type, firmware, checksum.
  touch.attributes[0xD1FC] = {0x00, 0x00, 0xCA, 0xCA};
  touch.attributes[0xD1F8] = {0xD2, 0x01, 0xD2, 0x01};
  touch.attributes[0xD204] = {0x34, 0x12, static_cast<uint8_t>(chip & 0xFF),
                              static_cast<uint8_t>(chip >> 8)};
  touch.attributes[0xD208] = {static_cast<uint8_t>(firmware),
                              static_cast<uint8_t>(firmware >> 8),
                              static_cast<uint8_t>(firmware >> 16),
                              static_cast<uint8_t>(firmware >> 24),
                              0x78,
                              0x56,
                              0x34,
                              0x12};
}

/** True when every packet in the log is immediately preceded by a >= 20 us wait. */
bool everyPacketPaced(const std::vector<std::string> &events) {
  for (size_t i = 0; i < events.size(); i++) {
    if ((events[i].rfind("write", 0) == 0) || (events[i].rfind("read", 0) == 0)) {
      if ((i == 0) || (events[i - 1].rfind("delay ", 0) != 0)
          || (std::stoul(events[i - 1].substr(6)) < 20)) {
        return false;
      }
    }
  }
  return true;
}

void testCst9217Frames(void) {
  // Vendor frame: byte 6 the 0xAB marker, byte 5 the count, point 0 at 0,
  // point 1 at 7; id in the high nibble of the first byte, event 6 pressed,
  // x = b1 << 4 | b3 >> 4, y = b2 << 4 | b3 & 0x0F.
  const uint8_t one[CST9217::FRAME_BYTES] = {0x06, 0x12, 0x0A, 0x3B, 0x00, 0x01, 0xAB, 0x00,
                                             0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  CST9217::Touch t = CST9217::decodeFrame(one);
  check(t.valid && !t.cover && t.count == 1 && t.points[0].id == 0 && t.points[0].x == 0x123
            && t.points[0].y == 0x0AB,
        "cst9217 one point decoded");

  const uint8_t two[CST9217::FRAME_BYTES] = {0x06, 0x12, 0x0A, 0x3B, 0x00, 0x02, 0xAB, 0x16,
                                             0x20, 0x30, 0x45, 0x00, 0x00, 0x00, 0x00};
  t = CST9217::decodeFrame(two);
  check(t.valid && t.count == 2 && t.points[1].id == 1 && t.points[1].x == 0x204
            && t.points[1].y == 0x305,
        "cst9217 second point starts at byte 7");

  uint8_t frame[CST9217::FRAME_BYTES] = {};
  std::copy(std::begin(one), std::end(one), frame);
  frame[6] = 0x00;
  check(!CST9217::decodeFrame(frame).valid, "cst9217 frame without the 0xAB marker is invalid");
  std::copy(std::begin(one), std::end(one), frame);
  frame[0] = 0xAB;
  check(!CST9217::decodeFrame(frame).valid, "cst9217 frame starting with the marker is invalid");
  frame[0] = 0x00;
  check(!CST9217::decodeFrame(frame).valid, "cst9217 frame starting with 0 is invalid");
  std::copy(std::begin(one), std::end(one), frame);
  frame[5] = 0x03;
  check(!CST9217::decodeFrame(frame).valid, "cst9217 more than two points is invalid");
  frame[5] = 0x80;  // count 0, bit 7 is not part of the count
  t = CST9217::decodeFrame(frame);
  check(!t.valid && t.count == 0,
        "cst9217 zero points is invalid no-data, matching the vendor decoder");
  std::copy(std::begin(one), std::end(one), frame);
  frame[4] = 0x80;
  t = CST9217::decodeFrame(frame);
  check(t.valid && t.cover && t.count == 0, "cst9217 cover gesture reports no points");
  std::copy(std::begin(one), std::end(one), frame);
  frame[0] = 0x04;  // lifted
  t = CST9217::decodeFrame(frame);
  check(t.valid && t.count == 0, "cst9217 a point that is not pressed is dropped");
  frame[0] = 0x26;  // id 2
  t = CST9217::decodeFrame(frame);
  check(t.valid && t.count == 0, "cst9217 a point id of 2 or more is dropped");
}

void testCst9217(void) {
  // Section 10.4 Tbuf 20 us, section 10.5 TRST 0.1 ms and TRON 100 ms.
  check(CST9217::ADDRESS == 0x5A && CST9217::TBUF_US >= 20 && CST9217::RESET_PULSE_US >= 100
            && CST9217::RESET_READY_US >= 100'000,
        "cst9217 address and timing honour sections 10.4 and 10.5");

  FakeTouch touch;
  loadIdentity(touch, 0x9217, 0x00010203);
  CST9217 panel(touch);
  CST9217::Identity id = {};
  check(panel.identify(id), "cst9217 identify");
  check(id.chipType == 0x9217 && id.projectId == 0x1234 && id.resolutionX == 466
            && id.resolutionY == 466 && id.firmwareVersion == 0x00010203
            && id.firmwareChecksum == 0x12345678,
        "cst9217 attribute block decoded little endian");
  check(touch.resets == 2 && touch.events.back() == "delay 100000",
        "cst9217 identify ends with a reset back to dynamic mode");
  check(touch.events.size() > 4 && touch.events[0] == "reset-low" && touch.events[1] == "delay 1000"
            && touch.events[2] == "reset-high" && touch.events[3] == "delay 100000",
        "cst9217 reset pulse then the TRON wait");
  const std::vector<std::string> packets = {"write D1 01", "read D1 FC 4", "read D1 F8 4",
                                            "read D2 04 4", "read D2 08 8"};
  std::vector<std::string> seen;
  for (const auto &e : touch.events) {
    if ((e.rfind("write", 0) == 0) || (e.rfind("read", 0) == 0)) {
      seen.push_back(e);
    }
  }
  check(seen == packets, "cst9217 identify packets in vendor order");
  check(everyPacketPaced(touch.events), "cst9217 every identify packet follows a Tbuf wait");

  // A NACK on the first attempt is retried after a fresh reset.
  FakeTouch flaky;
  loadIdentity(flaky, 0x9220, 0x00010203);
  flaky.failTransfers = {0};
  CST9217 flakyPanel(flaky);
  check(flakyPanel.identify(id) && id.chipType == 0x9220 && flaky.resets == 3,
        "cst9217 identify retries a NACK with a reset and accepts the CST9220");

  // A bad checkcode is retried IDENTIFY_ATTEMPTS times, and the spend is the
  // bound the header states: 3 * (1 ms + 100 ms + 10 ms + 5 * 20 us).
  FakeTouch garbled;
  loadIdentity(garbled, 0x9217, 0x00010203);
  garbled.attributes[0xD1FC] = {0x00, 0x00, 0xCA, 0xCB};
  check(!CST9217(garbled).identify(id) && garbled.resets == 4,
        "cst9217 bad checkcode fails after three attempts and a final reset");
  check(garbled.delayed == 434'300, "cst9217 failing identify spends the stated 434.3 ms");
  check(garbled.events.back() == "delay 100000", "cst9217 a failed identify ends reset");

  FakeTouch empty;
  loadIdentity(empty, 0x9217, 0xA5A5A5A5);
  check(!CST9217(empty).identify(id) && empty.resets == 2,
        "cst9217 no firmware fails at once and leaves command mode by reset");
  // The vendor order: the firmware word is checked before the checkcode, so a
  // blank part with no valid checkcode either still fails at once.
  FakeTouch blank;
  loadIdentity(blank, 0x9217, 0xA5A5A5A5);
  blank.attributes[0xD1FC] = {0xFF, 0xFF, 0xFF, 0xFF};
  check(!CST9217(blank).identify(id) && blank.resets == 2,
        "cst9217 blank part fails at once even with a bad checkcode");
  FakeTouch stranger;
  loadIdentity(stranger, 0x1234, 0x00010203);
  check(!CST9217(stranger).identify(id) && stranger.resets == 2
            && stranger.events.back() == "delay 100000",
        "cst9217 unknown chip type fails at once and leaves command mode by reset");

  // Touch read: D0 00 then 15 bytes, then the D0 00 AB acknowledge.
  touch.events.clear();
  touch.frames.push_back({0x06, 0x12, 0x0A, 0x3B, 0x00, 0x01, 0xAB, 0, 0, 0, 0, 0, 0, 0, 0});
  CST9217::Touch t = {};
  check(panel.read(t) && t.valid && t.count == 1 && t.points[0].x == 0x123, "cst9217 touch read");
  check(touch.events
            == std::vector<std::string> {"delay 20", "read D0 00 15", "delay 20", "write D0 00 AB"},
        "cst9217 read then acknowledge, each after a Tbuf wait");
  touch.frames.push_back(std::vector<uint8_t>(15, 0));
  touch.events.clear();
  check(panel.read(t) && !t.valid && touch.events.back() == "write D0 00 AB",
        "cst9217 a frame without new data is acknowledged and reported invalid");
  // An acknowledged frame that carries the marker but zero points is no data:
  // the read still acknowledges it and the previous sample does not survive.
  touch.frames.push_back({0x06, 0, 0, 0, 0, 0, 0xAB, 0, 0, 0, 0, 0, 0, 0, 0});
  t.valid = true;
  t.count = 1;
  check(panel.read(t) && !t.valid && t.count == 0,
        "cst9217 a zero-point ACK frame replaces the previous touch with no data");

  FakeTouch dead;
  CST9217 deadPanel(dead);
  dead.failTransfers = {0};
  CST9217::Touch keptTouch = {true, false, 1, {}};
  check(!deadPanel.read(keptTouch) && keptTouch.valid, "cst9217 read NACK is reported");
  dead.failTransfers = {2};
  check(!deadPanel.read(keptTouch) && keptTouch.valid, "cst9217 acknowledge NACK is reported");

  // Sleep: the vendor handshake, then D1 01 echoed in 0x0002, then D1 05.
  touch.events.clear();
  check(panel.sleep() && touch.asleep, "cst9217 sleep");
  seen.clear();
  for (const auto &e : touch.events) {
    if ((e.rfind("write", 0) == 0) || (e.rfind("read", 0) == 0)) {
      seen.push_back(e);
    }
  }
  check(seen
            == std::vector<std::string> {"write D1 1E", "write D1 1E", "read 00 02 4",
                                         "write D1 01", "read 00 02 2", "write D1 05"},
        "cst9217 sleep packets in vendor order");
  check(everyPacketPaced(touch.events), "cst9217 every sleep packet follows a Tbuf wait");

  FakeTouch deaf;
  deaf.echoHandshake = false;
  check(!CST9217(deaf).sleep() && !deaf.asleep, "cst9217 sleep refused without a handshake echo");
  size_t retries = 0;
  for (const auto &e : deaf.events) {
    retries += (e == "delay 200000") ? 1 : 0;
    check(e != "write D1 05", "cst9217 no sleep command after a failed handshake");
  }
  check(retries == 2, "cst9217 handshake tries three times, 200 ms apart");

  FakeTouch stubborn;
  stubborn.echoCommand = false;
  check(!CST9217(stubborn).sleep() && !stubborn.asleep,
        "cst9217 sleep refused when command mode is not echoed");

  check(panel.identify(id) && !touch.asleep, "cst9217 identify wakes a sleeping part by reset");
}

/**
 * GT911 port model. Every register byte and frame layout is the vendor code
 * cited in lib/hal/GT911.h; this fake answers the two-byte commands the driver
 * sends and records the bus, reset and interrupt events in order.
 */
class FakeGT911 final: public GT911::Port {
 public:
  struct Write {
    uint8_t address;
    std::vector<uint8_t> bytes;
  };
  struct Transfer {
    uint8_t address;
    std::vector<uint8_t> tx;
    size_t rxLength;
  };

  std::vector<Write> writes;
  std::vector<Transfer> reads;
  std::vector<uint32_t> delays;
  std::vector<bool> reset;
  std::vector<bool> interrupt;
  uint8_t onlyAddress = 0;  // 0 accepts both; otherwise only this address
  bool resetWired = false;
  bool interruptWired = false;
  bool failWrite = false;
  bool failWriteRead = false;
  uint8_t status = 0;
  uint8_t points[40] = {};
  uint8_t refresh = 0;
  uint8_t touchCount = 0;

  bool accepts(uint8_t address) const { return (onlyAddress == 0) || (onlyAddress == address); }

  bool write(uint8_t address, const uint8_t *tx, size_t length) override {
    writes.push_back({address, std::vector<uint8_t>(tx, tx + length)});
    return !failWrite && accepts(address);
  }

  bool writeRead(uint8_t address,
                 const uint8_t *tx,
                 size_t txLength,
                 uint8_t *rx,
                 size_t rxLength) override {
    reads.push_back({address, std::vector<uint8_t>(tx, tx + txLength), rxLength});
    if (failWriteRead || !accepts(address) || (txLength != 2)) {
      return false;
    }
    std::fill(rx, rx + rxLength, 0);
    const uint8_t hi = tx[0];
    const uint8_t lo = tx[1];
    if ((hi == 0x81) && (lo == 0x4E)) {
      if (rxLength != 41) {
        return false;
      }
      rx[0] = status;
      std::copy(std::begin(points), std::end(points), &rx[1]);
      return true;
    }
    if ((hi == 0x80) && (lo == 0x56)) {
      if (rxLength != 1) {
        return false;
      }
      rx[0] = refresh;
      return true;
    }
    if ((hi == 0x80) && (lo == 0x4C)) {
      if (rxLength != 1) {
        return false;
      }
      rx[0] = touchCount;
      return true;
    }
    if ((hi == 0x80) && (lo == 0x47)) {
      if (rxLength != 184) {
        return false;
      }
      for (size_t i = 0; i < rxLength; ++i) {
        rx[i] = static_cast<uint8_t>(i);
      }
      return true;
    }
    return false;
  }

  void delayMs(uint32_t ms) override { delays.push_back(ms); }
  bool hasResetPin(void) const override { return resetWired; }
  bool hasInterruptPin(void) const override { return interruptWired; }
  void setReset(bool asserted) override { reset.push_back(asserted); }
  void setInterrupt(bool asserted) override { interrupt.push_back(asserted); }
};

void testGt911(void) {
  check(GT911::checksum(std::vector<uint8_t> {0x01, 0x02, 0x03}.data(), 3) == 0xFA,
        "gt911 checksum is the two's complement of the byte sum");
  {
    std::vector<uint8_t> payload(184);
    for (size_t i = 0; i < payload.size(); ++i) {
      payload[i] = static_cast<uint8_t>(i);
    }
    check(GT911::checksum(payload.data(), payload.size()) == 0x3C,
          "gt911 0..183 configuration checksum is 0x3C");
  }

  // Frame decode: status 0x80 ready plus the count low nibble, and each
  // 8-byte point is id, x, y, size little endian, reserved.
  {
    uint8_t frame[40] = {};
    frame[0] = 5;
    frame[1] = 0x34;
    frame[2] = 0x12;
    frame[3] = 0x78;
    frame[4] = 0x56;
    frame[5] = 0x10;
    frame[6] = 0x00;
    GT911::Touch touch = GT911::decodeFrame(0x81, frame, sizeof(frame));
    check(touch.valid && touch.count == 1 && touch.points[0].id == 5 && touch.points[0].x == 0x1234
              && touch.points[0].y == 0x5678 && touch.points[0].size == 0x0010,
          "gt911 one point is decoded from the vendor 8-byte record");
    check(!GT911::decodeFrame(0x01, frame, sizeof(frame)).valid,
          "gt911 without the ready bit is not a valid frame");
    check(GT911::decodeFrame(0x80, frame, sizeof(frame)).valid,
          "gt911 ready with zero points is a valid empty frame");
    frame[0] = 5;
    check(!GT911::decodeFrame(0x86, frame, 20).valid,
          "gt911 a short frame with too few point bytes is refused");
    const GT911::Touch clamped = GT911::decodeFrame(0x8F, frame, sizeof(frame));
    check(clamped.valid && clamped.count == GT911::MAX_POINTS,
          "gt911 a count above five is clamped to five points");
  }

  // Initialisation: reset pulse, fail at the first address, toggle and accept
  // the second, wake pulse, then the refresh-rate nibble.
  {
    FakeGT911 fake;
    fake.onlyAddress = GT911::ADDRESS_2;
    fake.resetWired = true;
    fake.interruptWired = true;
    fake.refresh = 3;
    GT911 driver(fake);
    check(driver.init() && driver.ready(), "gt911 init accepts the alternate address");
    check(driver.address() == GT911::ADDRESS_2 && driver.refreshRate() == 8,
          "gt911 keeps the answering address and decodes 5 + low nibble");
    check(fake.reset == std::vector<bool>({true, false}), "gt911 init pulses the reset pin");
    check(fake.interrupt == std::vector<bool>({true, false}),
          "gt911 init wakes through the interrupt pin");
    check(fake.delays == std::vector<uint32_t>({5, 1, 58, 2}),
          "gt911 reset, retry and wake timings match the vendor code");
    check(fake.writes.size() == 2 && fake.writes[0].address == GT911::ADDRESS_1
              && fake.writes[1].address == GT911::ADDRESS_2
              && fake.writes[0].bytes == std::vector<uint8_t> {0x81, 0x4E, 0x00}
              && fake.writes[1].bytes == std::vector<uint8_t> {0x81, 0x4E, 0x00},
          "gt911 init writes the status clear to both addresses in order");
    check(fake.reads.size() == 1 && fake.reads[0].address == GT911::ADDRESS_2
              && fake.reads[0].tx == std::vector<uint8_t> {0x80, 0x56}
              && fake.reads[0].rxLength == 1,
          "gt911 init reads the refresh rate after waking");
  }

  // A part that never answers is tried six times and fails closed.
  {
    FakeGT911 fake;
    fake.onlyAddress = 0x7F;
    GT911 driver(fake);
    check(!driver.init() && !driver.ready(), "gt911 init fails after six tries");
    check(fake.writes.size() == GT911::INIT_RETRIES, "gt911 six init writes");
    check(fake.writes[0].address == GT911::ADDRESS_1 && fake.writes[1].address == GT911::ADDRESS_2
              && fake.writes[2].address == GT911::ADDRESS_1,
          "gt911 toggles the two addresses after each NACK");
    check(fake.delays == std::vector<uint32_t>(6, 1), "gt911 waits 1 ms between tries");
  }

  // Read: a ready frame is decoded and the status cleared; no-ready leaves the
  // previous sample alone; a bus error is reported.
  {
    FakeGT911 fake;
    fake.refresh = 0;
    GT911 driver(fake);
    check(driver.init(), "gt911 test driver initialises");
    fake.points[0] = 2;
    fake.points[1] = 0x34;
    fake.points[2] = 0x12;
    fake.points[3] = 0xCD;
    fake.points[4] = 0xAB;
    fake.points[5] = 0x01;
    fake.points[6] = 0x00;
    fake.status = 0x81;
    const size_t writesBefore = fake.writes.size();
    GT911::Touch touch = {};
    check(driver.read(touch) && touch.valid && touch.count == 1 && touch.points[0].id == 2
              && touch.points[0].x == 0x1234 && touch.points[0].y == 0xABCD
              && touch.points[0].size == 0x0001,
          "gt911 read decodes a ready frame");
    check(fake.reads.back().tx == std::vector<uint8_t> {0x81, 0x4E}
              && fake.reads.back().rxLength == 41,
          "gt911 read sends the status command and one 41-byte burst");
    check(fake.writes.size() == writesBefore + 1
              && fake.writes.back().bytes == std::vector<uint8_t> {0x81, 0x4E, 0x00},
          "gt911 read clears the status after a ready frame");

    fake.status = 0x00;
    touch = {true, 7, {}};
    const size_t writesBeforeQuiet = fake.writes.size();
    check(driver.read(touch) && !touch.valid && touch.count == 0,
          "gt911 read without the ready bit is no data");
    check(fake.writes.size() == writesBeforeQuiet,
          "gt911 read does not clear a status that was not ready");

    fake.status = 0x81;
    fake.failWriteRead = true;
    touch = {true, 3, {}};
    check(!driver.read(touch) && touch.valid && touch.count == 3,
          "gt911 read reports a bus error and leaves the output untouched");
  }

  // Sleep holds INT low when wired and writes the vendor command.
  {
    FakeGT911 fake;
    fake.interruptWired = true;
    GT911 driver(fake);
    check(driver.init(), "gt911 sleep test driver initialises");
    fake.writes.clear();
    fake.interrupt.clear();
    check(driver.sleep() && fake.writes.size() == 1
              && fake.writes.back().bytes == std::vector<uint8_t> {0x80, 0x40, 0x05},
          "gt911 sleep writes 0x8040 0x05");
    check(fake.interrupt == std::vector<bool>({true}), "gt911 sleep drives the interrupt line low");
  }

  // Touch count clamp and configuration checksum refresh.
  {
    FakeGT911 fake;
    fake.touchCount = 2;
    GT911 driver(fake);
    check(driver.init(), "gt911 config test driver initialises");
    fake.writes.clear();
    fake.reads.clear();
    check(driver.setTouchCount(0), "gt911 touch count zero clamps up to one");
    check(fake.reads.size() == 2 && fake.reads[0].tx == std::vector<uint8_t> {0x80, 0x4C}
              && fake.reads[0].rxLength == 1
              && fake.reads[1].tx == std::vector<uint8_t> {0x80, 0x47}
              && fake.reads[1].rxLength == 184,
          "gt911 touch count reads the count then the 184-byte configuration");
    check(
        fake.writes.size() == 2 && fake.writes[0].bytes == std::vector<uint8_t> {0x80, 0x4C, 0x01},
        "gt911 writes the clamped touch count");
    check(fake.writes[1].bytes.size() == 188 && fake.writes[1].bytes[0] == 0x80
              && fake.writes[1].bytes[1] == 0x47 && fake.writes[1].bytes[186] == 0x3C
              && fake.writes[1].bytes[187] == 0x01,
          "gt911 writes the configuration checksum and fresh flag");
    for (size_t i = 0; i < 184; ++i) {
      check(fake.writes[1].bytes[2 + i] == static_cast<uint8_t>(i),
            "gt911 configuration payload is preserved in order");
      if (fake.writes[1].bytes[2 + i] != static_cast<uint8_t>(i)) {
        break;
      }
    }
    fake.writes.clear();
    fake.reads.clear();
    fake.touchCount = 1;
    check(driver.setTouchCount(99), "gt911 an out-of-range touch count is clamped to five");
    check(fake.writes[0].bytes == std::vector<uint8_t> {0x80, 0x4C, 0x05},
          "gt911 clamps nine to five before writing");
  }
}

}  // namespace

int main() {
  testBusModel();
  testAxp2101();
  testBq27220();
  testXl9555();
  testSx1262();
  testAxp2101Additions();
  testBq25896();
  testTca9554();
  testTca8418();
  testCst9217Frames();
  testCst9217();
  testGt911();
  if (g_Failures == 0) {
    std::cout << "hal-drivers: PASS (" << g_Checks << " checks)\n";
    return 0;
  }
  return 1;
}
