#include "FurbleI2c.h"

#include <cstring>
#include <mutex>

#include <driver/i2c_master.h>
#include <esp_rom_sys.h>

/*
 * The ESP-IDF I2C master adapter behind include/FurbleI2c.h.
 *
 * The bus table is per port, created on first use and never deleted: a board's
 * buses live for the whole session, and a deleted bus would leave every device
 * handle on it dangling. The table lock covers only the create-or-join step;
 * transfers are serialised by the master driver's own bus lock.
 */
namespace Furble {
namespace I2c {
namespace {

// The ESP32-S3 has two I2C controllers (SOC_I2C_NUM, soc/esp32s3/include/soc/
// soc_caps.h); a port outside the table is refused.
constexpr uint8_t PORTS = 2;
// The master driver's default glitch filter: pulses shorter than seven module
// clock cycles are ignored (i2c_master.h, i2c_master_bus_config_t).
constexpr uint8_t GLITCH_FILTER_CYCLES = 7;

struct BusSlot {
  i2c_master_bus_handle_t handle;
  int8_t sda;
  int8_t scl;
};

std::mutex g_TableMutex;
BusSlot g_Buses[PORTS] = {};

i2c_master_bus_handle_t joinBus(const Bus &bus) {
  if ((bus.port >= PORTS) || (bus.sda < 0) || (bus.scl < 0)) {
    return nullptr;
  }
  const std::lock_guard<std::mutex> guard(g_TableMutex);
  BusSlot &slot = g_Buses[bus.port];
  if (slot.handle != nullptr) {
    // A second device must not move the bus under the first one.
    return ((slot.sda == bus.sda) && (slot.scl == bus.scl)) ? slot.handle : nullptr;
  }
  i2c_master_bus_config_t config = {};
  config.i2c_port = static_cast<i2c_port_num_t>(bus.port);
  config.sda_io_num = static_cast<gpio_num_t>(static_cast<unsigned char>(bus.sda));
  config.scl_io_num = static_cast<gpio_num_t>(static_cast<unsigned char>(bus.scl));
  config.clk_source = I2C_CLK_SRC_DEFAULT;
  config.glitch_ignore_cnt = GLITCH_FILTER_CYCLES;
  // The boards carry their own pull-ups; the internal ones keep an idle bus
  // defined while a peripheral rail is still off, as lgfx::i2c::init() did.
  config.flags.enable_internal_pullup = 1;
  i2c_master_bus_handle_t handle = nullptr;
  if (i2c_new_master_bus(&config, &handle) != ESP_OK) {
    return nullptr;
  }
  slot = {handle, bus.sda, bus.scl};
  return handle;
}

}  // namespace

bool Device::finish(int err) {
  Result result = Result::BUS_ERROR;
  switch (err) {
    case ESP_OK:
      result = Result::OK;
      break;
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_NOT_FOUND:
      result = Result::NACK;
      break;
    case ESP_ERR_TIMEOUT:
      result = Result::TIMEOUT;
      break;
    default:
      break;
  }
  m_Last.store(result, std::memory_order_relaxed);
  return result == Result::OK;
}

bool Device::open(void) {
  if (m_Device != nullptr) {
    return true;
  }
  i2c_master_bus_handle_t bus = joinBus(m_Bus);
  if (bus == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  i2c_device_config_t config = {};
  config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  config.device_address = m_Address;
  config.scl_speed_hz = m_Hz;
  i2c_master_dev_handle_t device = nullptr;
  if (i2c_master_bus_add_device(bus, &config, &device) != ESP_OK) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  m_Device = device;
  m_Last.store(Result::OK, std::memory_order_relaxed);
  return true;
}

bool Device::probe(void) {
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  // The probe is a bus call: an address write with no data, whose NACK the
  // driver reports as ESP_ERR_NOT_FOUND (i2c_master.h, i2c_master_probe()).
  return finish(i2c_master_probe(g_Buses[m_Bus.port].handle, m_Address, TIMEOUT_MS));
}

bool Device::read(uint8_t reg, uint8_t *data, size_t length) {
  if ((data == nullptr) || (length == 0)) {
    m_Last.store(Result::BUS_ERROR, std::memory_order_relaxed);
    return false;
  }
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  return finish(i2c_master_transmit_receive(static_cast<i2c_master_dev_handle_t>(m_Device), &reg, 1,
                                            data, length, TIMEOUT_MS));
}

bool Device::write(uint8_t reg, const uint8_t *data, size_t length) {
  if ((data == nullptr) || (length == 0) || (length >= MAX_WRITE)) {
    m_Last.store(Result::BUS_ERROR, std::memory_order_relaxed);
    return false;
  }
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  // A stack packet, not a member: two tasks may write one device.
  uint8_t packet[MAX_WRITE];
  packet[0] = reg;
  memcpy(&packet[1], data, length);
  return finish(i2c_master_transmit(static_cast<i2c_master_dev_handle_t>(m_Device), packet,
                                    length + 1, TIMEOUT_MS));
}

bool Device::transmit(const uint8_t *data, size_t length) {
  if ((data == nullptr) || (length == 0)) {
    m_Last.store(Result::BUS_ERROR, std::memory_order_relaxed);
    return false;
  }
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  return finish(i2c_master_transmit(static_cast<i2c_master_dev_handle_t>(m_Device), data, length,
                                    TIMEOUT_MS));
}

bool Device::writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength) {
  if ((tx == nullptr) || (txLength == 0) || (rx == nullptr) || (rxLength == 0)) {
    m_Last.store(Result::BUS_ERROR, std::memory_order_relaxed);
    return false;
  }
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  return finish(i2c_master_transmit_receive(static_cast<i2c_master_dev_handle_t>(m_Device), tx,
                                            txLength, rx, rxLength, TIMEOUT_MS));
}

bool Device::receive(uint8_t *data, size_t length) {
  if ((data == nullptr) || (length == 0)) {
    m_Last.store(Result::BUS_ERROR, std::memory_order_relaxed);
    return false;
  }
  if (m_Device == nullptr) {
    m_Last.store(Result::NOT_OPEN, std::memory_order_relaxed);
    return false;
  }
  return finish(
      i2c_master_receive(static_cast<i2c_master_dev_handle_t>(m_Device), data, length, TIMEOUT_MS));
}

void Device::delayUs(uint32_t us) {
  esp_rom_delay_us(us);
}

}  // namespace I2c
}  // namespace Furble
