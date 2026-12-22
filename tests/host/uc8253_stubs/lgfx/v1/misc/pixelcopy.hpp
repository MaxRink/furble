#ifndef UC8253_STUBS_PIXELCOPY_HPP
#define UC8253_STUBS_PIXELCOPY_HPP

#include <cstdint>

namespace lgfx {

struct pixelcopy_t {
  const void *src_data = nullptr;
  uint32_t src_x32 = 0;
  int32_t src_y = 0;
  uint32_t (*fp_copy)(void *, uint32_t, uint32_t, pixelcopy_t *) = nullptr;
  uint32_t (*fp_skip)(uint32_t, uint32_t, pixelcopy_t *) = nullptr;
};

}  // namespace lgfx

#endif
