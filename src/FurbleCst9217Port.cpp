#include "FurbleCst9217Port.h"

#include <driver/gpio.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace Furble {

Cst9217Port::Cst9217Port(I2c::Device &device, int8_t resetPin)
    : m_Device(device), m_ResetPin(resetPin) {
  if (m_ResetPin >= 0) {
    const auto pin = static_cast<gpio_num_t>(static_cast<uint8_t>(m_ResetPin));
    (void)gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    (void)gpio_set_level(pin, 1);
  }
}

bool Cst9217Port::write(const uint8_t *tx, size_t length) {
  return m_Device.transmit(tx, length);
}

bool Cst9217Port::writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength) {
  return m_Device.writeRead(tx, txLength, rx, rxLength);
}

void Cst9217Port::setReset(bool asserted) {
  if (m_ResetPin < 0) {
    return;
  }
  const auto pin = static_cast<gpio_num_t>(static_cast<uint8_t>(m_ResetPin));
  (void)gpio_set_direction(pin, GPIO_MODE_OUTPUT);
  // RSTn is active low: asserted drives the line low, released drives it high.
  (void)gpio_set_level(pin, asserted ? 0 : 1);
}

void Cst9217Port::delayUs(uint32_t us) {
  const uint32_t ms = us / 1000;
  const uint32_t remainder = us % 1000;
  if (ms != 0) {
    vTaskDelay(pdMS_TO_TICKS(ms));
  }
  if (remainder != 0) {
    esp_rom_delay_us(remainder);
  }
}

}  // namespace Furble
