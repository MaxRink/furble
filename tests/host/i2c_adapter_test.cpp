// The shared I2C register-bus adapter (src/FurbleI2c.cpp) against a host double
// of the ESP-IDF 5.5 I2C master driver (tests/host/i2c_shims).
//
// What is pinned: a register read is one write-then-read transfer and a write
// is one transfer of the register byte and its payload; every transfer carries
// the adapter's bound and never "wait forever" (-1); a NACK, a bus timeout and
// any other error are told apart in lastResult(); the adapter never retries on
// its own, so the caller's retry policy is the only one; one bus per port, with
// a second device joining it and a device naming other pins refused; and the
// lib/hal AXP2101 driver runs unchanged on top of it. The driver's error codes
// are the ones esp_driver_i2c i2c_master.c returns: ESP_ERR_INVALID_STATE for a
// NACK in a transaction, ESP_ERR_NOT_FOUND for a probe NACK, ESP_ERR_TIMEOUT for
// a bus that could not be taken.

#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include <driver/i2c_master.h>

#include "AXP2101.h"
#include "FurbleI2c.h"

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

void check(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

struct Transfer {
  std::string kind;
  uint16_t address;
  std::vector<uint8_t> written;
  size_t readLength;
  int timeout;
};

struct Fake {
  std::vector<i2c_master_bus_t *> buses;
  std::vector<i2c_master_dev_t *> devices;
  std::map<uint16_t, std::map<uint8_t, uint8_t>> registers;
  std::vector<Transfer> log;
  int busCreates = 0;
  // The next transfer's result; reset to ESP_OK after it is used.
  esp_err_t next = ESP_OK;
  bool failCreate = false;
};

Fake g_Fake;

esp_err_t takeNext(void) {
  const esp_err_t result = g_Fake.next;
  g_Fake.next = ESP_OK;
  return result;
}

}  // namespace

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config,
                             i2c_master_bus_handle_t *handle) {
  g_Fake.busCreates++;
  if (g_Fake.failCreate) {
    return ESP_ERR_NOT_FOUND;
  }
  check(config->flags.enable_internal_pullup == 1, "the bus keeps an idle line defined");
  check(config->clk_source == I2C_CLK_SRC_DEFAULT, "the default XTAL clock, never APB");
  auto *bus = new i2c_master_bus_t {config->i2c_port, config->sda_io_num, config->scl_io_num};
  g_Fake.buses.push_back(bus);
  *handle = bus;
  return ESP_OK;
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *handle) {
  check(config->dev_addr_length == I2C_ADDR_BIT_LEN_7, "7-bit addressing");
  auto *device = new i2c_master_dev_t {bus, config->device_address, config->scl_speed_hz};
  g_Fake.devices.push_back(device);
  *handle = device;
  return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev,
                              const uint8_t *data,
                              size_t size,
                              int timeout) {
  g_Fake.log.push_back({"tx", dev->address, std::vector<uint8_t>(data, data + size), 0, timeout});
  const esp_err_t result = takeNext();
  if (result == ESP_OK) {
    // The AXP2101 file: the first byte is the register, the rest are written
    // from there upwards.
    auto &file = g_Fake.registers[dev->address];
    for (size_t i = 1; i < size; ++i) {
      file[static_cast<uint8_t>(data[0] + i - 1)] = data[i];
    }
  }
  return result;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev,
                                      const uint8_t *data,
                                      size_t size,
                                      uint8_t *out,
                                      size_t length,
                                      int timeout) {
  g_Fake.log.push_back(
      {"txrx", dev->address, std::vector<uint8_t>(data, data + size), length, timeout});
  const esp_err_t result = takeNext();
  if (result == ESP_OK) {
    auto &file = g_Fake.registers[dev->address];
    for (size_t i = 0; i < length; ++i) {
      out[i] = file[static_cast<uint8_t>(data[0] + i)];
    }
  }
  return result;
}

esp_err_t i2c_master_receive(i2c_master_dev_handle_t dev,
                             uint8_t *out,
                             size_t length,
                             int timeout) {
  g_Fake.log.push_back({"rx", dev->address, {}, length, timeout});
  const esp_err_t result = takeNext();
  if (result == ESP_OK) {
    memset(out, 0x5A, length);
  }
  return result;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t, uint16_t address, int timeout) {
  g_Fake.log.push_back({"probe", address, {}, 0, timeout});
  return takeNext();
}

void esp_rom_delay_us(uint32_t) {}

