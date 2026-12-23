// Pins every Board::Profile row to the values the scattered M5.getBoard()
// switches produced before plan 322 replaced them, plus the hardware
// corrections in plan 354. The expected values are copied from the removed
// switches at port-2 head c4367912, not from src/FurbleBoard.cpp:
//
//   Platform::initBattery()        battery caps and capacity
//   Platform::getInstance()        PMIC click streak, Plus2 GPIO4 hold
//   motionWakeGpio(), arm/disarm   GPIO35 direct, GPIO13 through the M5PM1
//   Platform::canTimedWake()       M5PM1 timer, Plus2 and Tough RTC alarm
//   knownBatteryBackedRtc()        TimeKeeper RTC backing
//   Platform::getInstance()        RTC IRQ clear at boot, gated on the
//                                  reachable RTC chip: a BM8563 answers at
//                                  0x51 on the StickC, Plus, Plus2, Core2,
//                                  Tough and CoreS3 and on no other row (plan
//                                  386, plan 393)
//   pinForBoard()                  IR pin
//   isCoreBoard()                  SD slot
//   boardName()                    boot screen name
//   Feedback::initialize()         sound, light, vibration, LED pin
//   UI::UI(), addPowerMenu(), processAutoOff(), processLowBattery()
//                                  brightness floor, modem sleep, power off
//
// Plan 354 corrects three rows against the vendor hardware, not against the old
// switches:
//
//   Core  capacity 110 mAh    M5Stack Basic page, "Battery 110 mAh @ 3.7 V"
//   Core2 capacity 500 mAh    M5Stack Core2 page, changed from 390 mAh in 2023.10
//   Tough sd, sound, RTC      M5Stack Tough K034 features and pinmap: microSD
//                             slot, NS4168 1 W speaker on AXP192 GPIO2, and a
//                             battery-backed BM8563 whose INT drives the AXP192
//                             power key (AXP_PWR on the Tough pinmap)
//
// The GPS rail column is copied from the boards that M5Unified 0.2.20
// Power_Class::setExtOutput() switches; every other board furble supports
// falls through to its empty default. On the Core2 and Tough it switches one
// BUS_5V net shared by Grove Port A and the M-Bus.
//
// Deviations from the port-2 copy (plan 350). The Plus2 RTC backing row is
// true: the board keeps its BM8563 alive across a HOLD power-off so the alarm
// can wake it, so TimeKeeper applies the BM8563 voltage-low flag and the backed
// uncertainty there, where `knownBatteryBackedRtc()` returned false. The
// StickC Plus timed wake row is RTC_ALARM because its BM8563 INT reaches the
// AXP192 power key through R401 and C401. The LED and IR polarity columns are
// new: the StickC and Plus emitter cathodes are on the pin while the Plus2
// drives an NPN base, so both rows differ between those families.
//
// Plan 386 corrects two more columns against the vendor pinmaps and pages:
//
//   rtcOnBus    true on the StickC, the StickC Plus, the Core2 and the Tough.
//               Each page pinmap lists a BM8563 at 0x51 on the internal I2C bus
//               (G21/G22), and M5Unified 0.2.20 RTC_Class::begin() keeps the
//               PCF8563 instance whenever its writes at 0x00 and 0x0E are
//               acknowledged. The previous values were false, which made the
//               boot IRQ clear unreachable and hid a real chip from the row.
//   ledActiveLow false on every row with ledPin -1 (StickS3, Core, Core2,
//               Tough). The column describes a driven pad, and those rows drive
//               none: the Core2's green power indicator is not software driven
//               and the StickS3 status LED is the M5PM1 PWR_CFG LED_CTRL level.
//
// The GPS pin columns are new too. A board whose Port A carries the GPS UART
// asks M5Unified, which is what FurbleGPS did directly before the seam, so the
// row pins stay -1 and the resolved values come from M5Unified's table for the
// detected board. Two boards name no GPS UART at all, because their Port A
// belongs to another peripheral: the Core, where it is the internal I2C bus
// with the IP5306 and MPU6886 on it, and the Waveshare ESP32-S3-ETH, where
// GPIO13 is the W5500 SPI clock. See plans/336-gps-pin-seam.md.
//
// Plan 393 adds the CoreS3 row. It has no removed switch to copy from either;
// every column is pinned to the document plans/393-cores3-port.md names for it:
//
//   battery     level, voltage and charging through the AXP2101 in M5Unified
//               0.2.20 Power_Class, and no current, because getBatteryCurrent()
//               returns 0 for the AXP2101 on the ESP32-S3. 500 mAh, CoreS3 page.
//   rtc         a BM8563 at 0x51 on the internal bus (CoreS3 page I2C map), so
//               rtcOnBus; its INT is the AXP2101 IRQ net, which reaches no SoC
//               pin, so no timed wake; its backup footprint BAT1 is NC on the
//               v1.0 schematic, so the row claims no backed calendar.
//   sd, sound   a microSD slot on the panel SPI bus (CS G4) and the AW88298.
//   gps         Port A G1/G2 from M5Unified's table, and the BUS_OUT 5 V pin
//               that setExtOutput() switches through AW9523B P0_1.
//   none        IR emitter, software LED, vibration motor, motion wake.
//
// The CoreS3 SE is a different board and this port does not claim it: it keeps
// the unknown row.

