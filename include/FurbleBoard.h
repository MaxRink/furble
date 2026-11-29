#ifndef FURBLE_BOARD_H
#define FURBLE_BOARD_H

#include <cstdint>

#include <M5Unified.h>

#include "FurblePowerBackend.h"

namespace Furble {
namespace Board {

/** How the board powers itself back on after a timed shutdown. */
enum class TimedWake : uint8_t {
  NONE,
  PMIC_TIMER,  // M5PM1 timer plus RTC RAM marker
  RTC_ALARM,   // BM8563 timer; the hold pin is released or the PMIC is cut
};

/** How the IMU interrupt reaches the SoC. */
enum class MotionWake : uint8_t {
  NONE,
  DIRECT,     // IMU INT on a SoC GPIO
  PMIC_GPIO,  // IMU INT on M5PM1 GPIO4, PMIC IRQ on a SoC GPIO
};

/** Where the GPS UART pins come from. */
enum class GpsPinSource : uint8_t {
  BOARD_SUPPORT,  // M5Unified's pin table, M5.getPin(port_a_pin1/2)
  PROFILE,        // the row carries the pins
  NONE,           // the board has no GPS UART
};

/**
 * Runtime facts about one board model.
 *
 * Firmware images serve several boards (the StickC Plus image also boots on a
 * Plus2, the Core2 image on a Tough), so the row is chosen from the detected
 * board, not from a build macro. Compile-time capabilities live in
 * FurbleBoardCaps.h. UI geometry stays in the UI.
 *
 * `canPowerOff` and `powerOffPath` answer different questions and are not the
 * same column. `canPowerOff` is the UI policy gate: it hides the Auto off and
 * Low battery rollers and stops their timers, and it is false on the Core where
 * the profile reports a coarse level and no charging state for those policies
 * to act on. The Core kept that false out of doubt about its IP5306 power-off
 * path; that question moved to `powerOffPath`, which the Core keeps true
 * because M5Unified clears the IP5306 boost keep-on and the power-off scenarios
 * exercise it. The Waveshare ESP32-S3-ETH is the only row without a path: no
 * PMIC, no cell and no rail, so the call would deep sleep the chip with no wake
 * source armed rather than remove power.
 */
struct Profile {
  const char *name;  // boot info block
  PowerBackend::battery_caps_t battery;
  uint16_t batteryCapacityMah;  // vendor nominal, 0 when unknown
  // True when the board is expected to keep its calendar across a power-off, so
  // the RTC is the retention mechanism: a cell, or a rail the board keeps
  // alive. The chip's voltage-low flag stays the guard for a calendar that did
  // stop, and it is read on a backed row only.
  bool rtcBatteryBacked;
  // M5Unified can reach an RTC chip on the internal I2C bus: a BM8563 at 0x51
  // answers on the StickC, the StickC Plus, the StickC Plus2, the Core2, the
  // Tough and the CoreS3, and on no other row. This is not the timed-wake column, so a write
  // reaches hardware on every one of those and only the Plus2 and the Tough
  // also wake on the alarm.
  bool rtcOnBus;
  int8_t irPin;  // -1 when the board has no IR emitter
  MotionWake motionWake;
  int8_t motionWakePin;  // SoC pin for motionWake, -1 for NONE
  TimedWake timedWake;
  int8_t powerHoldPin;    // driven high to stay on, -1 when none
  bool pmicClickStreak;   // emulate a click streak from the PMIC key
  bool sdSlot;            // an SD slot on the display SPI bus
  bool canPowerOff;       // the UI offers the Auto off and Low battery policies
  bool powerOffPath;      // the platform can cut power; see Platform::powerOff()
  bool modemSleep;        // the controller is configured for modem sleep
  uint8_t minBrightness;  // panel floor, a multiple of the slider step
  bool feedbackSound;
  bool feedbackLight;
  bool feedbackVibration;
  int8_t ledPin;  // -1 when none
  // M5.Power switches the external 5 V output, which is Rail::EXT_5V. On the
  // Core2 and Tough that is one BUS_5V net shared by Grove Port A and the
  // M-Bus, so it is the whole external 5 V net. The request is advisory: the
  // PMIC can refuse it. On the StickS3 the same switch is the EXT_5V port of
  // include/FurbleRail.h, which the rail manager shares between the receiver,
  // the infrared circuit and Grove devices.
  bool gpsRail;
  // The two columns below describe driven stages: board facts, not UI
  // geometry. They are the wiring of the LED and emitter, which is why they
  // cannot be derived from the pin number.
  bool ledActiveLow;  // the LED lights on a low pin
  bool irMarkLow;     // the emitter lights on a low pin, so the RMT output is
                      // inverted to keep the optical frame the right way up
  // Where the GPS UART pins come from. BOARD_SUPPORT asks M5Unified's Port A
  // table, PROFILE reads the two columns below, NONE claims no pin at all.
  GpsPinSource gpsPinSource;
  int8_t gpsRxPin;  // PROFILE source, -1 when none
  int8_t gpsTxPin;  // PROFILE source, -1 when none
  // The microSD card select, -1 when the row has no slot or when the pin comes
  // from M5Unified's own table. A board with a slot and no M5Unified row, which
  // is every LilyGO board here, must name it, because SDSPI needs the pin the
  // board wires and M5Unified cannot supply one it does not know.
  int8_t sdCsPin;
};

/** The row for a board model. Unknown boards get a no-hardware row. */
const Profile &profileFor(m5::board_t board);

/**
 * The row this image is built for.
 *
 * A multi-board image serves several models, so the row is the detected board.
 * An image built for one LilyGO board answers with its compile-time row
 * instead: M5Unified detects none of them, and the image pins M5GFX at a
 * different M5 board's name only to stop the autodetect probes, so the detected
 * value must never choose the row. See plans/387-lilygo-family-port.md.
 */
const Profile &compiledProfile(void);

/**
 * True when the boot path may clear a stale RTC alarm flag on this row.
 *
 * The clear exists for a chip a write can reach whose alarm is not the timed
 * wake source. A row that wakes on its RTC alarm keeps the flag for
 * consumeTimedWake(), so both columns are required. This is the whole rule:
 * Platform::getInstance() calls it and tests/host/board_profile_test.cpp pins a
 * literal per row, so dropping either term fails a test.
 */
constexpr bool clearsStaleRtcAlarm(const Profile &row) {
  return row.rtcOnBus && (row.timedWake != TimedWake::RTC_ALARM);
}

/**
 * The row this image is built for.
 *
 * A multi-board image serves several models, so the row is the detected board.
 * An image built for one board that M5Unified cannot detect answers with its
 * compile-time row instead: the T-Beam Supreme image reports board_unknown on
 * the hardware, and it pins M5GFX at a different M5 board's name only to stop
 * the autodetect probes, so the detected value must never choose the row.
 */
const Profile &compiledProfile(void);

/** The row for the running board. Valid after Platform::init(). */
const Profile &profile(void);

/**
 * Resolve the GPS UART pins of one row.
 *
 * BOARD_SUPPORT asks M5Unified's pin table, which maps Port A per SoC target
 * and reports -1 for a board it does not know; PROFILE reads gpsRxPin and
 * gpsTxPin from the row. Returns false for GpsPinSource::NONE, and then both
 * outputs are -1 as they are for a missing pin. A shipped M5 row keeps
 * BOARD_SUPPORT because M5Unified describes its Port A; a new board, which
 * M5Unified cannot describe, sets PROFILE and carries the pins in its row.
 */
bool gpsPins(const Profile &row, int8_t &rx, int8_t &tx);

/** Resolve the GPS UART pins of the running board. See gpsPins(row, ...). */
bool gpsPins(int8_t &rx, int8_t &tx);

}  // namespace Board
}  // namespace Furble

#endif
