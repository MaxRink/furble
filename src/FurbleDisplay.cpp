#include "FurbleDisplay.h"

#include <cstring>

#include "FurbleBoardCaps.h"
#include "FurbleLilyGo.h"

/*
 * The LilyGO display path.
 *
 * M5Unified knows none of these boards, so the panel is built here from the
 * M5GFX controller class plus the board's real wiring. Two devices cover the
 * family's panels:
 *
 * - `lgfx::Panel_ST7789` over an ordinary SPI bus, for the T-Deck's 2.8 inch
 *   320x240 IPS panel. The same SPI bus carries the MicroSD card and the
 *   optional SX1262, whose chip selects LilyGo::powerOn() drives high before
 *   the panel's first command, so only the selected device answers.
 * - `lgfx::Panel_CO5300` over a quad-SPI bus, for the T-Watch Ultra's 2.06 inch
 *   AMOLED. M5GFX 0.2.27's class says 502x410, but the controller's own init
 *   programs a 410 column by 502 row window at column 22, and the part has no
 *   row/column exchange, so the port configures the native 410x502 at offset
 *   22 and drives it at rotation 0, in portrait.
 * - `lgfx::Panel_SH110x` over I2C, for the T-Beam Supreme's 128x64 SH1106.
 *
 * Nothing else about the boards belongs here: brightness, rails and the
 * peripheral gate are in FurbleLilyGo and the platform, and the profile row is
 * in FurbleBoard.
 */

#if FURBLE_HAS_OWN_PANEL

#include <lvgl.h>

#if defined(FURBLE_SIM)

#include <lgfx/v1/platforms/sdl/Panel_sdl.hpp>

#else  // FURBLE_SIM

#include <driver/gpio.h>
#include <lgfx/v1/Light.hpp>
#if FURBLE_PANEL_128X64
#include <lgfx/v1/panel/Panel_SSD1306.hpp>
#include <lgfx/v1/platforms/esp32/Bus_I2C.hpp>
#else
#include <lgfx/v1/panel/Panel_CO5300.hpp>
#include <lgfx/v1/panel/Panel_ST7789.hpp>
#include <lgfx/v1/platforms/esp32/Bus_SPI.hpp>
#endif

#endif  // FURBLE_SIM

namespace Furble {
namespace Display {
namespace {

using namespace Furble::LilyGo;

#if defined(FURBLE_SIM)

// The simulator window scale. sim/CMakeLists.txt and sim/build.sh define
// M5GFX_SCALE=2 for the M5 models; the LilyGO models use the same value so a
// scenario's window is the same size class as the others.
#if defined(M5GFX_SCALE)
constexpr uint_fast8_t SIM_SCALE = M5GFX_SCALE;
#else
constexpr uint_fast8_t SIM_SCALE = 1;
#endif

/**
 * The simulated panel.
 *
 * The SDL panel draws a window at the board's real geometry and takes the pixel
 * format the UI pushes. It models the panel, not its controller: panel init
 * commands and bus timing are not exercised in the simulator, which is why the
 * controller configuration is pinned by the host test against the facts row
 * instead.
 */
class SimPanel: public lgfx::LGFX_Device {
 public:
  SimPanel(void) {
#if FURBLE_PANEL_128X64
    // The T-Beam's panel is a fixed 128x64 module with no facts row: its
    // geometry is the constant the driver programs.
    auto cfg = m_Panel.config();
    cfg.panel_width = TBEAM_PANEL_WIDTH;
    cfg.panel_height = TBEAM_PANEL_HEIGHT;
    cfg.memory_width = TBEAM_PANEL_WIDTH;
    cfg.memory_height = TBEAM_PANEL_HEIGHT;
#else
    const Facts &f = facts();
    auto cfg = m_Panel.config();
    // The SDL panel has no controller to program, so it models the driven
    // size: the native geometry with the same rotation swap M5GFX applies on
    // hardware. A wrong fact then shows up as a wrong window here.
    cfg.panel_width = drivenWidth(f.panel);
    cfg.panel_height = drivenHeight(f.panel);
    cfg.memory_width = drivenWidth(f.panel);
    cfg.memory_height = drivenHeight(f.panel);
#endif
    // The controller's address-window offset has no meaning in a frame buffer
    // the SDL panel draws from its origin.
    cfg.offset_x = 0;
    cfg.offset_y = 0;
    cfg.offset_rotation = 0;
    cfg.bus_shared = false;
    m_Panel.config(cfg);
    m_Panel.setScaling(SIM_SCALE, SIM_SCALE);
    setPanel(&m_Panel);
  }

