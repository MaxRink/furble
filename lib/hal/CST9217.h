#ifndef FURBLE_HAL_CST9217_H
#define FURBLE_HAL_CST9217_H

#include <cstddef>
#include <cstdint>

/*
 * Hynitron CST9217 capacitive touch controller: reset, identify, touch read
 * and sleep.
 *
 * Two sources, and they are not equal:
 *
 * 1. Datasheet: Hynitron CST9217 datasheet, "ultra low power self and mutual
 *    capacitance multi-touch chip" (the title is in Chinese), V1.0, 10 pages,
 *    created 2022-08-11. It gives the bus, the address, the bus-free time and
 *    the reset timing (sections 10.2, 10.4 and 10.5) and nothing else. It has
 *    no register map.
 * 2. Vendor code: every register address, command byte, frame layout, chip
 *    type value and the 10 ms and 200 ms waits come from SensorLib
 *    `src/touch/TouchDrvCST92xx.cpp` and `.hpp` by Lewis He (MIT licence) at
 *    commit 93d109d330a3b212b0a61236bbfcb1959df66f06, the driver the board
 *    vendors ship. They are VENDOR-CODE-DERIVED, not datasheet facts: no
 *    Hynitron document states them, and each one is a row in the Citation gaps
 *    table of docs/components/cst9217.md.
 *
 * Registers are 16-bit and sent high byte first, so the driver uses its own
 * Port rather than RegisterBus. A touch read is a write of the register
 * followed by a repeated start and a read, the combined format of section
 * 10.4 c.
 *
 * Bus pacing: section 10.4 gives Tbuf, the ready time between a STOP and the
 * next START, as 20 us minimum. Every packet this driver sends is preceded by
 * Port::delayUs(TBUF_US).
 *
 * Address: the datasheet default is 0xB4/0xB5 in 8-bit form, 0x5A in 7-bit,
 * and the address can be customised in the chip (section 10.4). The T-Watch
 * Ultra answers at 0x1A, which is vendor code, not a datasheet value. The
 * Port owns the address.
 *
 * Modes: after power-up or reset the part is in dynamic mode, and it leaves
 * sleep mode on a wake command or an external reset (section 10.2). No
 * document names the wake command, so this driver wakes the part with reset().
 */

namespace Furble {
namespace HAL {

class CST9217 {
 public:
  /** Default 7-bit address, 0xB4/0xB5 in 8-bit form (section 10.4). */
  static constexpr uint8_t ADDRESS = 0x5A;

  /** Section 10.4: Tbuf, 20 us minimum between STOP and START. */
  static constexpr uint32_t TBUF_US = 20;

  /**
   * Section 10.5 external reset timing: TRST, the reset pulse, is 0.1 ms
   * typical and no minimum is given, so the driver holds RSTn low ten times
   * that. TRON, the re-initialisation time after reset, is 100 ms typical.
   */
  static constexpr uint32_t RESET_PULSE_US = 1000;
  static constexpr uint32_t RESET_READY_US = 100000;

  /** Identify attempts, each with its own reset. */
  static constexpr uint8_t IDENTIFY_ATTEMPTS = 3;
  /** Command mode handshake attempts before sleep. */
  static constexpr uint8_t HANDSHAKE_ATTEMPTS = 3;

  /** Two fingers, the size of the vendor's touch frame. */
  static constexpr uint8_t MAX_POINTS = 2;
  /** Touch frame length, MAX_POINTS * 5 + 5. */
  static constexpr size_t FRAME_BYTES = 15;

  class Port {
   public:
    virtual ~Port() = default;
    /** One packet, START to STOP. False on a NACK or bus error. */
    virtual bool write(const uint8_t *tx, size_t length) = 0;
    /** Write, repeated START, read, STOP: one packet (section 10.4 c). */
    virtual bool writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength) = 0;
    /** Drive RSTn: true holds the chip in reset (active low, section 10.5). */
    virtual void setReset(bool asserted) = 0;
    /** Block for at least `us` microseconds. */
    virtual void delayUs(uint32_t us) = 0;
  };

  struct Identity {
    uint16_t chipType;  // 0x9217 or 0x9220
    uint16_t projectId;
    uint16_t resolutionX;
    uint16_t resolutionY;
    uint32_t firmwareVersion;
    uint32_t firmwareChecksum;
  };

  struct Point {
    uint8_t id;
    uint16_t x;
    uint16_t y;
  };

  struct Touch {
    bool valid;  // the frame carried the acknowledge marker and a sane count
    bool cover;  // the cover screen gesture: no points are reported
    uint8_t count;
    Point points[MAX_POINTS];
  };

  explicit CST9217(Port &port) : m_Port(port) {}

  /** Pulse RSTn for RESET_PULSE_US, release it and wait RESET_READY_US. */
  void reset(void);

  /**
   * Reset, enter command mode, read the attribute block and check it, then
   * reset again so the part is back in dynamic mode (section 10.2) rather than
   * the command mode the vendor driver leaves it in. Every return, success or
   * failure, ends with that reset.
   *
   * The checks run in the vendor order. A part that reports no firmware
   * (version 0xA5A5A5A5) fails at once, then an unknown chip type fails at
   * once: a reset changes neither. A failed transfer or a checkcode whose high
   * half is not 0xCACA is retried with a fresh reset, up to IDENTIFY_ATTEMPTS.
   * Each attempt costs 1 ms + 100 ms + 10 ms + 5 * 20 us = 111.1 ms, and the
   * final reset 101 ms, so three attempts and the final reset bound the call
   * at 434.3 ms. It blocks the calling task for that long.
   */
  bool identify(Identity &identity);

  /**
   * Read one touch frame and acknowledge it. False only on a bus error; a
   * frame without new data comes back with valid false. The acknowledge is
   * written whenever the read succeeded, as the vendor driver does.
   */
  bool read(Touch &touch);

  /**
   * Enter sleep (2 uA typical, section 9.1). Only reset() or identify() wakes
   * the part afterwards. The command mode handshake is retried up to
   * HANDSHAKE_ATTEMPTS with 200 ms between attempts, so a failing call is
   * bounded by 400 ms plus its transfers.
   */
  bool sleep(void);

  /** Decode a touch frame. Pure, no bus access. */
  static Touch decodeFrame(const uint8_t (&frame)[FRAME_BYTES]);

 private:
  enum class Attribute : uint8_t {
    OK,
    BUS,
    BAD_CHECKCODE,
    NO_FIRMWARE,
    WRONG_CHIP,
  };

  Attribute readAttributes(Identity &identity);
  bool send(const uint8_t *tx, size_t length);
  bool fetch(uint16_t reg, uint8_t *rx, size_t length);
  bool commandMode(void);

  Port &m_Port;
};

}  // namespace HAL
}  // namespace Furble

#endif
