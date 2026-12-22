#ifndef UC8253_STUBS_PANEL_AMOLED_HPP
#define UC8253_STUBS_PANEL_AMOLED_HPP

#include <cstdint>

#include <lgfx/v1/panel/Panel_Device.hpp>

namespace lgfx {

struct Panel_AMOLED: public Panel_Device {
  virtual const uint8_t *getInitCommands(uint8_t) const { return nullptr; }
  virtual color_depth_t setColorDepth(color_depth_t depth) {
    _write_depth = depth;
    return _write_depth;
  }
  virtual void setRotation(uint_fast8_t r) {
    _rotation = static_cast<uint8_t>(r & 3);
    _internal_rotation = _rotation;
  }
  void write_cmd(uint8_t) {}
};

}  // namespace lgfx

#endif