  bool start(void) { return lgfx::LGFX_Device::init_without_reset(false); }

  lgfx::Panel_sdl m_Panel;
};

#else  // FURBLE_SIM

/**
 * A digital backlight.
 *
 * The T-Deck's backlight is an AW9364 driven by a pulse train on GPIO42, not a
 * PWM dimmer: the panel's brightness is the number of pulses the driver sees.
 * M5GFX's Light_PWM would hold a duty cycle instead, which that part does not
 * read as a level. This port therefore drives the pin as on or off and reports
 * the limitation in plans/387; the 16-level pulse interface is a follow-up that
 * needs the AW9364 datasheet or a scope capture, neither of which the vendor
 * publishes.
 */
class LightDigital: public lgfx::ILight {
 public:
  explicit LightDigital(int8_t pin) : m_Pin(pin) {}

  bool init(uint8_t brightness) override {
    if (m_Pin < 0) {
      return false;
    }
    const auto gpio = static_cast<gpio_num_t>(m_Pin);
    (void)gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
    setBrightness(brightness);
    return true;
  }

  void setBrightness(uint8_t brightness) override {
    if (m_Pin < 0) {
      return;
    }
    (void)gpio_set_level(static_cast<gpio_num_t>(m_Pin), brightness == 0 ? 0 : 1);
  }

 private:
  int8_t m_Pin;
};

#if !FURBLE_PANEL_128X64
/** The T-Deck's ST7789 over the shared SPI bus. */
class SpiPanel: public lgfx::LGFX_Device {
 public:
  SpiPanel(void) : m_Light(-1) {
    const Facts &f = facts();

    auto bus_cfg = m_Bus.config();
    bus_cfg.spi_host = static_cast<spi_host_device_t>(f.spi.host);
    bus_cfg.freq_write = f.spi.frequency;
    bus_cfg.freq_read = 16000000;
    bus_cfg.pin_sclk = f.spi.sck;
    bus_cfg.pin_miso = f.spi.miso;
    bus_cfg.pin_mosi = f.spi.mosi;
    bus_cfg.spi_mode = 0;
    bus_cfg.spi_3wire = true;
    bus_cfg.use_lock = true;
    // The MicroSD card shares this bus, so a file read and a flush must not
    // interleave: bus_shared below makes M5GFX take the bus lock around a
    // transaction, which is the same arrangement the M5 boards use.
    // A non-zero channel selects SPI_DMA_CH_AUTO in Bus_SPI::init(); the value
    // itself is not a channel number.
    bus_cfg.dma_channel = 1;
    m_Bus.config(bus_cfg);

    auto panel_cfg = m_Panel.config();
    panel_cfg.pin_cs = f.panel.cs;
    panel_cfg.pin_rst = f.panel.rst;
    panel_cfg.pin_busy = -1;
    // Native 240x320; start() then selects rotation 1, which is the landscape
    // orientation the UI draws in.
    panel_cfg.panel_width = f.panel.width;
    panel_cfg.panel_height = f.panel.height;
    panel_cfg.memory_width = f.panel.width;
    panel_cfg.memory_height = f.panel.height;
    panel_cfg.offset_x = f.panel.offsetX;
    panel_cfg.offset_y = f.panel.offsetY;
    panel_cfg.offset_rotation = 0;
    panel_cfg.invert = f.panel.invert;
    // RGB, not M5GFX's BGR default: Panel_LCD sets MADCTL bit 3 (BGR) when
    // rgb_order is false, and the vendor clears it (T-Deck
    // lib/TFT_eSPI/User_Setups/Setup210_LilyGo_T_Deck.h TFT_RGB_ORDER TFT_RGB,
    // LilyGoLib TDeckDisplayConfig.h MADCTL 0x00/0x60/0xA0/0xC0).
    panel_cfg.rgb_order = true;
    panel_cfg.bus_shared = true;
    panel_cfg.dlen_16bit = false;
    m_Panel.config(panel_cfg);

    m_Panel.setBus(&m_Bus);
    if (f.panel.backlight >= 0) {
      m_Light = LightDigital(f.panel.backlight);
      m_Panel.setLight(&m_Light);
    }
    setPanel(&m_Panel);
  }

