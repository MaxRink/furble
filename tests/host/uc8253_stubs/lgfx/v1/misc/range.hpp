#ifndef UC8253_STUBS_RANGE_HPP
#define UC8253_STUBS_RANGE_HPP

#include <cstdint>

namespace lgfx {

struct range_t {
  int_fast16_t first = 0;
  int_fast16_t last = 0;

  bool empty(void) const { return first > last; }
  bool intersectsWith(int_fast16_t a, int_fast16_t b) const {
    return !empty() && !(b < first || a > last);
  }
};

struct range_rect_t {
  union {
    struct {
      int_fast16_t left;
      int_fast16_t right;
    };
    range_t horizon;
  };
  union {
    struct {
      int_fast16_t top;
      int_fast16_t bottom;
    };
    range_t vertical;
  };

  range_rect_t() : left(0), right(-1), top(0), bottom(-1) {}

  bool empty(void) const { return horizon.empty() || vertical.empty(); }
};

}  // namespace lgfx

#endif
