#ifndef UC8253_STUBS_COLORTYPE_HPP
#define UC8253_STUBS_COLORTYPE_HPP

#include <cstdint>

namespace lgfx {

enum color_depth_t : uint16_t {
  bit_mask = 0x00FF,
  rgb565_2Byte = 16,
  rgb666_3Byte = 18,
  rgb888_3Byte = 24,
};

struct swap565_t {
  uint16_t raw = 0;
  uint8_t R8(void) const { return static_cast<uint8_t>((raw & 0x00F8) << 0); }
  uint8_t G8(void) const {
    return static_cast<uint8_t>(((raw & 0x0007) << 5) | ((raw & 0xE000) >> 11));
  }
  uint8_t B8(void) const { return static_cast<uint8_t>((raw & 0x1F00) >> 5); }
};

}  // namespace lgfx

#endif
