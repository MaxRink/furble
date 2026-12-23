#ifndef FURBLE_I2C_H
#define FURBLE_I2C_H

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "HalBus.h"

/**
 * The one I2C register-bus adapter for the lib/hal drivers.
 *
 * Every LilyGO board device that is not a panel talks through this class: the
 * AXP2101 on the T-Beam Supreme and the T-Watch Ultra, the Ultra's XL9555 and
 * the T-Deck keyboard controller. It sits on the ESP-IDF 5.5 I2C master driver
 * (`driver/i2c_master.h`), whose default clock source on the ESP32-S3 is XTAL,
 * so DFS never moves its SCL and the driver needs no APB lock. It still holds
 * an `ESP_PM_NO_LIGHT_SLEEP` lock for the length of each transfer, which it
 * creates per bus for the XTAL source (esp_driver_i2c i2c_common.c:287 and
 * :310, taken at i2c_master.c:690 and released at :734), so light sleep never
 * stops the clock in the middle of a byte.
 *
 * The contract:
 *
 * - One attempt per call. Every transfer is bounded by `TIMEOUT_MS`, and the
 *   caller owns the retry policy, because only the caller knows what a lost
 *   transfer costs (a probe retries, a key poll waits for the next poll).
 * - The outcome of the last transfer is kept in `lastResult()`. The master
 *   driver reports an address or data NACK as `ESP_ERR_INVALID_STATE` and a bus
 *   it could not take in time as `ESP_ERR_TIMEOUT` (esp_driver_i2c
 *   i2c_master.c, s_i2c_transaction_start() and s_i2c_synchronous_transaction()),
 *   so NACK covers a NACK and an SCL stretch timeout, and TIMEOUT covers a busy
 *   or wedged bus.
 * - One bus per port. The first device on a port creates the bus on the pins it
 *   names; a later device on that port must name the same pins, or `open()`
 *   refuses rather than reprogram a bus another device is using.
 * - Thread safety is the master driver's: it serialises transfers on one bus
 *   with its own lock, so two tasks may use two devices on one bus. A
 *   read-modify-write through `RegisterBus::update8()` is two transfers and is
 *   not atomic; the caller serialises a register two tasks write.
 *
 * The header names no ESP-IDF type, so it can be read by a host test and by the
 * coupling ratchet's public-header scan; the handles are opaque pointers.
 */
namespace Furble {
namespace I2c {

/** The outcome of the last transfer on a device. */
enum class Result : uint8_t {
  OK,
  NACK,       // the device did not acknowledge, or held SCL past its window
  TIMEOUT,    // the bus could not be taken, or the transfer did not finish
  BUS_ERROR,  // any other driver error, a bad argument included
  NOT_OPEN,   // no bus or no device handle
};

/** The two pins and the controller of one bus. */
struct Bus {
  int8_t sda;
  int8_t scl;
  uint8_t port;
};

class Device: public HAL::RegisterBus {
 public:
  /** Every transfer's bound. Long enough for a 32 byte read at 100 kHz. */
  static constexpr int TIMEOUT_MS = 20;
  /** Register plus payload, the most write() sends in one transfer. */
  static constexpr size_t MAX_WRITE = 16;

  constexpr Device(const Bus &bus, uint8_t address, uint32_t hz)
      : m_Bus(bus), m_Address(address), m_Hz(hz) {}

  /**
   * Create the port's bus if it is not up yet and add this device to it.
   * Idempotent. Returns false when the bus cannot be created, the port already
   * runs on other pins, or the device cannot be added.
   */
  bool open(void);

  /** True when the device answers its address. One attempt. */
  bool probe(void);

  /** Register read: the register byte, a repeated start, then `length` bytes. */
  bool read(uint8_t reg, uint8_t *data, size_t length) override;

  /** Register write: the register byte then `length` bytes, at most MAX_WRITE - 1. */
  bool write(uint8_t reg, const uint8_t *data, size_t length) override;

  /**
   * Raw write with no register framing: one START-to-STOP transfer, at most
   * TIMEOUT_MS. For controllers whose command or register is a two-byte
   * sequence the adapter can send unchanged (CST9217, GT911).
   */
  bool transmit(const uint8_t *data, size_t length);

  /**
   * Raw write, repeated START, then read: one combined transfer, at most
   * TIMEOUT_MS. For controllers that frame a 16-bit register themselves or
   * answer a command with a payload (CST9217, GT911).
   */
  bool writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength);

  /** A plain read with no register byte, for a controller that has none. */
  bool receive(uint8_t *data, size_t length);

  /** Busy-waits at least `us` microseconds, as RegisterBus requires. */
  void delayUs(uint32_t us) override;

  Result lastResult(void) const { return m_Last.load(std::memory_order_relaxed); }

  uint8_t address(void) const { return m_Address; }

 private:
  bool finish(int err);

  Bus m_Bus;
  uint8_t m_Address;
  uint32_t m_Hz;
  void *m_Device = nullptr;
  std::atomic<Result> m_Last {Result::NOT_OPEN};
};

}  // namespace I2c
}  // namespace Furble

#endif