namespace {

using Furble::I2c::Device;
using Furble::I2c::Result;

void checkTransfers(void) {
  Device pmic({42, 41, 1}, 0x34, 400000);
  check(pmic.lastResult() == Result::NOT_OPEN, "a device starts unopened");
  uint8_t byte = 0;
  check(!pmic.read(0x03, &byte, 1), "an unopened device refuses a transfer");
  check(g_Fake.log.empty(), "and sends nothing");

  check(pmic.open(), "the first device creates its bus");
  check(pmic.open(), "open() is idempotent");
  check(g_Fake.busCreates == 1, "one bus per port");
  check(g_Fake.buses[0]->port == 1 && g_Fake.buses[0]->sda == 42 && g_Fake.buses[0]->scl == 41,
        "the bus is on the device's port and pins");
  check(g_Fake.devices[0]->hz == 400000, "the device keeps its own clock");

  g_Fake.registers[0x34][0x03] = 0x4A;
  check(pmic.read(0x03, &byte, 1) && byte == 0x4A, "a register read returns the register");
  const Transfer &read = g_Fake.log.back();
  check(read.kind == "txrx" && read.written == std::vector<uint8_t> {0x03} && read.readLength == 1,
        "a register read is one write-then-read transfer");
  check(read.timeout == Device::TIMEOUT_MS && read.timeout > 0,
        "every transfer is bounded, never -1");
  check(pmic.lastResult() == Result::OK, "a good transfer reads OK");

  const uint8_t payload[] = {0x11, 0x22};
  check(pmic.write(0x90, payload, 2), "a write succeeds");
  check(g_Fake.log.back().kind == "tx"
            && g_Fake.log.back().written == std::vector<uint8_t> {0x90, 0x11, 0x22},
        "a write is the register byte then the payload, in one transfer");
  check(g_Fake.registers[0x34][0x91] == 0x22, "and lands on consecutive registers");

  // Raw transfer capability: no register framing, one bounded packet each.
  const uint8_t raw[] = {0xD1, 0x01};
  check(pmic.transmit(raw, sizeof(raw)), "a raw transmit succeeds");
  check(g_Fake.log.back().kind == "tx"
            && g_Fake.log.back().written == std::vector<uint8_t> {0xD1, 0x01},
        "a raw transmit sends the bytes with no register framing");
  check(g_Fake.log.back().timeout == Device::TIMEOUT_MS, "a raw transmit is bounded");

  const uint8_t command[] = {0xD1, 0xFC};
  uint8_t reply[2] = {};
  // The fake answers one write-then-read from the register file starting at
  // the first transmitted byte, so place the expected reply there.
  g_Fake.registers[0x34][0xD1] = 0x17;
  g_Fake.registers[0x34][0xD2] = 0x92;
  check(pmic.writeRead(command, sizeof(command), reply, sizeof(reply)),
        "a raw write-then-read succeeds");
  check(g_Fake.log.back().kind == "txrx"
            && g_Fake.log.back().written == std::vector<uint8_t> {0xD1, 0xFC}
            && g_Fake.log.back().readLength == 2,
        "a raw write-then-read is one repeated-start transfer");
  check(g_Fake.log.back().timeout == Device::TIMEOUT_MS, "and is bounded");
  check(reply[0] == 0x17 && reply[1] == 0x92, "the read payload is returned");
  check(!pmic.transmit(nullptr, 1) && !pmic.transmit(raw, 0)
            && !pmic.writeRead(nullptr, 1, reply, 2) && !pmic.writeRead(command, 1, nullptr, 2)
            && !pmic.writeRead(command, 1, reply, 0),
        "raw transfers refuse a null or empty buffer");
  g_Fake.next = ESP_ERR_INVALID_STATE;
  check(!pmic.transmit(raw, sizeof(raw)) && pmic.lastResult() == Result::NACK,
        "a raw transmit NACK is reported");
  g_Fake.next = ESP_ERR_TIMEOUT;
  check(!pmic.writeRead(command, sizeof(command), reply, sizeof(reply))
            && pmic.lastResult() == Result::TIMEOUT,
        "a raw write-then-read timeout is reported");

  uint8_t big[Device::MAX_WRITE] = {};
  const size_t before = g_Fake.log.size();
  check(!pmic.write(0x00, big, sizeof(big)), "a payload past the packet is refused");
  check(g_Fake.log.size() == before && pmic.lastResult() == Result::BUS_ERROR,
        "without touching the bus");
  check(!pmic.read(0x00, nullptr, 1) && !pmic.write(0x00, payload, 0),
        "a null or empty buffer is refused");

  // Error mapping, one attempt each: the adapter never retries for the caller.
  g_Fake.next = ESP_ERR_INVALID_STATE;
  size_t calls = g_Fake.log.size();
  check(!pmic.read(0x03, &byte, 1), "a NACK fails the read");
  check(pmic.lastResult() == Result::NACK, "and is reported as a NACK");
  check(g_Fake.log.size() == calls + 1, "with exactly one attempt");
  g_Fake.next = ESP_ERR_TIMEOUT;
  check(!pmic.write(0x90, payload, 1) && pmic.lastResult() == Result::TIMEOUT,
        "a bus that could not be taken is a timeout");
  g_Fake.next = ESP_FAIL;
  check(!pmic.read(0x03, &byte, 1) && pmic.lastResult() == Result::BUS_ERROR,
        "any other error is a bus error");
  check(pmic.read(0x03, &byte, 1) && pmic.lastResult() == Result::OK,
        "the next transfer is clean again");

  g_Fake.next = ESP_ERR_NOT_FOUND;
  check(!pmic.probe() && pmic.lastResult() == Result::NACK, "a probe NACK is a NACK");
  check(g_Fake.log.back().kind == "probe" && g_Fake.log.back().address == 0x34,
        "a probe is an address-only bus call");
  check(pmic.probe(), "a probe that is acknowledged passes");

  // A second device on the port joins the bus; one naming other pins is refused.
  Device expander({42, 41, 1}, 0x20, 100000);
  check(expander.open(), "a second device joins the port's bus");
  check(g_Fake.busCreates == 1, "without a second bus");
  check(g_Fake.devices.back()->bus == g_Fake.buses[0] && g_Fake.devices.back()->hz == 100000,
        "on the same bus, at its own clock");
  Device stray({17, 18, 1}, 0x3C, 400000);
  check(!stray.open() && stray.lastResult() == Result::NOT_OPEN,
        "a device naming other pins on a used port is refused");

  Device keyboard({18, 8, 0}, 0x55, 100000);
  check(keyboard.open() && g_Fake.busCreates == 2, "another port gets its own bus");
  uint8_t key = 0;
  check(keyboard.receive(&key, 1) && key == 0x5A, "a plain read has no register byte");
  check(g_Fake.log.back().kind == "rx" && g_Fake.log.back().timeout == Device::TIMEOUT_MS,
        "and is bounded too");
  Device unopened({1, 2, 0}, 0x10, 100000);
  check(!unopened.transmit(raw, sizeof(raw)) && unopened.lastResult() == Result::NOT_OPEN,
        "an unopened raw transmit reports NOT_OPEN");
  check(!unopened.writeRead(command, sizeof(command), reply, sizeof(reply))
            && unopened.lastResult() == Result::NOT_OPEN,
        "an unopened raw write-then-read reports NOT_OPEN");

  Device badPort({1, 2, 7}, 0x10, 100000);
  check(!badPort.open(), "a port the SoC does not have is refused");
}

void checkDriverOnAdapter(void) {
  // The lib/hal driver unchanged on top: probe() is the REG 03 identity read.
  Device bus({42, 41, 1}, Furble::HAL::AXP2101::ADDRESS, 400000);
  check(bus.open(), "the PMIC device opens on the existing bus");
  Furble::HAL::AXP2101 pmic(bus, 0);
  g_Fake.registers[0x34][0x03] = 0x4A;
  check(pmic.probe(), "the AXP2101 identity reads through the adapter");
  g_Fake.registers[0x34][0x90] = 0x00;
  check(pmic.setRail(Furble::HAL::AXP2101::Rail::ALDO4, true), "a rail switch goes through");
  check(g_Fake.registers[0x34][0x90] == 0x08, "REG 90 bit 3 is ALDO4");
  g_Fake.next = ESP_ERR_INVALID_STATE;
  check(!pmic.probe(), "a NACK reaches the driver as a failed read");
}

}  // namespace

int main() {
  checkTransfers();
  checkDriverOnAdapter();
  for (auto *device : g_Fake.devices) {
    delete device;
  }
  for (auto *bus : g_Fake.buses) {
    delete bus;
  }
  if (g_Failures == 0) {
    std::cout << "i2c-adapter: PASS\n";
    return 0;
  }
  return 1;
}
