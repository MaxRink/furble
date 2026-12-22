#ifndef UC8253_STUBS_PANEL_LCD_HPP
#define UC8253_STUBS_PANEL_LCD_HPP

#include <cstdint>

#include <lgfx/v1/panel/Panel_Device.hpp>

namespace lgfx {

struct Panel_LCD: public Panel_Device {
  static constexpr uint8_t CMD_MADCTL = 0x36;
  static constexpr uint8_t MAD_MY = 0x80;
  static constexpr uint8_t MAD_MX = 0x40;
  static constexpr uint8_t MAD_MV = 0x20;
  static constexpr uint8_t MAD_BGR = 0x08;
  static constexpr uint8_t MAD_RGB = 0x00;

  virtual const uint8_t *getInitCommands(uint8_t) const { return nullptr; }
  virtual uint8_t getMadCtl(uint8_t) const { return 0; }
  virtual void setColorDepth_impl(color_depth_t) {}
  virtual void setRotation(uint_fast8_t r) {
    _rotation = static_cast<uint8_t>(r & 3);
    _internal_rotation = _rotation;
  }
  virtual void write_command(uint8_t) {}
  virtual void write_data(uint8_t) {}
};

}  // namespace lgfx

#endif