#include <cstring>
#include <iostream>
#include <string>

#include "FurbleBoard.h"
#include "FurbleBoardCaps.h"
#include "FurblePinShare.h"

using Furble::Board::GpsPinSource;
using Furble::Board::MotionWake;
using Furble::Board::Profile;
using Furble::Board::TimedWake;

namespace {

// meetsPowerBackend() must accept the documented signatures and reject a
// different signature or a virtual implementation.
struct GoodBackend: Furble::PowerBackend {
  battery_caps_t getBatteryCaps(void);
  battery_t readBattery(void);
  uint16_t getBatteryCapacity(void);
  bool setRail(Rail rail, bool on);
  uint8_t getPWRClickCount(void);
  bool powerOff(void);
  bool canTimedWake(void);
  bool powerOffUntil(uint32_t seconds);
  bool consumeTimedWake(void);
};
// Each negative case differs from GoodBackend in exactly one way.
struct WrongSignature: Furble::PowerBackend {
  battery_caps_t getBatteryCaps(void);
  battery_t readBattery(void);
  uint16_t getBatteryCapacity(void);
  bool setRail(Rail rail, bool on);
  uint8_t getPWRClickCount(void);
  bool powerOff(void);
  bool canTimedWake(void);
  bool powerOffUntil(uint16_t seconds);
  bool consumeTimedWake(void);
};
struct VirtualBackend: Furble::PowerBackend {
  virtual ~VirtualBackend() = default;
  battery_caps_t getBatteryCaps(void);
  battery_t readBattery(void);
  uint16_t getBatteryCapacity(void);
  bool setRail(Rail rail, bool on);
  uint8_t getPWRClickCount(void);
  bool powerOff(void);
  bool canTimedWake(void);
  bool powerOffUntil(uint32_t seconds);
  bool consumeTimedWake(void);
};
static_assert(Furble::meetsPowerBackend<GoodBackend>(), "documented signatures pass");
static_assert(!Furble::meetsPowerBackend<WrongSignature>(), "a changed signature fails");
static_assert(!Furble::meetsPowerBackend<VirtualBackend>(), "virtual dispatch fails");

int g_Failures = 0;

void check(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

struct Expected {
  m5::board_t board;
  const char *name;
  bool level, voltage, current, charging;
  uint16_t capacity;
  bool rtcBacked;
  bool rtcBus;
  int irPin;
  MotionWake motion;
  int motionPin;
  TimedWake timed;
  int holdPin;
  bool clickStreak;
  bool sd;
  bool canPowerOff;
  bool powerOffPath;
  bool modemSleep;
  int minBrightness;
  bool sound, light, vibration;
  int ledPin;
  bool gpsRail;
  bool ledActiveLow;
  bool irMarkLow;
  GpsPinSource gps;
  int gpsRx;
  int gpsTx;
};

// The Core row declares charge state because the IP5306 reports it in
// REG_READ0 bit 3, and the Tough row declares the SD slot and the NS4168
// speaker path it shares with the Core2. Both are pinned with their evidence in
// plans/363-core-sim-align.md and docs/power/board-power.md section 2.
// The boot rule per row, as a literal. Board::clearsStaleRtcAlarm() is the
// predicate Platform::getInstance() calls before M5.Rtc.disableIRQ(). The
// values are not derived from the table below by repeating its logic, which is
// the point: dropping the timed-wake term makes the Plus, the Plus2 and the
// Tough expect false and get true, and dropping the chip term makes the StickS3,
// the Core, the Waveshare and the unknown row expect false and get true.
struct BootClear {
  m5::board_t board;
  bool clear;
};

// clang-format off
const BootClear BOOT_CLEAR[] = {
    {m5::board_t::board_M5StickC, true},      // reachable chip, no alarm wake
    {m5::board_t::board_M5StickCPlus, false}, // the alarm flag is the wake evidence
    {m5::board_t::board_M5StickCPlus2, false},
    {m5::board_t::board_M5StickS3, false},   // no chip on the bus
    {m5::board_t::board_M5Stack, false},     // no chip on the bus
    {m5::board_t::board_M5StackCore2, true}, // reachable chip, no alarm wake
    {m5::board_t::board_M5Tough, false},     // the alarm flag is the wake evidence
    {m5::board_t::board_M5StampS3, false},   // no chip on the bus
    {m5::board_t::board_unknown, false},     // no chip on the bus
    {m5::board_t::board_M5StackCoreS3, true},  // reachable chip, no alarm wake
    {m5::board_t::board_M5StackCoreS3SE, false}, // falls to the unknown row
};
// clang-format on

// clang-format off
const Expected EXPECTED[] = {
    {m5::board_t::board_M5StickC, "StickC", true, true, true, true, 95, true, true, 9, MotionWake::DIRECT, 35, TimedWake::NONE, -1, true, false, true, true, false, 48, false, true, false, 10, true, true, true,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5StickCPlus, "StickC+", true, true, true, true, 120, true, true, 9, MotionWake::DIRECT, 35, TimedWake::RTC_ALARM, -1, true, false, true, true, false, 48, true, true, false, 10, true, true, true,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5StickCPlus2, "StickC+2", true, true, false, false, 200, true, true, 19, MotionWake::NONE, -1, TimedWake::RTC_ALARM, 4, false, false, true, true, false, 32, true, true, false, 19, false, false, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5StickS3, "StickS3", true, true, false, true, 250, false, false, 46, MotionWake::PMIC_GPIO, 13, TimedWake::PMIC_TIMER, -1, false, false, true, true, true, 32, true, false, false, -1, true, false, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5Stack, "Core", true, false, false, true, 110, false, false, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, false, true, false, 32, true, false, false, -1, false, false, false,
   GpsPinSource::NONE, -1, -1},
    {m5::board_t::board_M5StackCore2, "Core2", true, true, true, true, 500, true, true, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, true, true, false, 32, true, false, true, -1, true, false, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5Tough, "Tough", true, true, true, true, 390, true, true, -1, MotionWake::NONE, -1, TimedWake::RTC_ALARM, -1, true, true, true, true, false, 32, true, false, false, -1, true, false, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
  // The Waveshare ESP32-S3-ETH row has no removed switch to copy from. It pins
  // the board facts recorded in plans/349-waveshare-board-row.md: no PMIC, no
  // battery, no RTC part, no IR emitter, no IMU, no speaker, no vibration motor,
  // no switchable Port A rail and no software power-off path. The microSD slot
  // exists but no card select is mapped, so the row reports no SD slot while
  // FURBLE_HAS_SD stays 1 for that image.
  {m5::board_t::board_M5StampS3, "Waveshare", false, false, false, false, 0, false, false, -1,
   MotionWake::NONE, -1, TimedWake::NONE, -1, false, false, false, false, false, 32,
   false, false, false, -1, false, false, false,
   GpsPinSource::NONE, -1, -1},
    {m5::board_t::board_M5StackCoreS3, "CoreS3", true, true, false, true, 500, false, true, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, true, true, false, 32, true, false, false, -1, true, false, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
  // Every other board, the CoreS3 SE included.
    {m5::board_t::board_unknown, "M5", false, false, false, false, 0, false, false, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, false, true, true, false, 32, false, false, false, -1, false, true, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
    {m5::board_t::board_M5StackCoreS3SE, "M5", false, false, false, false, 0, false, false, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, false, true, true, false, 32, false, false, false, -1, false, true, false,
   GpsPinSource::BOARD_SUPPORT, -1, -1},
};
// clang-format on

}  // namespace

#if FURBLE_LILYGO_BOARD
// GPIO26 to GPIO32 are the memory SPI lines, and an octal PSRAM adds D4 to D7
// and DQS on GPIO33 to GPIO37 (ESP-IDF 5.5
// components/soc/esp32s3/include/soc/spi_pins.h MSPI_IOMUX_PIN_NUM_CS1 to
// MSPI_IOMUX_PIN_NUM_DQS). FURBLE_TEST_PSRAM_OCTAL is read by CMake from the
// image's committed sdkconfig.
bool memoryPin(int pin) {
  return ((pin >= 26) && (pin <= 32))
         || ((FURBLE_TEST_PSRAM_OCTAL != 0) && (pin >= 33) && (pin <= 37));
}

// What the SD service and the GPS UART will drive on this image: the select
// both the SD support gate and its mount resolve, even with M5Unified's table
// answering a pin for some other board, and no row pin on a memory line.
void checkLilyGoRow(const Profile &row, const std::string &n) {
  M5.sdCsPin = 4;
  check(Furble::Board::sdChipSelect(row) == row.sd.cs,
        n + " the SD gate and mount use the row's select, not M5Unified's table");
  M5.sdCsPin = -1;
  check(Furble::Board::sdChipSelect(row) == row.sd.cs,
        n + " a row select is supported where M5Unified's table has none");
  for (const int pin : {static_cast<int>(row.sd.cs), static_cast<int>(row.sd.sck),
                        static_cast<int>(row.sd.miso), static_cast<int>(row.sd.mosi),
                        static_cast<int>(row.gpsRxPin), static_cast<int>(row.gpsTxPin)}) {
    check(!memoryPin(pin), n + " pin " + std::to_string(pin) + " is a flash or PSRAM line");
  }
}
#endif

int main() {
  for (const auto &e : BOOT_CLEAR) {
    const Profile &p = Furble::Board::profileFor(e.board);
    check(Furble::Board::clearsStaleRtcAlarm(p) == e.clear,
          std::string(p.name) + " boot RTC IRQ clear");
  }

  for (const auto &e : EXPECTED) {
    const Profile &p = Furble::Board::profileFor(e.board);
    const std::string n = e.name;
    check(std::strcmp(p.name, e.name) == 0, n + " name");
    check(p.battery.level == e.level && p.battery.voltage == e.voltage
              && p.battery.current == e.current && p.battery.charging == e.charging,
          n + " battery caps");
    check(p.batteryCapacityMah == e.capacity, n + " capacity");
    check(p.rtcBatteryBacked == e.rtcBacked, n + " rtc backing");
    check(p.rtcOnBus == e.rtcBus, n + " rtc on the bus");
    // The boot rule itself is pinned as a literal per row below. It is a
    // production function, Board::clearsStaleRtcAlarm(), so the check fails if
    // either term is dropped.
    check(p.irPin == e.irPin, n + " ir pin");
    check(p.motionWake == e.motion && p.motionWakePin == e.motionPin, n + " motion wake");
    check(p.timedWake == e.timed, n + " timed wake");
    check(p.powerHoldPin == e.holdPin, n + " hold pin");
    check(p.pmicClickStreak == e.clickStreak, n + " click streak");
    check(p.sdSlot == e.sd, n + " sd slot");
    // Every M5 slot is on the panel bus with its select from M5Unified's table.
    check(p.sd.cs == -1 && !Furble::Board::sdOwnBus(p.sd), n + " sd on the panel bus");
    check(p.canPowerOff == e.canPowerOff, n + " power off");
    check(p.powerOffPath == e.powerOffPath, n + " power off path");
    check(p.modemSleep == e.modemSleep, n + " modem sleep");
    check(p.minBrightness == e.minBrightness, n + " brightness floor");
    check(p.minBrightness % 16 == 0, n + " brightness floor is a slider step multiple");
    check(p.feedbackSound == e.sound && p.feedbackLight == e.light
              && p.feedbackVibration == e.vibration && p.ledPin == e.ledPin,
          n + " feedback");
    check(p.gpsRail == e.gpsRail, n + " gps rail");
    check(p.ledActiveLow == e.ledActiveLow, n + " led polarity");
    check(p.irMarkLow == e.irMarkLow, n + " ir mark polarity");
    check(p.gpsPinSource == e.gps && p.gpsRxPin == e.gpsRx && p.gpsTxPin == e.gpsTx,
          n + " gps pins");
  }

  // Only the Plus2 puts the LED and the IR emitter on one pin, which is what
  // selects the PinShare hand-over; every other supported board keeps them
  // apart or has no emitter (plan 350).
  const Profile &plus2 = Furble::Board::profileFor(m5::board_t::board_M5StickCPlus2);
  check(Furble::PinShare::ledSharesIr(plus2.ledPin, plus2.irPin),
        "the Plus2 LED and IR emitter share G19");
  for (const auto &e : EXPECTED) {
    if (e.board == m5::board_t::board_M5StickCPlus2) {
      continue;
    }
    const Profile &other = Furble::Board::profileFor(e.board);
    check(!Furble::PinShare::ledSharesIr(other.ledPin, other.irPin),
          std::string(e.name) + " does not share the LED and IR pins");
  }

  // Plan 354: these are hardware facts from the vendor documents cited in the
  // header comment, asserted by name so a table edit cannot quietly drop them.
  const Profile &tough = Furble::Board::profileFor(m5::board_t::board_M5Tough);
  check(tough.sdSlot, "Tough keeps the microSD slot");
  check(tough.feedbackSound, "Tough has the NS4168 1 W speaker");
  check(tough.rtcBatteryBacked, "Tough BM8563 is backed by BT1 BATTERY_RTC");
  check(tough.timedWake == TimedWake::RTC_ALARM, "Tough can wake on the BM8563 timer");
  // The two power-off columns answer different questions and must not be
  // collapsed: the Core offers no automatic policy but keeps its IP5306 Off
  // (plans/349, plans/354 review finding 2).
  const Profile &core = Furble::Board::profileFor(m5::board_t::board_M5Stack);
  check(!core.canPowerOff, "the Core row offers no auto-off or low-battery policy");
  check(core.powerOffPath, "the Core row keeps its deferred IP5306 power-off path");
  // An M5 row names no select, so the SD gate and mount both ask M5Unified's
  // table, as they always did; the shim answers the Core's GPIO4.
  M5.sdCsPin = 4;
  check(Furble::Board::sdChipSelect(core) == 4, "an M5 row takes its SD select from M5Unified");

#if !FURBLE_LILYGO_BOARD
  // profile() is the row for the detected board on an M5 image. A LilyGO image
  // is the exception the block after this one pins: it answers from its build
  // macro, because the detected value is the M5 name pinned only to suppress
  // the autodetect probes.
  M5.board = m5::board_t::board_M5StickCPlus2;
  check(&Furble::Board::profile() == &Furble::Board::profileFor(m5::board_t::board_M5StickCPlus2),
        "profile follows the detected board");
#endif

  // gpsPins() resolves the source its row names. A row that asks M5Unified
  // returns whatever the shim reports for Port A unchanged, so the resolved
  // pins follow the detected board, and a board M5Unified cannot name keeps -1.
  // A row that names no source resolves nothing and claims no pin, which is what
  // keeps the Core's internal I2C bus and the Waveshare W5500 clock out of the
  // UART.
#if !FURBLE_LILYGO_BOARD
  const struct {
    int32_t pin1;
    int32_t pin2;
  } SHIM_PORT_A[] = {
      {10, 9 },
      {-1, -1},
      {22, 21}
  };
  for (const auto &e : EXPECTED) {
    M5.board = e.board;
    const std::string n = e.name;
    for (const auto &portA : SHIM_PORT_A) {
      M5.portAPin1 = portA.pin1;
      M5.portAPin2 = portA.pin2;
      int8_t rx = -2;
      int8_t tx = -2;
      const bool resolved = Furble::Board::gpsPins(rx, tx);
      if (e.gps == GpsPinSource::NONE) {
        check(!resolved, n + " names no gps uart");
        check(rx == -1 && tx == -1, n + " claims no gps pin");
        continue;
      }
      check(resolved, n + " gps pins resolve");
      check(rx == portA.pin1 && tx == portA.pin2, n + " gps pins come from M5Unified");
    }
  }
#endif

#if (FURBLE_LILYGO_ROW == 0) || (FURBLE_LILYGO_ROW == 1)
  // The T-Deck and T-Watch Ultra rows. No m5::board_t names these boards, so the row comes from
  // the build macro through compiledProfile(), and the detected value must not
  // change it: the image pins M5GFX at the display-less StampS3 family only to
  // take the no-probe return, and M5Unified then reports that M5 board. Every
  // column below is pinned to a LilyGO document; plans/387-lilygo-family-port.md
  // carries the URL and retrieval date for each one.
  {
    const Profile &row = Furble::Board::compiledProfile();
    M5.board = m5::board_t::board_M5StampS3;
    check(&Furble::Board::profile() == &row, "the LilyGO row ignores the detected M5 board");
#if defined(FURBLE_LILYGO_TDECK)
    const std::string n = "T-Deck";
    check(std::strcmp(row.name, "T-Deck") == 0, n + " name");
    check(!row.battery.level && row.battery.voltage && !row.battery.current
              && !row.battery.charging,
          n + " reports voltage only from the GPIO4 divider, with no level, current or charging");
    check(row.batteryCapacityMah == 2000, n + " 2000 mAh vendor nominal cell");
    check(!row.rtcBatteryBacked && !row.rtcOnBus, n + " has no RTC part");
    check(row.irPin == -1, n + " has no IR emitter");
    check(row.motionWake == MotionWake::NONE && row.motionWakePin == -1,
          n + " has no IMU and no motion wake");
    check(row.timedWake == TimedWake::NONE && row.powerHoldPin == -1,
          n + " has no timed wake and no hold pin");
    check(!row.pmicClickStreak, n + " has no PMIC");
    // T-Deck utilities.h BOARD_SDCARD_CS 39, on the panel's SPI bus.
    check(row.sdSlot && row.sd.cs == 39, n + " microSD selects on GPIO39");
    check(!Furble::Board::sdOwnBus(row.sd), n + " microSD shares the panel's SPI bus");
    check(!row.canPowerOff && !row.powerOffPath,
          n + " cannot cut its own power: the switch is mechanical");
    check(!row.modemSleep, n + " leaves modem sleep to the setting");
    check(row.minBrightness == 16 && row.minBrightness % 16 == 0,
          n + " brightness floor is a slider step multiple");
    check(row.feedbackSound && !row.feedbackLight && !row.feedbackVibration,
          n + " has a speaker only");
    check(row.ledPin == -1, n + " has no LED");
    check(!row.gpsRail, n + " has no switchable GPS rail");
    check(!row.ledActiveLow && !row.irMarkLow, n + " has no driven LED or emitter stage");
    check(row.gpsPinSource == GpsPinSource::PROFILE, n + " carries its own GPS pins");
    check(row.gpsRxPin == 44 && row.gpsTxPin == 43, n + " GPS UART is RX 44 / TX 43");
    M5.portAPin1 = 15;
    M5.portAPin2 = 13;
    int8_t rx = -2;
    int8_t tx = -2;
    check(Furble::Board::gpsPins(rx, tx), n + " gps pins resolve");
    check(rx == 44 && tx == 43, n + " gps pins come from the row, not M5Unified");
#elif defined(FURBLE_LILYGO_TWATCH_ULTRA)
    const std::string n = "T-Watch Ultra";
    check(std::strcmp(row.name, "TWatch-U") == 0, n + " name");
    // The AXP2101 E-gauge, VBAT and REG 01 charge direction through the row's
    // PMIC plan (plans/394); the part has no current sense.
    check(row.battery.level && row.battery.voltage && !row.battery.current && row.battery.charging,
          n + " battery level, voltage and charging from the AXP2101");
    check(row.batteryCapacityMah == 1100, n + " 1100 mAh vendor cell");
    check(!row.rtcBatteryBacked && !row.rtcOnBus, n + " has a PCF85063A this port does not drive");
    check(row.irPin == -1, n + " has no IR emitter");
    check(row.motionWake == MotionWake::NONE && row.motionWakePin == -1,
          n + " has a BHI260AP with no backend");
    check(row.timedWake == TimedWake::NONE && row.powerHoldPin == -1,
          n + " has no timed wake and no hold pin");
    check(!row.pmicClickStreak, n + " does not fake a PMIC click streak");
    // LilyGoLib variants/lilygo_twatch_ultra/pins_arduino.h SD_CS 21 and the
    // SCK 35, MISO 33, MOSI 34 bus it shares with LoRa and NFC, not the panel's
    // QSPI pins. SPI2_HOST (1), because the panel takes SPI3_HOST.
    check(row.sdSlot && row.sd.cs == 21, n + " microSD selects on GPIO21");
    check(Furble::Board::sdOwnBus(row.sd) && row.sd.sck == 35 && row.sd.miso == 33
              && row.sd.mosi == 34 && row.sd.host == 1,
          n + " microSD has its own bus on SPI2_HOST");
    check(row.canPowerOff && row.powerOffPath,
          n + " offers the power policies and cuts power through the AXP2101");
    check(!row.modemSleep, n + " leaves modem sleep to the setting");
    check(row.minBrightness == 16 && row.minBrightness % 16 == 0,
          n + " brightness floor is a slider step multiple");
    check(row.feedbackSound && !row.feedbackLight && !row.feedbackVibration,
          n + " has a speaker only: the DRV2605 has no backend");
    check(row.ledPin == -1, n + " has no LED");
    check(!row.gpsRail, n + " has no switchable GPS rail");
    check(!row.ledActiveLow && !row.irMarkLow, n + " has no driven LED or emitter stage");
    check(row.gpsPinSource == GpsPinSource::PROFILE, n + " carries its own GPS pins");
    check(row.gpsRxPin == 44 && row.gpsTxPin == 43, n + " GNSS UART is RX 44 / TX 43");
    M5.portAPin1 = 15;
    M5.portAPin2 = 13;
    int8_t rx = -2;
    int8_t tx = -2;
    check(Furble::Board::gpsPins(rx, tx), n + " gps pins resolve");
    check(rx == 44 && tx == 43, n + " gps pins come from the row, not M5Unified");
#endif
    checkLilyGoRow(row, n);
  }
#endif

  // A board M5Unified cannot describe carries its own pins, as the T-Beam
  // Supreme row in plans/322 plans to (RX 9, TX 8). PROFILE and NONE have no
  // shipped row yet, so this copies a real row and overrides only the three
  // GPS pin columns.
  Profile custom = Furble::Board::profileFor(m5::board_t::board_unknown);
  custom.gpsPinSource = GpsPinSource::PROFILE;
  custom.gpsRxPin = 9;
  custom.gpsTxPin = 8;
  M5.portAPin1 = 15;
  M5.portAPin2 = 13;
  int8_t rx = -2;
  int8_t tx = -2;
  check(Furble::Board::gpsPins(custom, rx, tx), "PROFILE gps pins resolve");
  check(rx == 9 && tx == 8, "PROFILE gps pins come from the row, not M5Unified");

  custom.gpsPinSource = GpsPinSource::NONE;
  rx = -2;
  tx = -2;
  check(!Furble::Board::gpsPins(custom, rx, tx), "NONE gps pins do not resolve");
  check(rx == -1 && tx == -1, "NONE leaves both gps pins at -1");

#if defined(FURBLE_M5STACK_CORES3)
  // The CoreS3 image. Unlike the LilyGO rows, this board is detected, so the
  // row follows M5.getBoard() and the build's capabilities are what the board
  // needs: the 320x240 Core tier, a microSD stack, VBUS sense through the
  // AXP2101, M5Unified's internal I2C bus and the console on the native USB
  // Serial/JTAG port, because the USB-C pair goes to GPIO19/20 directly.
  {
    static_assert(FURBLE_PANEL_320X240 && !FURBLE_PANEL_NARROW, "CoreS3 is the 320x240 tier");
    static_assert(FURBLE_HAS_SD, "CoreS3 builds the SD stack");
    static_assert(FURBLE_HAS_VBUS_SENSE, "CoreS3 reads VBUS through the AXP2101");
    static_assert(FURBLE_HAS_INTERNAL_I2C, "CoreS3 opens M5Unified's internal bus");
    static_assert(FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE, "CoreS3 console is USB Serial/JTAG");
    static_assert(!FURBLE_HAS_M5PM1 && !FURBLE_HAS_AXP2101_HAL && !FURBLE_LILYGO_BOARD,
                  "CoreS3 power is M5Unified's, not a furble backend");
    M5.board = m5::board_t::board_M5StackCoreS3;
    const Profile &row = Furble::Board::profile();
    check(&row == &Furble::Board::profileFor(m5::board_t::board_M5StackCoreS3),
          "the CoreS3 image answers with the detected CoreS3 row");
    check(&Furble::Board::compiledProfile() == &row, "compiledProfile follows detection on M5");
    check(std::strcmp(row.name, "CoreS3") == 0, "CoreS3 name");
    check(Furble::Board::clearsStaleRtcAlarm(row), "CoreS3 clears a stale BM8563 alarm flag");
    M5.portAPin1 = 1;
    M5.portAPin2 = 2;
    int8_t rx = -2;
    int8_t tx = -2;
    check(Furble::Board::gpsPins(rx, tx) && rx == 1 && tx == 2,
          "CoreS3 GPS pins are M5Unified's Port A, G1 and G2");
    M5.board = m5::board_t::board_M5StackCoreS3SE;
    check(&Furble::Board::profile() == &Furble::Board::profileFor(m5::board_t::board_unknown),
          "the CoreS3 SE on this image gets the unknown row");
    M5.board = m5::board_t::board_unknown;
  }
#endif

#if FURBLE_LILYGO_ROW == 2
  // The T-Beam Supreme image. No M5 board_t names this board, so the row comes
  // from the build macro and the detected value must not change it: the image
  // pins M5GFX at the display-less StampS3 family only to take the no-probe
  // return, and M5Unified then reports that M5 board.
  {
    const Profile &tbeam = Furble::Board::compiledProfile();
    const std::string n = "T-Beam Supreme";
    check(std::strcmp(tbeam.name, "T-Beam S") == 0, n + " name");
    check(tbeam.battery.level && tbeam.battery.voltage && !tbeam.battery.current
              && tbeam.battery.charging,
          n + " battery caps");
    check(tbeam.batteryCapacityMah == 0, n + " capacity is the user's cell");
    check(!tbeam.rtcBatteryBacked, n + " rtc backing stays conservative");
    check(!tbeam.rtcOnBus, n + " rtc is not on M5Unified's bus");
    check(!Furble::Board::clearsStaleRtcAlarm(tbeam),
          n + " clears no stale RTC alarm flag, because no chip is on the bus");
    check(tbeam.irPin == -1, n + " has no IR emitter");
    check(tbeam.motionWake == MotionWake::NONE && tbeam.motionWakePin == -1,
          n + " has no motion wake backend");
    check(tbeam.timedWake == TimedWake::NONE && tbeam.powerHoldPin == -1, n + " has no timed wake");
    check(!tbeam.pmicClickStreak, n + " does not fake a PMIC click streak");
    // LilyGo-LoRa-Series examples/Factory/utilities.h T_BEAM_S3_SUPREME:
    // SPI_MOSI 35, SPI_SCK 36, SPI_MISO 37, SPI_CS 47, a bus of its own.
    check(tbeam.sdSlot, n + " has a microSD slot");
    check(Furble::Board::sdOwnBus(tbeam.sd) && tbeam.sd.cs == 47 && tbeam.sd.sck == 36
              && tbeam.sd.miso == 37 && tbeam.sd.mosi == 35 && tbeam.sd.host == 1,
          n + " microSD is on its own SPI2_HOST bus");
    check(tbeam.canPowerOff && tbeam.powerOffPath, n + " can cut power");
    check(!tbeam.modemSleep, n + " leaves modem sleep to the setting");
    check(tbeam.minBrightness == 32 && tbeam.minBrightness % 16 == 0,
          n + " brightness floor is a slider step multiple");
    check(!tbeam.feedbackSound && !tbeam.feedbackLight && !tbeam.feedbackVibration
              && tbeam.ledPin == -1,
          n + " has no feedback outputs");
    check(tbeam.gpsRail, n + " GPS rail is ALDO4, a switchable rail");
    check(!tbeam.ledActiveLow && !tbeam.irMarkLow, n + " drives no LED or emitter");
    check(tbeam.gpsPinSource == GpsPinSource::PROFILE && tbeam.gpsRxPin == 9 && tbeam.gpsTxPin == 8,
          n + " carries the board's GPS UART pins");

    checkLilyGoRow(tbeam, n);

    M5.board = m5::board_t::board_M5StampS3;
    check(&Furble::Board::compiledProfile() == &tbeam, n + " row does not follow the M5GFX pin");
    M5.board = m5::board_t::board_unknown;

    // The pins come from the row, never from M5Unified's Port A table.
    M5.portAPin1 = 15;
    M5.portAPin2 = 13;
    int8_t rx = -2;
    int8_t tx = -2;
    check(Furble::Board::gpsPins(tbeam, rx, tx), n + " gps pins resolve");
    check(rx == 9 && tx == 8, n + " gps pins are RX 9 and TX 8");
    check(rx != 15 && tx != 13, n + " gps pins ignore Port A");
    check(!Furble::PinShare::ledSharesIr(tbeam.ledPin, tbeam.irPin),
          n + " has no LED and no emitter to share");
  }
#endif

  if (g_Failures == 0) {
    std::cout << "board-profile: PASS\n";
    return 0;
  }
  return 1;
}
