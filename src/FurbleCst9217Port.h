#ifndef FURBLE_CST9217_PORT_H
#define FURBLE_CST9217_PORT_H

#include <cstddef>
#include <cstdint>

#include "CST9217.h"
#include "FurbleI2c.h"

/**
 * Production adapter from the shared I2C device to the Hynitron CST9217 Port.
 *
 * The CST9217 driver frames its own 16-bit registers, so this adapter forwards
 * whole packets through I2c::Device::transmit() and writeRead() instead of the
 * one-byte register methods. The reset line is an active-low GPIO; -1 leaves
 * it unwired and makes setReset() a no-op.
 *
 * No board in this tree wires a CST9217 yet (plans/387, plans/394): the
 * T-Watch Ultra's touch is bench-gated until its register protocol is verified.
 * The adapter is compiled and host-tested here as the reusable port for that
 * follow-up, not as a claimed board support path.
 */
namespace Furble {

class Cst9217Port final: public HAL::CST9217::Port {
 public:
  Cst9217Port(I2c::Device &device, int8_t resetPin);

  bool write(const uint8_t *tx, size_t length) override;
  bool writeRead(const uint8_t *tx, size_t txLength, uint8_t *rx, size_t rxLength) override;
  void setReset(bool asserted) override;
  void delayUs(uint32_t us) override;

 private:
  I2c::Device &m_Device;
  int8_t m_ResetPin;
};

}  // namespace Furble

#endif
