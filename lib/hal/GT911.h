#ifndef FURBLE_HAL_GT911_H
#define FURBLE_HAL_GT911_H

#include <cstddef>
#include <cstdint>

/*
 * Goodix GT911 capacitive touch controller.
 *
 * VENDOR-CODE-DERIVED, WHOLE PROTOCOL UNVERIFIED. No Goodix datasheet was
 * opened for this driver: every address, register, command byte, frame
 * layout and timing comes from the pinned graphics library 0.2.36
 * `src/lgfx/v1/touch/Touch_GT911.hpp` lines 30 to 31 and 55, and
 * `src/lgfx/v1/touch/Touch_GT911.inl` lines 31 to 239 (the pinned PlatformIO
 * dependency, not stored in this repository). The driver is a pure host-tested
 * port of that vendor code, so every constant is a row in the Citation gaps
 * table of docs/components/gt911.md and no board wires it yet. The T-Deck Plus
 * GT911 touch and its reset/interrupt pins are bench-gated in plans/387 and
 * plans/394; do not claim a board support path until the protocol is verified
 * against a part.
 *
 * The driver owns no bus, pin or clock: a board adapter supplies the Port.
 * Reset and interrupt hooks are optional (the default no-op reports the pin
 * absent), so a bus-only test double works and a board that wires no reset or
 * interrupt line simply leaves them out.
 */
namespace Furble {
namespace HAL {

class GT911 {
 public:
  /** Touch_GT911.hpp:30 to 31, tried in this order then toggled. */
  static constexpr uint8_t ADDRESS_1 = 0x14;
  static constexpr uint8_t ADDRESS_2 = 0x5D;

  /** Touch_GT911.hpp:55 and Touch_GT911.inl:155 and :175. */
  static constexpr uint8_t MAX_POINTS = 5;
  /** Touch_GT911.inl:156 and :204, eight bytes per point. */
  static constexpr uint8_t POINT_BYTES = 8;
  /** Status byte plus five point records. */
  static constexpr size_t FRAME_BYTES = MAX_POINTS * POINT_BYTES;

  /** Touch_GT911.inl:215, the configuration touch-count clamp. */
  static constexpr uint8_t MIN_TOUCH_COUNT = 1;
  static constexpr uint8_t MAX_TOUCH_COUNT = 5;
  /** Touch_GT911.inl:232 and :231, the configuration block. */
  static constexpr uint8_t CONFIG_PAYLOAD_BYTES = 184;
  static constexpr size_t CONFIG_PACKET_BYTES = 188;

  /** Touch_GT911.inl:70, :66, :84, :124 and :126. */
  static constexpr uint8_t INIT_RETRIES = 6;
  static constexpr uint32_t RESET_LOW_MS = 5;
  static constexpr uint32_t RETRY_DELAY_MS = 1;
  static constexpr uint32_t WAKEUP_LOW_MS = 58;
  static constexpr uint32_t WAKEUP_HIGH_MS = 2;

  class Port {
   public:
    virtual ~Port() = default;
    virtual bool write(uint8_t address, const uint8_t *tx, size_t length) = 0;
    virtual bool writeRead(uint8_t address,
                           const uint8_t *tx,
                           size_t txLength,
                           uint8_t *rx,
                           size_t rxLength) = 0;
    virtual void delayMs(uint32_t ms) = 0;

    /** Optional reset and interrupt lines, absent by default. */
    virtual bool hasResetPin(void) const { return false; }
    virtual bool hasInterruptPin(void) const { return false; }
    /** Drive RSTn: true asserts reset (active low in the vendor wiring). */
    virtual void setReset(bool asserted) { (void)asserted; }
    /** Drive INT: true asserts the line low, false releases it high. */
    virtual void setInterrupt(bool asserted) { (void)asserted; }
  };

  struct Point {
    uint8_t id;
    uint16_t x;
    uint16_t y;
    uint16_t size;
  };

  struct Touch {
    bool valid;  // the status byte had the ready bit and a decodable frame
    uint8_t count;
    Point points[MAX_POINTS];
  };

  explicit GT911(Port &port, uint8_t address = ADDRESS_1) : m_Port(port), m_Address(address) {}

  /**
   * Reset when wired, then try the two addresses up to INIT_RETRIES times,
   * toggling after a NACK, and read the refresh-rate nibble. Mirrors the pinned library
   * Touch_GT911::init() (Touch_GT911.inl:54 to 92).
   */
  bool init(void);

  /** The vendor wake pulse on INT (Touch_GT911.inl:117 to 129). */
  void wakeup(void);

  /** Write the vendor sleep command, holding INT low when wired. */
  bool sleep(void);

  /**
   * Read one status and point burst and clear the status register after new
   * data. The burst is one 41-byte write-then-read transfer: the pinned library reads the
   * status byte then the point bytes in one I2C transaction
   * (Touch_GT911.inl:142 to 170); the contiguous burst carries the same bytes.
   */
  bool read(Touch &touch);

  /**
   * Clamp and write the maximum touch count, then refresh the configuration
   * checksum (Touch_GT911.inl:213 to 239).
   */
  bool setTouchCount(uint8_t count);

  /** Two's-complement checksum over the configuration bytes (inl:33 to 42). */
  static uint8_t checksum(const uint8_t *buffer, size_t length);

  /** Pure decode of one status byte and its point records. */
  static Touch decodeFrame(uint8_t status, const uint8_t *frame, size_t length);

  uint8_t address(void) const { return m_Address; }
  uint8_t refreshRate(void) const { return m_RefreshRate; }
  bool ready(void) const { return m_Ready; }

 private:
  bool refreshConfig(void);

  Port &m_Port;
  uint8_t m_Address;
  uint8_t m_RefreshRate = 0;
  bool m_Ready = false;
};

}  // namespace HAL
}  // namespace Furble

#endif
