#ifndef UC8253_STUBS_PANEL_DEVICE_HPP
#define UC8253_STUBS_PANEL_DEVICE_HPP

#include <cstdint>

#include <lgfx/v1/Bus.hpp>
#include <lgfx/v1/misc/colortype.hpp>

namespace lgfx {

enum class epd_mode_t : uint8_t {
  epd_quality = 1,
  epd_text = 2,
  epd_fast = 3,
  epd_fastest = 4,
};

struct Panel_Device {
  static constexpr uint8_t CMD_INIT_DELAY = 0x80;

  struct config_t {
    int16_t pin_cs = -1;
    int16_t pin_rst = -1;
    int16_t pin_busy = -1;
    uint16_t memory_width = 0;
    uint16_t memory_height = 0;
    uint16_t panel_width = 0;
    uint16_t panel_height = 0;
    int16_t offset_x = 0;
    int16_t offset_y = 0;
    uint8_t offset_rotation = 0;
    uint8_t dummy_read_pixel = 0;
    uint8_t dummy_read_bits = 0;
    bool invert = false;
    bool rgb_order = false;
  };

  virtual ~Panel_Device() = default;
  config_t config(void) const { return _cfg; }
  void config(const config_t &cfg) { _cfg = cfg; }
  epd_mode_t getEpdMode(void) const { return _epd_mode; }
  void setEpdMode(epd_mode_t mode) { _epd_mode = mode; }
  void startWrite(bool = true) {}
  void endWrite(void) {}
  void cs_control(bool) {}

 protected:
  IBus *_bus = nullptr;
  config_t _cfg {};
  color_depth_t _write_depth = color_depth_t::rgb565_2Byte;
  color_depth_t _read_depth = color_depth_t::rgb565_2Byte;
  epd_mode_t _epd_mode = epd_mode_t::epd_quality;
  uint8_t _rotation = 0;
  uint8_t _internal_rotation = 0;
  bool _invert = false;
};

}  // namespace lgfx

#endif
