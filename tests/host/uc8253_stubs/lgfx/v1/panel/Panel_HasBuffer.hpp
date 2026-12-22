#ifndef UC8253_STUBS_PANEL_HAS_BUFFER_HPP
#define UC8253_STUBS_PANEL_HAS_BUFFER_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

#include <lgfx/v1/Bus.hpp>
#include <lgfx/v1/misc/colortype.hpp>
#include <lgfx/v1/misc/pixelcopy.hpp>
#include <lgfx/v1/misc/range.hpp>
#include <lgfx/v1/panel/Panel_Device.hpp>

namespace lgfx {

struct Panel_HasBuffer: public Panel_Device {
  void setBus(IBus *bus) { _bus = bus; }

  virtual bool init(bool) {
    _bufStorage.assign(_get_buffer_length(), 0);
    _buf = _bufStorage.data();
    return true;
  }

  virtual color_depth_t setColorDepth(color_depth_t depth) = 0;
  virtual void setInvert(bool invert) = 0;
  virtual void setSleep(bool flg) = 0;
  virtual void setPowerSave(bool flg) = 0;
  virtual void waitDisplay(void) = 0;
  virtual bool displayBusy(void) = 0;
  virtual void display(uint_fast16_t x, uint_fast16_t y, uint_fast16_t w, uint_fast16_t h) = 0;
  virtual void writeFillRectPreclipped(uint_fast16_t x,
                                       uint_fast16_t y,
                                       uint_fast16_t w,
                                       uint_fast16_t h,
                                       uint32_t rawcolor) = 0;
  virtual void writeImage(uint_fast16_t x,
                          uint_fast16_t y,
                          uint_fast16_t w,
                          uint_fast16_t h,
                          pixelcopy_t *param,
                          bool use_dma) = 0;
  virtual void writePixels(pixelcopy_t *param, uint32_t len, bool use_dma) = 0;
  virtual uint32_t readCommand(uint_fast16_t, uint_fast8_t, uint_fast8_t) = 0;
  virtual uint32_t readData(uint_fast8_t, uint_fast8_t) = 0;
  virtual void readRect(uint_fast16_t x,
                        uint_fast16_t y,
                        uint_fast16_t w,
                        uint_fast16_t h,
                        void *dst,
                        pixelcopy_t *param) = 0;

  void setRotation(uint_fast8_t r) {
    _rotation = static_cast<uint8_t>(r & 3);
    _internal_rotation = _rotation;
  }

  void startWrite(bool = true) {}
  void endWrite(void) {}
  void rst_control(bool) {}

  void command_list(const uint8_t *addr) {
    if (addr == nullptr || _bus == nullptr) {
      return;
    }
    while (!(addr[0] == 0xFF && addr[1] == 0xFF)) {
      const uint8_t cmd = *addr++;
      const uint8_t len = *addr++;
      const bool hasDelay = (len & CMD_INIT_DELAY) != 0;
      const uint8_t count = static_cast<uint8_t>(len & ~CMD_INIT_DELAY);
      _bus->writeCommand(cmd, 8);
      for (uint8_t i = 0; i < count; ++i) {
        _bus->writeData(*addr++, 8);
      }
      if (hasDelay) {
        ++addr;
      }
    }
  }

  void _rotate_pos(uint_fast16_t &, uint_fast16_t &) {}
  void _rotate_pos(uint_fast16_t &, uint_fast16_t &, uint_fast16_t &, uint_fast16_t &) {}

 protected:
  virtual const uint8_t *getInitCommands(uint8_t listno) const = 0;
  virtual size_t _get_buffer_length(void) const = 0;

  uint8_t *_buf = nullptr;
  std::vector<uint8_t> _bufStorage;
  range_rect_t _range_mod;
  uint_fast16_t _xs = 0;
  uint_fast16_t _ys = 0;
  uint_fast16_t _xe = 0;
  uint_fast16_t _ye = 0;
  uint_fast16_t _xpos = 0;
  uint_fast16_t _ypos = 0;
};

}  // namespace lgfx

#endif
