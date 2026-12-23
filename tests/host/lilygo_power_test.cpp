// The LilyGO panel-power gate in the production board I/O
// (src/FurbleLilyGoDevice.cpp).
//
// A failed AXP2101 panel-rail step must leave the panel unpowered. Platform's
// Display seam refuses begin(), and this pins the board I/O side as well:
// LilyGo::powerOn(false) returns false with no I2C transaction, so the
// T-Watch Ultra's XL9555 panel enable (address 0x20, pin 7) is never driven
// high and no shared-bus select is driven. powerOn(true) over the same fake
// bus proves the harness observes the XL9555 output and direction writes.

#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include <driver/i2c_master.h>

#include "FurbleLilyGo.h"

struct i2c_master_bus_t {
  int port;
  int sda;
  int scl;
};

struct i2c_master_dev_t {
  i2c_master_bus_t *bus;
  uint16_t address;
  uint32_t hz;
};

namespace {

int g_Failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_Failures;
  }
}

struct Transfer {
  uint16_t address;
  std::vector<uint8_t> bytes;
};

struct GpioWrite {
  int pin;
  int level;
  int mode;
};

struct FakeState {
  i2c_master_bus_t buses[4] = {};
  int busCount = 0;
  i2c_master_dev_t devices[8] = {};
  int deviceCount = 0;
  std::vector<Transfer> writes;
  std::vector<Transfer> reads;
  std::vector<GpioWrite> gpio;
};

FakeState g_Fake;

bool wroteReg(uint16_t address, uint8_t reg, uint8_t value) {
  for (const auto &t : g_Fake.writes) {
    if ((t.address == address) && (t.bytes.size() == 2) && (t.bytes[0] == reg)
        && (t.bytes[1] == value)) {
      return true;
    }
  }
  return false;
}

bool droveHigh(int pin) {
  bool high = false;
  bool output = false;
  for (const auto &g : g_Fake.gpio) {
    if (g.pin != pin) {
      continue;
    }
    high = high || (g.level == 1);
    output = output || (g.mode == GPIO_MODE_OUTPUT);
  }
  return high && output;
}

}  // namespace

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config,
                             i2c_master_bus_handle_t *handle) {
  if (g_Fake.busCount >= 4) {
    return ESP_ERR_NO_MEM;
  }
  i2c_master_bus_t &bus = g_Fake.buses[g_Fake.busCount++];
  bus.port = config->i2c_port;
  bus.sda = config->sda_io_num;
  bus.scl = config->scl_io_num;
  *handle = &bus;
  return ESP_OK;
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *handle) {
  if (g_Fake.deviceCount >= 8) {
    return ESP_ERR_NO_MEM;
  }
  i2c_master_dev_t &device = g_Fake.devices[g_Fake.deviceCount++];
  device.bus = bus;
  device.address = config->device_address;
  device.hz = config->scl_speed_hz;
  *handle = &device;
  return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device,
                              const uint8_t *data,
                              size_t size,
                              int timeout) {
  (void)timeout;
  g_Fake.writes.push_back({device->address, std::vector<uint8_t>(data, data + size)});
  return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device,
                                      const uint8_t *data,
                                      size_t size,
                                      uint8_t *out,
                                      size_t length,
                                      int timeout) {
  (void)timeout;
  g_Fake.reads.push_back({device->address, std::vector<uint8_t>(data, data + size)});
  for (size_t i = 0; i < length; ++i) {
    out[i] = 0;
  }
  return ESP_OK;
}

esp_err_t i2c_master_receive(i2c_master_dev_handle_t device,
                             uint8_t *out,
                             size_t length,
                             int timeout) {
  (void)timeout;
  g_Fake.reads.push_back({device->address, {}});
  for (size_t i = 0; i < length; ++i) {
    out[i] = 0;
  }
  return ESP_OK;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t address, int timeout) {
  (void)bus;
  (void)address;
  (void)timeout;
  return ESP_OK;
}

void esp_rom_delay_us(uint32_t microseconds) {
  (void)microseconds;
}

int gpio_set_direction(gpio_num_t pin, gpio_mode_t mode) {
  g_Fake.gpio.push_back({pin, -1, mode});
  return 0;
}

int gpio_set_level(gpio_num_t pin, int level) {
  g_Fake.gpio.push_back({pin, level, -1});
  return 0;
}

int gpio_get_level(gpio_num_t pin) {
  (void)pin;
  return 1;
}

int gpio_pullup_en(gpio_num_t pin) {
  (void)pin;
  return 0;
}

int main() {
  using Furble::LilyGo::BoardId;
  check(Furble::LilyGo::facts().id == BoardId::TWATCH_ULTRA,
        "the power test compiles the T-Watch Ultra row");

  // Rail failure: refuse before any side effect. In particular no I2C bus is
  // opened and no XL9555 output write (0x20 register 0x02 bit 7) is sent.
  check(!Furble::LilyGo::powerOn(false), "a failed panel rail refuses powerOn");
  check(g_Fake.busCount == 0, "no I2C bus is opened on a failed rail");
  check(g_Fake.writes.empty() && g_Fake.reads.empty(), "no I2C transfer runs on a failed rail");
  check(g_Fake.gpio.empty(), "no GPIO or select is driven on a failed rail");

  // Powered rail: the same production path enables the XL9555 panel output.
  check(Furble::LilyGo::powerOn(true), "a powered panel rail brings the gates up");
  check(g_Fake.busCount == 1, "the board I2C bus opens once");
  check(g_Fake.busCount == 1 && g_Fake.buses[0].port == 0 && g_Fake.buses[0].sda == 3
            && g_Fake.buses[0].scl == 2,
        "the bus is the facts row's port 0 SDA 3 SCL 2");
  check(g_Fake.deviceCount == 1 && g_Fake.devices[0].address == 0x20,
        "the XL9555 at 0x20 is the device opened");
  check(wroteReg(0x20, 0x02, 0x80), "the XL9555 output register drives panel enable pin 7 high");
  check(wroteReg(0x20, 0x06, 0x00), "the XL9555 configuration makes pin 7 an output");
  check(droveHigh(4) && droveHigh(36) && droveHigh(21),
        "the shared-bus selects NFC 4, LoRa 36 and SD 21 are driven high");

  // The production begin() path keeps state across retry probes: only the
  // first call configures pins and resets latches; later calls probe.
  auto &buttons = Furble::LilyGo::Buttons::getInstance();
  buttons.reset();
  check(buttons.begin(), "the production begin() configures the Ultra inputs");
  buttons.injectNav(Furble::LilyGo::Nav::SELECT);
  check(buttons.begin(), "a retried production begin() returns ready");
  check(buttons.pressed(Furble::LilyGo::Nav::SELECT),
        "a retried production begin() keeps a queued event");
  check(!buttons.pressed(Furble::LilyGo::Nav::SELECT),
        "and the event drains once");
  buttons.reset();

  if (g_Failures == 0) {
    std::printf("lilygo-power: PASS\n");
    return EXIT_SUCCESS;
  }
  return EXIT_FAILURE;
}
