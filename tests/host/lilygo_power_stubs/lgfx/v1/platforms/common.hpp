#ifndef FURBLE_LILYGO_POWER_TEST_LGFX_COMMON_HPP
#define FURBLE_LILYGO_POWER_TEST_LGFX_COMMON_HPP

#include <cstdint>

// Time helpers src/FurbleLilyGoDevice.cpp uses. The power test never samples
// input, so these only need to exist and return a stable busy-loop clock.

namespace lgfx {

inline void delay(uint32_t milliseconds) {
  (void)milliseconds;
}

inline uint32_t millis(void) {
  return 0;
}

}  // namespace lgfx

#endif  // FURBLE_LILYGO_POWER_TEST_LGFX_COMMON_HPP