  bool start(void) {
    const PanelWiring &panel = facts().panel;
    if (!lgfx::LGFX_Device::init_without_reset(false)) {
      return false;
    }
    // Rotation 1 is landscape on the ST7789's fixed column/row order.
    setRotation(panel.rotation);
    return true;
  }

  lgfx::Bus_SPI m_Bus;
  lgfx::Panel_ST7789 m_Panel;
  LightDigital m_Light;
};

/** The T-Watch Ultra's CO5300 over its quad-SPI bus. */
class QspiPanel: public lgfx::LGFX_Device {
 public:
  QspiPanel(void) {
    const Facts &f = facts();

    auto bus_cfg = m_Bus.config();
    // SPI3_HOST, so the card keeps SPI2_HOST for its own bus.
    bus_cfg.spi_host = static_cast<spi_host_device_t>(f.qspi.host);
    bus_cfg.freq_write = f.qspi.frequency;
    bus_cfg.freq_read = 16000000;
    // The quad bus takes the four data lines instead of MISO/MOSI; M5GFX
    // switches to quad mode when all four are set (Bus_SPI.cpp).
    bus_cfg.pin_sclk = f.qspi.sck;
    bus_cfg.pin_io0 = f.qspi.io0;
    bus_cfg.pin_io1 = f.qspi.io1;
    bus_cfg.pin_io2 = f.qspi.io2;
    bus_cfg.pin_io3 = f.qspi.io3;
    bus_cfg.spi_mode = 0;
    bus_cfg.spi_3wire = true;
    bus_cfg.use_lock = true;
    bus_cfg.dma_channel = 1;  // non-zero selects SPI_DMA_CH_AUTO
    m_Bus.config(bus_cfg);

    auto panel_cfg = m_Panel.config();
    panel_cfg.pin_cs = f.panel.cs;
    panel_cfg.pin_rst = f.panel.rst;
    panel_cfg.pin_busy = -1;
    panel_cfg.panel_width = f.panel.width;
    panel_cfg.panel_height = f.panel.height;
    panel_cfg.memory_width = f.panel.width;
    panel_cfg.memory_height = f.panel.height;
    // Panel_CO5300's own init programs columns 22 to 431, and
    // Panel_AMOLED::setWindow adds config().offset_x to every window, so the
    // native geometry is 410x502 at offset 22 and a full frame is CASET 22 to
    // 431, RASET 0 to 501. Every window must also start and span in pairs;
    // the UI's LVGL rounder keeps it that way (FURBLE_PANEL_PAIRED_WINDOW).
    panel_cfg.offset_x = f.panel.offsetX;
    panel_cfg.offset_y = f.panel.offsetY;
    panel_cfg.offset_rotation = 0;
    panel_cfg.invert = f.panel.invert;
    panel_cfg.rgb_order = false;
    panel_cfg.bus_shared = false;
    panel_cfg.dlen_16bit = false;
    m_Panel.config(panel_cfg);

    m_Panel.setBus(&m_Bus);
    // No GPIO backlight: Panel_AMOLED::setBrightness writes the controller's
    // 0x51 brightness register, so brightness is a panel command here.
    setPanel(&m_Panel);
  }

  bool start(void) {
    const PanelWiring &panel = facts().panel;
    if (panel.rst >= 0) {
      // The panel has a reset line and init_without_reset() does not touch it, so
      // the port pulses it here. CO5300 datasheet V0.01 6.6, pp. 115-116: the low
      // pulse tRESW must be at least 10 us (10 ms is generous), and the part
      // needs 5 ms before a command and 120 ms before Sleep Out after it, so
      // 120 ms covers both. Without this the panel comes up in whatever state
      // the previous rail cycle left it in.
      const auto rst = static_cast<gpio_num_t>(panel.rst);
      (void)gpio_set_direction(rst, GPIO_MODE_OUTPUT);
      (void)gpio_set_level(rst, 0);
      lgfx::delay(10);
      (void)gpio_set_level(rst, 1);
      lgfx::delay(120);
    }
    if (!lgfx::LGFX_Device::init_without_reset(false)) {
      return false;
    }
    // Rotation 0, the only one this controller can show the geometry in.
    setRotation(panel.rotation);
    return true;
  }

