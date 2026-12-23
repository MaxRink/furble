// The production CST9217::Port adapter (src/FurbleCst9217Port.cpp) over the
// shared I2c::Device against the host I2C master double: raw packets keep no
// register framing, the reset GPIO is active low, and microsecond delays split
// into scheduler ticks plus a bounded ROM busy-wait.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <driver/i2c_master.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "FurbleCst9217Port.h"

struct i2c_master_bus_t {
  int port;
};

struct i2c_master_dev_t {
  i2c_master_bus_t *bus;
  uint16_t address;
  uint32_t hz;
};

namespace {

int g_Failures = 0;

void check(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++g_Failures;
  }
}

struct Transfer {
  std::string kind;
  std::vector<uint8_t> tx;
  size_t rxLength;
  int timeout;
};

struct GpioEvent {
  int pin;
  int level;
  int mode;
};

struct FakeState {
  i2c_master_bus_t bus = {};
  i2c_master_dev_t device = {};
  std::vector<Transfer> transfers;
  std::vector<GpioEvent> gpio;
  uint32_t romDelayUs = 0;
  uint32_t taskTicks = 0;
};

FakeState g_Fake;

}  // namespace

void esp_rom_delay_us(uint32_t microseconds) {
  g_Fake.romDelayUs += microseconds;
}

void vTaskDelay(TickType_t ticks) {
  g_Fake.taskTicks += ticks;
}

int gpio_set_direction(gpio_num_t pin, gpio_mode_t mode) {
  g_Fake.gpio.push_back({pin, -1, static_cast<int>(mode)});
  return 0;
}

int gpio_set_level(gpio_num_t pin, int level) {
  g_Fake.gpio.push_back({pin, level, -1});
  return 0;
}

int gpio_get_level(gpio_num_t) {
  return 1;
}

int gpio_pullup_en(gpio_num_t) {
  return 0;
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config,
                             i2c_master_bus_handle_t *handle) {
  g_Fake.bus.port = config->i2c_port;
  *handle = &g_Fake.bus;
  return ESP_OK;
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *handle) {
  g_Fake.device = {bus, config->device_address, config->scl_speed_hz};
  *handle = &g_Fake.device;
  return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t,
                              const uint8_t *data,
                              size_t size,
                              int timeout) {
  g_Fake.transfers.push_back({"tx", std::vector<uint8_t>(data, data + size), 0, timeout});
  return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t,
                                      const uint8_t *data,
                                      size_t txSize,
                                      uint8_t *out,
                                      size_t rxSize,
                                      int timeout) {
  g_Fake.transfers.push_back({"txrx", std::vector<uint8_t>(data, data + txSize), rxSize, timeout});
  for (size_t i = 0; i < rxSize; ++i) {
    out[i] = static_cast<uint8_t>(0x40 + i);
  }
  return ESP_OK;
}

esp_err_t i2c_master_receive(i2c_master_dev_handle_t, uint8_t *out, size_t length, int timeout) {
  g_Fake.transfers.push_back({"rx", {}, length, timeout});
  for (size_t i = 0; i < length; ++i) {
    out[i] = 0;
  }
  return ESP_OK;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t, uint16_t, int timeout) {
  g_Fake.transfers.push_back({"probe", {}, 0, timeout});
  return ESP_OK;
}

int main() {
  using Furble::Cst9217Port;
  using Furble::I2c::Device;

  Device device({3, 2, 0}, 0x5A, 400000);
  check(device.open(), "the CST9217 device opens on the shared adapter");
  check(g_Fake.device.address == 0x5A && g_Fake.device.hz == 400000,
        "the device address and clock reach the I2C driver");

  Cst9217Port port(device, 7);
  check(!g_Fake.gpio.empty() && g_Fake.gpio.back().pin == 7 && g_Fake.gpio.back().level == 1,
        "the adapter leaves an active-low reset line high at rest");

  const uint8_t command[] = {0xD1, 0x01};
  check(port.write(command, sizeof(command)), "a raw write succeeds");
  check(g_Fake.transfers.back().kind == "tx"
            && g_Fake.transfers.back().tx == std::vector<uint8_t> {0xD1, 0x01}
            && g_Fake.transfers.back().timeout == Device::TIMEOUT_MS,
        "a raw write forwards the two-byte packet with no register framing");

  const uint8_t readCommand[] = {0xD1, 0xFC};
  uint8_t reply[2] = {};
  check(port.writeRead(readCommand, sizeof(readCommand), reply, sizeof(reply)),
        "a raw write-then-read succeeds");
  check(g_Fake.transfers.back().kind == "txrx"
            && g_Fake.transfers.back().tx == std::vector<uint8_t> {0xD1, 0xFC}
            && g_Fake.transfers.back().rxLength == 2
            && g_Fake.transfers.back().timeout == Device::TIMEOUT_MS,
        "a raw write-then-read is one bounded repeated-start packet");
  check(reply[0] == 0x40 && reply[1] == 0x41, "the reply reaches the caller");

  const size_t beforeReset = g_Fake.gpio.size();
  port.setReset(true);
  check(g_Fake.gpio.size() == beforeReset + 2 && g_Fake.gpio[beforeReset].mode == 2
            && g_Fake.gpio[beforeReset + 1].pin == 7 && g_Fake.gpio[beforeReset + 1].level == 0,
        "setReset(true) configures the pin as output and drives it low");
  port.setReset(false);
  check(g_Fake.gpio.back().pin == 7 && g_Fake.gpio.back().level == 1,
        "setReset(false) releases it high");

  g_Fake.romDelayUs = 0;
  g_Fake.taskTicks = 0;
  port.delayUs(20);
  check(g_Fake.romDelayUs == 20 && g_Fake.taskTicks == 0,
        "a sub-millisecond wait uses the ROM busy-wait");
  port.delayUs(100000);
  check(g_Fake.taskTicks == pdMS_TO_TICKS(100) && g_Fake.romDelayUs == 20,
        "a millisecond wait yields to the scheduler");

  Cst9217Port noReset(device, -1);
  const size_t beforeNoReset = g_Fake.gpio.size();
  noReset.setReset(true);
  check(g_Fake.gpio.size() == beforeNoReset, "an unwired reset pin is a no-op");

  if (g_Failures == 0) {
    std::printf("cst9217-port: PASS\n");
    return EXIT_SUCCESS;
  }
  return EXIT_FAILURE;
}
