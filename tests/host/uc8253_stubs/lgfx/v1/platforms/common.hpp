#ifndef UC8253_STUBS_COMMON_HPP
#define UC8253_STUBS_COMMON_HPP

#include <cstdint>
#include <functional>

namespace lgfx {

enum class pin_mode_t {
  input,
  output,
};

struct HostSimClock {
  uint32_t nowMs = 0;
  std::function<bool(int_fast16_t)> busyPinFn;
};

inline HostSimClock &hostSimClock(void) {
  static HostSimClock clock;
  return clock;
}

inline unsigned long millis(void) {
  return hostSimClock().nowMs;
}

inline void delay(uint32_t ms) {
  hostSimClock().nowMs += ms;
}

inline void pinMode(int_fast16_t, pin_mode_t) {}

inline bool gpio_in(int_fast16_t pin) {
  if (hostSimClock().busyPinFn) {
    return hostSimClock().busyPinFn(pin);
  }
  return true;
}

}  // namespace lgfx

#endif