  lgfx::Bus_SPI m_Bus;
  lgfx::Panel_CO5300 m_Panel;
};

#endif  // !FURBLE_PANEL_128X64

#if FURBLE_PANEL_128X64
// LilyGO T-Beam Supreme: a 1.3 inch 128x64 SH1106 on the board's own I2C bus 0
// at SDA 17 and SCL 18, with the 7-bit address strapped by R51 and R52 per
// radio band. The magnetometer shares the bus and also answers 0x3C on some
// variants, which is why both addresses are probed and the decision is the
// header's choosePanelAddress().
constexpr int8_t TBEAM_SDA = 17;
constexpr int8_t TBEAM_SCL = 18;
constexpr int8_t TBEAM_I2C_PORT = 0;
constexpr uint32_t TBEAM_I2C_FREQ = 400000;
constexpr uint8_t TBEAM_ADDRESS_PRIMARY = 0x3C;
// The init list leaves contrast at 0x00, and the UI applies the stored
// brightness only once it exists, so begin() leaves the panel visible.
constexpr uint8_t TBEAM_BOOT_CONTRAST = 128;
// The SH1106 has 132 columns of RAM for a 128 pixel window, and the 128x64
// module shows columns 2 to 129. Both display drivers the vendor's factory code
// names for this board use 2: U8g2 u8x8_d_ssd1306_128x64_noname.c
// u8x8_sh1106_128x64_noname_display_info default_x_offset, and ThingPulse
// SH1106Wire.h, which sends lower column address 0x02 per page
// (LilyGo-LoRa-Series examples/Factory/utilities.h DISPLAY_MODEL and
// DISPLAY_MODEL_SSD_LIB). A bench look confirms it.
constexpr uint8_t TBEAM_OFFSET_X = 2;

/**
 * The 128x64 module, as a class derived from M5GFX's SH110x driver.
 *
 * The base constructor sets 128 rows and its init list programs multiplex 0x7F,
 * which a 64-common part decodes as pages 0 to 7 repeated. Both the geometry and
 * the init list are set here, and the multiplex value comes from the same
 * constant the simulator window is built with.
 */
class Sh1106Panel64: public lgfx::Panel_SH110x {
 public:
  Sh1106Panel64(void) {
    _cfg.panel_width = TBEAM_PANEL_WIDTH;
    _cfg.panel_height = TBEAM_PANEL_HEIGHT;
    _cfg.memory_width = TBEAM_PANEL_WIDTH;
    _cfg.memory_height = TBEAM_PANEL_HEIGHT;
    _cfg.offset_x = TBEAM_OFFSET_X;
    _cfg.offset_y = 0;
  }

 protected:
  // The list lives in the header so display-probe pins the bytes this sends.
  const uint8_t *getInitCommands(uint8_t listno) const override {
    return (listno == 0) ? Detail::SH1106_128X64_INIT : nullptr;
  }
};

/** The T-Beam's SH1106 over the board's own I2C bus. */
class Sh1106Panel: public lgfx::LGFX_Device {
 public:
  Sh1106Panel(void) {
    auto cfg = m_Bus.config();
    cfg.freq_write = TBEAM_I2C_FREQ;
    cfg.freq_read = TBEAM_I2C_FREQ;
    cfg.pin_scl = TBEAM_SCL;
    cfg.pin_sda = TBEAM_SDA;
    cfg.i2c_port = TBEAM_I2C_PORT;
    cfg.i2c_addr = TBEAM_ADDRESS_PRIMARY;
    // SH110x command and data control bytes, the M5GFX defaults.
    cfg.prefix_cmd = 0x00;
    cfg.prefix_data = 0x40;
    cfg.prefix_len = 1;
    m_Bus.config(cfg);
    m_Panel.setBus(&m_Bus);
    setPanel(&m_Panel);
  }

