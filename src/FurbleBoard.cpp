#include "FurbleBoard.h"

// Before anything below tests FURBLE_LILYGO_BOARD: the macro is defined in this
// header, and a translation unit that asks for it first silently reads 0, which
// sends profile() to the detected M5 board instead of the LilyGO row.
#include "FurbleBoardCaps.h"

namespace Furble {
namespace Board {

namespace {
// Battery capacities are the vendor nominal figures, not a gauge result:
// StickC 95, Plus 120, Plus2 200, StickS3 250, Core 110 (M5Stack Basic page,
// "Battery 110 mAh @ 3.7 V", changed from 150 mAh in 2020.3), Core2 500
// (M5Stack Core2 page, changed from 390 mAh in 2023.10) and Tough 390
// (M5Tough README). The Core's IP5306 gives a coarse four-level percentage
// only; that limits the level, not the capacity. Battery caps still follow
// the PMIC: AXP192 boards report all four, the M5PM1 has no battery current
// register, the Plus2 reads an ADC divider and the Core's IP5306 gives a
// coarse level plus a charge-state bit, with no voltage or current ADC.
//
// IR: G9 is only free on the StickC and StickC Plus because they run the flash
// in DIO mode; QIO would claim GPIO 9/10 as SD2/SD3. G19 on the Plus2 is also
// the LED. Only the S3 image runs on a StickS3, and the S3 has GPIO 46.
//
// Motion wake: the StickC family wake pin is GPIO35, one open-drain net with
// three sources: the MPU6886 INT, the BM8563 INT (StickC and StickC Plus), and
// the AXP192 IRQ output (both), which M5Unified leaves enabled for the power
// key (reg 0x42 = 0x03). A low level therefore means "motion or a power-key
// event", and Platform treats it as either (plan 350). The StickS3 BMI270 INT1
// goes to M5PM1 GPIO4, and the PMIC drives PYG1_IRQ into GPIO13.
//
// EXT_5V rail: M5Unified 0.2.20 Power_Class::setExtOutput() switches the external
// 5 V output: AXP192 EXTEN on the StickC and StickC Plus, the M5PM1 on the
// StickS3, and AXP192 GPIO0 enabling the SY7088 boost on the Core2 and Tough.
// A Core2 v1.1 that carries the AXP2101 reaches Axp2101.setBLDO2() from the same
// call, not LDOIO0. It does nothing on the Plus2, the Core or any other board
// furble supports. On the StickC and Plus the rail is already on before the GPS
// driver runs, by two writes during M5.begin(): M5Unified calls
// Power.setExtOutput(cfg.output_power) with the default output_power = true
// (M5Unified.cpp), which reaches Axp192.setEXTEN(true) for that board pair, and
// M5GFX 0.2.27 Light_M5StickC::init() writes AXP192 0x12 = 0x4D. Bit 6 of that
// register is EXTEN (M5Unified AXP192_Class::setEXTEN()).
//
// The rail column is named for the port, not for one client: on the StickS3
// the same switch feeds the Grove 5 V output, the HAT EXT_5V pin, and the
// infrared transmitter and receiver, and the rail manager shares it between
// holders (include/FurbleRail.h). The M5StickS3 vendor page states that
// EXT_5V_EN feeds those three outputs. It also claims M5Unified leaves the port
// disabled at init, which the pinned 0.2.20 does not: output_power defaults to
// true and _begin() sets the bit, so Platform::init()'s output_power = false is
// load bearing, not belt and braces.
//
// The EXTEN-to-Grove-5V routing is documented by the vendor pinmap: the
// M5StickC and M5StickC Plus AXP192 output tables both list a 5V GROVE output
// beside the LCD, backlight and MCU rails. That EXTEN is bit 6 of register 0x12
// comes from the AXP192 register description and M5Unified, not from a
// schematic in this tree.
//
// On the Core2 and Tough that boost is one BUS_5V net: the Tough schematic ties
// the SY7088 U8 output to Grove Port A pin 2 (J4) and to the M-Bus 5 V pin
// (J7), so Rail::GPS is the whole external 5 V net, not a private GPS rail, and
// a GPS power cycle also cuts anything else on Port A or the M-Bus. The request
// is advisory: M5Unified refuses an enable when there is no ACIN, VBUS current
// is present and the battery is at or below 8 percent, and setRail() returns
// the final readback so the GPS driver can restart a receiver it stopped.
//
// Timed wake: the Plus2 keeps its BM8563 alive across a HOLD power-off so the
// timer can wake the device (plan 320), and on the StickC Plus the same BM8563
// INT reaches the AXP192 power key through R401 and C401, so an AXP192 shutdown
// is its sleep and the alarm is its wake. Both rows use TimedWake::RTC_ALARM and
// keep the early-wake rejection, which reads the countdown registers back. The
// Tough joins them: the Tough schematic fits BT1 BATTERY_RTC on the RTC supply
// and the Tough pinmap wires BM8563 INT to the AXP192 PWR net, so the alarm can
// pull the power key and restart the board after a full PMIC cut. The Core2
// schematic has the same INT net but the 2023.2 revision removed the RTC button
// cell and the firmware cannot detect the revision, so that row stays NONE.
//
// RTC backing: a row is backed when its calendar survives a power-off. The
// Plus2 and the Tough do, by the backup cell the timed wake needs. The Core2 row
// keeps the flag for the pre-2023.2 units that still have a cell; a real outage
// is caught by the BM8563 voltage-low flag, which TimeKeeper reads on a backed
// RTC only (plan 350).
//
// Power off: the IP5306 has no shutdown command, so the Core's manual Off is a
// deferred cut rather than an immediate one. M5Unified's _powerOff(false)
// clears SYS_CTL0 bit 1 and enters deep sleep, and the charger then removes the
// boost once the sleeping load has stayed below 45 mA for the SYS_CTL2 window.
// That is why the keep-on bit is held for the running session and released only
// by that sleep.
//
// LED and IR polarity: the StickC and StickC Plus put the IR emitter anode on
// 3.3 V with the cathode on GPIO9, so light is emitted on a low pin and the RMT
// image is inverted for those rows (StickC Plus schematic, LED1 LED_IR; the
// StickC row follows that page because both boards put the emitter on G9, and
// no StickC-specific schematic was available). Their LEDs are wired the same
// way, which M5Unified's own LED setup agrees with: Power_Class.cpp configures
// the StickC and Plus status LED with invert = true on G10 and the Plus2 LED
// with invert = false on G19. The Plus2 drives an NPN stage from GPIO19 for
// both the red LED and the emitter, so it is active high and its RMT image is
// not inverted. The M5StickS3 pinmap places IR_TX on GPIO46 and IR_RX on GPIO42,
// which the irPin column matches. Which way the StickS3 emitter conducts is not
// in that pinmap, so its row keeps the previous non-inverted image and stays
// UNVERIFIED.
//
// The two polarity columns describe a driven pad. A row with ledPin -1 has no
// LED pad, so its ledActiveLow value is inert and every such row now says false:
// the Core, Core2 and Tough have no LED at all (the Core2's green power
// indicator is not software driven), and the StickS3 status LED is the M5PM1
// PWR_CFG LED_CTRL level, not a GPIO. The unknown-board row keeps the previous
// true because nothing is known about a board furble cannot identify.
//
// Shared image: the Core2 image also serves the M5Tough, which has the same SD
// slot and the same NS4168 speaker path, so both rows declare them. Only the
// LDO3 load differs, and that is a backlight rail on the Tough rather than the
// Core2 vibration motor. The Core has no IR emitter and no RTC chip, and its
// IP5306 has no software off command.

// Columns: name, battery {level, voltage, current, charging}, capacity mAh,
// RTC backed, RTC on the bus, IR pin, motion wake, motion pin, timed wake,
// hold pin, PMIC click streak, SD slot, power policies, power-off path, modem
// sleep, brightness floor, feedback sound, light, vibration, LED pin,
// switchable EXT_5V rail, LED active low, IR mark low, GPS pin source, GPS RX
// pin, GPS TX pin, microSD wiring.
//
// RTC on the bus: the part is a BM8563 at 0x51 on the internal I2C bus. The
// vendor pinmap lists one on the StickC, the StickC Plus, the StickC Plus2, the
// Core2, the Tough and the CoreS3, and lists none on the Basic, the StickS3 or
// the Waveshare ESP32-S3-ETH. M5Unified 0.2.x falls back to PCF8563_Class for
// every board and keeps the instance only when its writes at 0x00 and 0x0E are
// acknowledged, so M5.Rtc.isEnabled() is true on exactly those six rows. The
// AXP192's own RTC is not on that bus and is not reachable. The column is
// separate from the backed one: it says a write reaches a chip, not that the
// chip keeps time.
//
// A row with a GPS UART leaves the pins to M5Unified: its pin table describes
// Port A per SoC target and reports -1 for a board it does not know. A board
// M5Unified cannot describe sets GpsPinSource::PROFILE and carries its own pins
// here. A board whose Port A belongs to another peripheral sets
// GpsPinSource::NONE and claims no pin at all: the Core, where Port A is the
// internal I2C bus, and the Waveshare ESP32-S3-ETH, where it is the W5500 SPI
// clock. See plans/336-gps-pin-seam.md.
//
// The M5 slots are on the panel bus with the select from M5Unified's table.
constexpr SdWiring SD_M5 = {-1, -1, -1, -1, 0};

// clang-format off
constexpr Profile STICKC        = {"StickC", {true,  true,  true,  true}, 95, true, true, 9,
    MotionWake::DIRECT, 35, TimedWake::NONE, -1, true, false, true, true, false, 48, false,
    true, false, 10, true, true, true,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
constexpr Profile STICKC_PLUS   = {"StickC+", {true,  true,  true,  true}, 120, true, true, 9,
    MotionWake::DIRECT, 35, TimedWake::RTC_ALARM, -1, true, false, true, true, false, 48,
    true, true, false, 10, true, true, true,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
constexpr Profile STICKC_PLUS2  = {"StickC+2", {true,  true,  false, false}, 200, true, true, 19,
    MotionWake::NONE, -1, TimedWake::RTC_ALARM, 4, false, false, true, true, false, 32,
    true, true, false, 19, false, false, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
constexpr Profile STICKS3       = {"StickS3", {true,  true,  false, true}, 250, false, false, 46,
    MotionWake::PMIC_GPIO, 13, TimedWake::PMIC_TIMER, -1, false, false, true, true, true,
    32, true, false, false, -1, true, false, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
constexpr Profile CORE          = {"Core", {true,  false, false, true}, 110, false, false, -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, false, true, false, 32, true,
    false, false, -1, false, false, false,
    GpsPinSource::NONE, -1, -1, SD_M5};
constexpr Profile CORE2         = {"Core2", {true,  true,  true,  true}, 500, true, true, -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, true, true, false, 32, true,
    false, true, -1, true, false, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
constexpr Profile TOUGH         = {"Tough", {true,  true,  true,  true}, 390, true, true, -1,
    MotionWake::NONE, -1, TimedWake::RTC_ALARM, -1, true, true, true, true, false, 32, true,
    false, false, -1, true, false, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
// The CoreS3 is an AXP2101 board that M5Unified 0.2.20 drives end to end, so
// every column is what that library reaches: level and voltage from the AXP2101
// gauge and ADC, the charge flag from its status, and no current, because
// Power_Class::getBatteryCurrent() returns 0 for the AXP2101 on the ESP32-S3.
// 500 mAh is the vendor page figure. The BM8563 answers at 0x51 on the internal
// bus (G11/G12), but its INT drives the AXP2101 IRQ pin (net AXP_WAKEUP), which
// reaches no SoC pin. That pin is a DIO, and the AXP2101 can power on from it
// held low only "by customization" (datasheet V1.0 6.5.4.2 item 4, page 20),
// which is unverified for this part, so there is no timed wake; its VDD is
// the AXP2101 RTC_VDD rail through a diode, and the backup cell footprint BAT1
// is marked NC, so calendar survival across a power off is not claimed. No IR
// emitter, no software LED (the red charge LED is the AXP2101 CHGLED pin), no
// vibration motor. The speaker is the AW88298 on I2S. The microSD slot shares
// the panel SPI bus (CS G4). M5Unified's setExtOutput() drives AW9523B P0_1
// BUS_OUT_EN, which switches the SY7088 boost onto BUS_OUT, the 5 V pin of
// Port A and of the M-Bus, so the GPS rail is that whole net, as on the Core2.
// Port A is G1/G2 and carries nothing else, so the GPS pins come from
// M5Unified's Port A table. See plans/393-cores3-port.md for each source.
constexpr Profile CORES3        = {"CoreS3", {true,  true,  false, true}, 500, false, true, -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, true, true, false, 32, true,
    false, false, -1, true, false, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};
// The Waveshare ESP32-S3-ETH is a mains or PoE node. It has no PMIC, no
// battery and no switchable rail, so there is nothing for a software power off
// to switch: with no PMIC, M5Unified's Power_Class::powerOff() arms no wake
// source and ends at esp_deep_sleep_start(), leaving the node asleep until a
// power cycle while the call reports success. The board also has no RTC part,
// no IR emitter, no IMU, no speaker, no vibration motor and no Port A rail. Its
// microSD slot (GPIO 4 to 7) exists, but no card-select pin is mapped for it, so
// the profile reports no SD slot even though the image is built with
// FURBLE_HAS_SD. M5Unified detects the board as board_M5StampS3; see
// plans/349-waveshare-board-row.md.
constexpr Profile WAVESHARE    = {"Waveshare", {false, false, false, false}, 0, false, false, -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, false, false, false, false, 32,
    false, false, false, -1, false, false, false,
    GpsPinSource::NONE, -1, -1, SD_M5};
// An unrecognized board has no trustworthy battery backend. The Waveshare
// ESP32-S3-ETH in particular is a mains/PoE node with no battery or PMIC, so
// M5Unified's fallback values must not become a fake battery percentage.
constexpr Profile UNKNOWN       = {"M5", {false, false, false, false}, 0, false, false, -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, false, true, true, false, 32, false,
    false, false, -1, false, true, false,
    GpsPinSource::BOARD_SUPPORT, -1, -1, SD_M5};

// The LilyGO rows below have no m5::board_t value: M5Unified detects none of
// these boards. They are reached through Board::compiledProfile() under the
// board's build macro, which is also what pins the M5GFX board name at a
// display-less M5 board to stop the autodetect probes.
//
// The T-Deck (and the T-Deck Plus, which shares this mainboard mapping) has no
// PMIC and no fuel gauge: battery voltage is a 2:1 divider on GPIO4, and no
// battery column is claimed because this port does not drive that ADC yet (a
// follow-up in plans/387: the pin and divider are vendor facts, the reading is
// not implemented). It cannot cut its own power, so the Auto off and Low
// battery policies stay off; the board has a mechanical power switch. Its
// 2000 mAh figure is the vendor nominal cell, not a gauge result. GPS pins are
// the Grove UART the T-Deck Plus repurposes for its MIA-M10Q, and on the base
// T-Deck they are the same two pins on the Grove connector, so an external
// module works there. No IR emitter, no LED, no vibration motor, no IMU wake
// and no RTC part; the speaker is the MAX98357A behind I2S, and the SD card
// selects on GPIO39 on the panel's SPI bus.
[[maybe_unused]] constexpr Profile TDECK = {"T-Deck", {false, false, false, false}, 2000, false, false,
    -1,
    MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, false, false, false, 16,
    true, false, false, -1, false, false, false,
    GpsPinSource::PROFILE, 44, 43, {39, -1, -1, -1, 0}};
// The T-Watch Ultra is a finished watch: an AXP2101 PMIC, a 1100 mAh cell, a
// 410x502 portrait CO5300 AMOLED, an MIA-M10Q GNSS and a MAX98357A speaker. This port
// brings its rails up so the panel, card and speaker work, but it does not own
// a power backend for the PMIC yet: battery telemetry and a software power-off
// are absent rather than guessed, so both the caps and the power-off path are
// false and the UI offers no auto-off. The touch controller is a CST9217 that
// M5GFX 0.2.27 has no driver for, so no touch column is claimed here either;
// the only user switch is BOOT on GPIO0, which the input seam reads. GPS is the
// onboard MIA-M10Q on UART 43/44. The SD card is on the bus it shares with
// the LoRa radio and the NFC reader, not the panel's: SPI2_HOST on SCK 35,
// MISO 33, MOSI 34, CS 21 (LilyGoLib variants/lilygo_twatch_ultra/
// pins_arduino.h), with the panel moved to SPI3_HOST as the vendor drives it.
[[maybe_unused]] constexpr Profile TWATCH_ULTRA = {"TWatch-U", {false, false, false, false}, 1100, false, false,
    -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, false, false, false, 16, true,
    false, false, -1, false, false, false,
    GpsPinSource::PROFILE, 44, 43, {21, 35, 33, 34, 1}};
// The T-Beam Supreme is a LilyGO board too, and the only one here whose PMIC
// furble owns: the AXP2101 runs through lib/hal, so the row reports battery
// level, voltage and charge direction, a switchable GPS rail on ALDO4 and a
// software power-off. The OLED is a 128x64 SH1106 on the board's own I2C bus,
// the GNSS is an L76K or a MAX-M10S on UART RX 9 / TX 8 (chosen at runtime by
// the MON-VER probe), and the microSD slot sits on its own bus: SPI2_HOST on
// SCK 36, MISO 37, MOSI 35, CS 47 (LilyGo-LoRa-Series examples/Factory/
// utilities.h T_BEAM_S3_SUPREME SPI_* and SDCARD_*), fed by BLDO1.
// No IR emitter, LED, speaker, vibration motor or read IMU, and no RTC is read:
// the fitted part is ambiguous between PCF8563 and PCF85063ATL, so the calendar
// columns stay conservative. See plans/390-tbeam-supreme-port.md.
[[maybe_unused]] constexpr Profile TBEAM_SUPREME = {"T-Beam S", {true, true, false, true}, 0, false,
    false, -1, MotionWake::NONE, -1, TimedWake::NONE, -1, false, true, true, true, false, 32,
    false, false, false, -1, true, false, false, GpsPinSource::PROFILE, 9, 8,
    {47, 36, 37, 35, 1}};

// clang-format on
}  // namespace

const Profile &compiledProfile(void) {
  // Each LilyGO image has exactly one panel tier, so the tier names the row.
  // Folding the T-Beam into the LilyGO facts table, and giving the family one
  // build-time board id, is the open item in plans/387's follow-up.
#if FURBLE_LILYGO_BOARD && FURBLE_PANEL_320X240
  return TDECK;
#elif FURBLE_PANEL_410X502
  return TWATCH_ULTRA;
#elif FURBLE_PANEL_128X64
  return TBEAM_SUPREME;
#else
  return profileFor(M5.getBoard());
#endif
}

const Profile &profileFor(m5::board_t board) {
  switch (board) {
    case m5::board_t::board_M5StickC:
      return STICKC;
    case m5::board_t::board_M5StickCPlus:
      return STICKC_PLUS;
    case m5::board_t::board_M5StickCPlus2:
      return STICKC_PLUS2;
    case m5::board_t::board_M5StickS3:
      return STICKS3;
    case m5::board_t::board_M5Stack:
      return CORE;
    case m5::board_t::board_M5StackCore2:
      return CORE2;
    case m5::board_t::board_M5Tough:
      return TOUGH;
    case m5::board_t::board_M5StackCoreS3:
      return CORES3;
    case m5::board_t::board_M5StampS3:
      return WAVESHARE;
    default:
      return UNKNOWN;
  }
}

#if defined(FURBLE_SIM)
// The simulator has no M5 hardware to detect, so a scenario picks the row it
// exercises through this hook. Firmware links the weak default; host tests keep
// it too, and sim/FurblePlatformSim.cpp supplies the strong definition.
extern "C" __attribute__((weak)) bool furble_sim_board_profile(m5::board_t *board) {
  (void)board;
  return false;
}
#endif

const Profile &profile(void) {
#if FURBLE_HAS_OWN_PANEL
  // A single-board LilyGO image: the row cannot come from the detected board,
  // because the pinned M5GFX name is only a probe suppressor and M5Unified
  // reports that M5 board, not this one.
  return compiledProfile();
#else
#if defined(FURBLE_SIM)
  m5::board_t board = M5.getBoard();
  if (furble_sim_board_profile(&board)) {
    return profileFor(board);
  }
#endif
  return profileFor(M5.getBoard());
#endif
}

bool gpsPins(const Profile &row, int8_t &rx, int8_t &tx) {
  rx = -1;
  tx = -1;
  switch (row.gpsPinSource) {
    case GpsPinSource::BOARD_SUPPORT:
      // The one M5Unified pin lookup on the GPS path. Port A is pin_name_t
      // port_a_pin1/port_a_pin2, which alias ex_i2c_scl/ex_i2c_sda, and its
      // per-target table fills them from the row for the detected board or
      // from the board_unknown row. A missing pin is 255 in that uint8_t table
      // and lands in the int8_t copy as -1.
      rx = static_cast<int8_t>(M5.getPin(m5::port_a_pin1));
      tx = static_cast<int8_t>(M5.getPin(m5::port_a_pin2));
      return true;
    case GpsPinSource::PROFILE:
      rx = row.gpsRxPin;
      tx = row.gpsTxPin;
      return true;
    case GpsPinSource::NONE:
      break;
  }
  return false;
}

bool gpsPins(int8_t &rx, int8_t &tx) {
  return gpsPins(profile(), rx, tx);
}

int8_t sdChipSelect(const Profile &row) {
  if (row.sd.cs >= 0) {
    return row.sd.cs;
  }
  // The one M5Unified SD lookup. A missing pin is 255 in that uint8_t table
  // and lands in the int8_t copy as -1, as it does for an unknown board.
  return static_cast<int8_t>(M5.getPin(m5::pin_name_t::sd_spi_cs));
}

}  // namespace Board
}  // namespace Furble
