#ifndef UC8253_STUBS_BUS_HPP
#define UC8253_STUBS_BUS_HPP

#include <cstdint>
#include <vector>

namespace lgfx {

struct IBus {
  virtual ~IBus() = default;
  virtual void writeCommand(uint32_t data, uint_fast8_t bit_length) = 0;
  virtual void writeData(uint32_t data, uint_fast8_t bit_length) = 0;
  virtual void writeBytes(const uint8_t *data, uint32_t length, bool dc, bool use_dma) = 0;
  virtual void wait(void) = 0;
};

}  // namespace lgfx

#endif