  /**
   * Probe both strapped addresses, then bring the panel up at the one that
   * answered. M5GFX reports a NACK from i2c_wait() through endTransaction(), so
   * that result is the acknowledgement; checking the begin call alone always
   * succeeds. A NACK on both leaves the display unready.
   */
  bool start(void) {
    if (!lgfx::i2c::init(TBEAM_I2C_PORT, TBEAM_SDA, TBEAM_SCL).has_value()) {
      return false;
    }
    const uint8_t address = Detail::probePanel(probe);
    if (address == 0) {
      return false;
    }
    auto cfg = m_Bus.config();
    cfg.i2c_addr = address;
    m_Bus.config(cfg);
    if (!lgfx::LGFX_Device::init_without_reset(false)) {
      return false;
    }
    setBrightness(TBEAM_BOOT_CONTRAST);
    return true;
  }

  lgfx::Bus_I2C m_Bus;
  Sh1106Panel64 m_Panel;

 private:
  static bool probe(uint8_t address) {
    return Detail::probeAddress(
        [address]() {
          return lgfx::i2c::beginTransaction(TBEAM_I2C_PORT, address, TBEAM_I2C_FREQ, false)
              .has_value();
        },
        []() { return lgfx::i2c::endTransaction(TBEAM_I2C_PORT).has_value(); });
  }
};
#endif  // FURBLE_PANEL_128X64

#endif  // FURBLE_SIM

#if defined(FURBLE_SIM)
SimPanel g_Panel;
#elif FURBLE_PANEL_128X64
Sh1106Panel g_Panel;
#elif FURBLE_PANEL_410X502
QspiPanel g_Panel;
#else
SpiPanel g_Panel;
#endif

bool s_Ready = false;

}  // namespace

lgfx::LGFX_Device &screen(void) {
  return g_Panel;
}

bool begin(void) {
  if (s_Ready) {
    return true;
  }
#if !defined(FURBLE_SIM) && !FURBLE_PANEL_128X64
  // The board's peripheral gate and PMIC rails come up before the panel: on the
  // T-Watch Ultra the panel supply is switched by the XL9555 output that
  // powerOn() sets, and on the T-Deck the panel sits behind GPIO10, which
  // powerOn() raises and lets settle. The T-Beam
  // has no such gate: Platform::init() brings its AXP2101 rails up first and
  // the OLED sits on ALDO1, which is never cut at runtime.
  if (!powerOn()) {
    return false;
  }
#endif
#if defined(FURBLE_SIM)
  s_Ready = g_Panel.init_without_reset(false);
#else
  s_Ready = g_Panel.start();
#endif
  return s_Ready;
}

bool ready(void) {
  return s_Ready;
}

int32_t width(void) {
  return s_Ready ? screen().width() : 0;
}

int32_t height(void) {
  return s_Ready ? screen().height() : 0;
}

Detail::Extent uiExtent(void) {
#if FURBLE_PANEL_128X64
  const int32_t nominalW = TBEAM_PANEL_WIDTH;
  const int32_t nominalH = TBEAM_PANEL_HEIGHT;
#else
  const PanelWiring &panel = facts().panel;
  const int32_t nominalW = drivenWidth(panel);
  const int32_t nominalH = drivenHeight(panel);
#endif
  return Detail::resolveExtent(s_Ready, width(), height(), nominalW, nominalH);
}

void attach(lv_display_t *display) {
#if FURBLE_PANEL_PAIRED_WINDOW
  // The controller takes windows in column and row pairs and M5GFX drops any
  // other window without an error, so a flush starting on an odd column or
  // spanning an odd width never reached the panel. Rounding every invalidated
  // area to pairs is the LVGL rounder: lv_inv_area() lets this event widen the
  // area, and the partial renderer rounds its band height through the same
  // event (lv_refr.c get_max_row()), so every flush is a whole number of pairs.
  lv_display_add_event_cb(
      display,
      [](lv_event_t *e) {
        auto *area = static_cast<lv_area_t *>(lv_event_get_param(e));
        if (area != nullptr) {
          Detail::roundToPairs(area->x1, area->y1, area->x2, area->y2);
        }
      },
      LV_EVENT_INVALIDATE_AREA, nullptr);
#else
  (void)display;
#endif
}

}  // namespace Display
}  // namespace Furble

#endif  // FURBLE_HAS_OWN_PANEL
