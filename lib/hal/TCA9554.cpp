#include "TCA9554.h"

namespace Furble {
namespace HAL {

namespace {
// Command bytes, TI SCPS233E (revised February 2017), section 8.6.2 Table 3.
constexpr uint8_t REG_INPUT = 0x00;
constexpr uint8_t REG_OUTPUT = 0x01;
constexpr uint8_t REG_POLARITY = 0x02;
constexpr uint8_t REG_CONFIG = 0x03;

uint8_t mask(uint8_t pin) {
  return static_cast<uint8_t>(1U << pin);
}
}  // namespace

bool TCA9554::setInput(uint8_t pin) {
  return (pin < PIN_COUNT) && m_Bus.update8(REG_CONFIG, mask(pin), mask(pin));
}

bool TCA9554::setOutput(uint8_t pin, bool level) {
  return write(pin, level) && m_Bus.update8(REG_CONFIG, mask(pin), 0);
}

bool TCA9554::write(uint8_t pin, bool level) {
  return (pin < PIN_COUNT) && m_Bus.update8(REG_OUTPUT, mask(pin), level ? mask(pin) : 0);
}

bool TCA9554::read(uint8_t pin, bool &level) {
  uint8_t value = 0;
  if ((pin >= PIN_COUNT) || !m_Bus.read8(REG_INPUT, value)) {
    return false;
  }
  level = (value & mask(pin)) != 0;
  return true;
}

bool TCA9554::setPolarity(uint8_t pin, bool inverted) {
  return (pin < PIN_COUNT) && m_Bus.update8(REG_POLARITY, mask(pin), inverted ? mask(pin) : 0);
}

}  // namespace HAL
}  // namespace Furble
