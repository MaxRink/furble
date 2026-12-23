#include "FurbleLilyGo.h"

#include "FurbleBoardCaps.h"

/*
 * The board I/O side of the LilyGO seam: the input pins, the keyboard and
 * expander on the shared I2C adapter, and the peripheral gates. The PMIC and
 * its rail plan belong to the platform (src/FurblePlatform.cpp), which runs the
 * row's plan before the panel comes up. src/FurbleLilyGo.cpp keeps the family
 * facts and the pure decoders so the host test can pin them without a bus or a
 * GPIO.
 *
 * Nothing here runs on an M5 board, and nothing here runs in a host test: the
 * whole file is behind the LilyGO capability macro plus the simulator arm,
 * which is why it may include the driver headers.
 */
#if FURBLE_LILYGO_BOARD

#if defined(FURBLE_SIM) || defined(FURBLE_LILYGO_NO_DEVICE_IO)

// Two builds take this arm: the simulator, which models the input devices
// through its scenario driver and has no I2C bus or GPIO, and the host test,
// which pins the latch. Both only reset and latch state; the decoders themselves
// live in src/FurbleLilyGo.cpp and are tested directly.
namespace Furble {
namespace LilyGo {

void Buttons::reset(void) {
  m_Levels = 0;
  m_Pending = 0;
  m_Releasing = 0;
  m_Held = 0;
  m_PmicLevel = 0;
  m_Samples = 0;
  m_Steps[0] = 0;
  m_Steps[1] = 0;
  m_Configured = false;
  m_Trackball.reset();
  m_PmicKey.reset();
}

bool Buttons::begin(void) {
  if (!m_Configured) {
    reset();
    m_Configured = true;
  }
  return true;
}

void Buttons::sample(void) {
  ++m_Samples;
}

bool powerOn(bool panelRailReady) {
  return panelRailReady;
}

}  // namespace LilyGo
}  // namespace Furble

#else  // FURBLE_SIM || FURBLE_LILYGO_NO_DEVICE_IO

#include <driver/gpio.h>
#include <lgfx/v1/platforms/common.hpp>

#include "FurbleI2c.h"
#include "XL9555.h"

namespace Furble {
namespace LilyGo {
namespace {

// The keyboard is polled, because nothing tells the host a key is waiting: the
// schematic's C3_INT net to GPIO46 is never driven by the shipped keyboard
// firmware (T-Deck examples/Keyboard_ESP32C3/Keyboard_ESP32C3.ino has no
// output on it), so the line idles at its pull-up. That firmware also keeps a
// single byte, overwritten by the next key, so a second key inside one poll
// interval is lost. The poll is by elapsed time, not by UI cycle, because the
// loop runs every 5 ms with the panel on and up to every 20 ms with it off:
// every 20 ms with the panel on and every cycle with it off, so no interval is
// longer than 20 ms, at about 50 one-byte reads a second on a 100 kHz bus.
constexpr uint32_t KEYBOARD_POLL_MS = 20;
// The ST7789V leaves reset within tRT, at most 120 ms (ST7789V datasheet v1.3,
// 7.4.5 Reset Timing, Table 9, p. 48), and the T-Deck has no reset line: the
// panel resets with its supply, which GPIO10 switches on. The panel's first
// command must not arrive inside that window.
constexpr uint32_t PERIPHERAL_SETTLE_MS = 120;
// The T-Deck keyboard controller runs its bus at 100 kHz: the vendor's
// Keyboard_T_Deck_Master example calls Wire.begin(SDA, SCL) and its slave
// firmware calls Wire.begin(0x55, SDA, SCL, 100000UL). A faster clock is a
// bench check, not a guess to make here.
constexpr uint32_t KEYBOARD_I2C_FREQ = 100000;
// The XL9555 and the AXP2101 share the Ultra's bus at 400 kHz, the rate the
// lgfx adapters this replaced used for both.
constexpr uint32_t EXPANDER_I2C_FREQ = 400000;

I2c::Device &keyboardDevice(void) {
  static I2c::Device device(facts().i2c.bus, facts().i2c.keyboardAddress, KEYBOARD_I2C_FREQ);
  return device;
}

I2c::Device &expanderDevice(void) {
  static I2c::Device device(facts().i2c.bus, facts().i2c.expanderAddress, EXPANDER_I2C_FREQ);
  return device;
}

void configureInputPin(int8_t pin) {
  if (pin < 0) {
    return;
  }
  const auto gpio = static_cast<gpio_num_t>(static_cast<uint8_t>(pin));
  (void)gpio_set_direction(gpio, GPIO_MODE_INPUT);
  // The vendor configures every one of these INPUT_PULLUP. The click and the
  // side button are switches to ground, the click sharing the BOOT strapping
  // pin and its external pull-up; the four trackball lines are push-pull Hall
  // switch outputs, where the pull-up only holds a line whose rail is off.
  (void)gpio_pullup_en(gpio);
}

bool readPin(int8_t pin) {
  if (pin < 0) {
    return false;
  }
  return gpio_get_level(static_cast<gpio_num_t>(static_cast<uint8_t>(pin))) == 0;
}

/**
 * Raise the expander output that enables the panel supply. The expander is
 * on the board bus, so one lost transfer gets a second attempt before the panel
 * is given up for the session.
 */
bool enablePanelSupply(const Facts &f) {
  if ((f.i2c.expanderAddress == 0) || (f.i2c.expanderPanelPin < 0)) {
    return true;
  }
  I2c::Device &bus = expanderDevice();
  if (!bus.open()) {
    return false;
  }
  HAL::XL9555 expander(bus);
  const auto pin = static_cast<uint8_t>(f.i2c.expanderPanelPin);
  return expander.setOutput(pin, true) || expander.setOutput(pin, true);
}

void driveHigh(int8_t pin) {
  if (pin < 0) {
    return;
  }
  const auto gpio = static_cast<gpio_num_t>(static_cast<uint8_t>(pin));
  (void)gpio_set_level(gpio, 1);
  (void)gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
}

}  // namespace

bool powerOn(bool panelRailReady) {
  // A failed PMIC panel-rail step leaves the panel unpowered. Refuse before any
  // side effect, so the XL9555 panel enable and the selects are not driven
  // into a part with no supply behind it.
  if (!panelRailReady) {
    return false;
  }
  const Facts &f = facts();
  // The supplies first, the gate or the expander enable (the PMIC rails ran
  // already), so a select is never driven into an unpowered part.
  if (f.peripheralPower >= 0) {
    driveHigh(f.peripheralPower);
  }
  const bool powered = enablePanelSupply(f);
  // Every other device on a shared SPI bus is deselected before anything is
  // clocked on it, as the vendor does right after the supply.
  for (const int8_t pin : f.idleHigh) {
    driveHigh(pin);
  }
  if (f.peripheralPower >= 0) {
    lgfx::delay(PERIPHERAL_SETTLE_MS);
  }
  return powered;
}

void Buttons::reset(void) {
  m_Levels = 0;
  m_Pending = 0;
  m_Releasing = 0;
  m_Held = 0;
  m_PmicLevel = 0;
  m_Samples = 0;
  m_Steps[0] = 0;
  m_Steps[1] = 0;
  m_Configured = false;
  m_Trackball.reset();
  m_PmicKey.reset();
}

bool Buttons::begin(void) {
  const Facts &f = facts();
  if (!m_Configured) {
    configureInputPin(f.input.trackballLeft);
    configureInputPin(f.input.trackballRight);
    configureInputPin(f.input.trackballUp);
    configureInputPin(f.input.trackballDown);
    configureInputPin(f.input.trackballClick);
    configureInputPin(f.input.sideButton);
    reset();
    m_Configured = true;
  }

  if (f.i2c.keyboardAddress == 0) {
    return true;
  }
  // The controller needs time to bring its matrix up after the peripheral rail
  // comes on; the vendor's own master example waits 500 ms before its first
  // read and treats a NACK as "keyboard offline". One read here reports the
  // same thing without stalling the UI, and the UI retries begin() while the
  // state above is kept: a key, trackball step or held role sampled during the
  // retry window must not be wiped by begin().
  uint8_t pending = 0;
  return keyboardDevice().open() && keyboardDevice().receive(&pending, 1);
}

void Buttons::sample(void) {
  const Facts &f = facts();
  uint8_t levels = 0;

  // The trackball reports motion as line toggles, so a completed step is a
  // one-shot event, exactly like a key, and a ball at rest reports nothing.
  // Steps the ball completes faster than LVGL reads them (one per press and
  // release, about 66 ms) are counted, up to Buttons::MAX_QUEUED_STEPS, not
  // merged. ponytail: the lines are sampled once per UI cycle, so two toggles
  // of one line inside a 5 ms cycle cancel out; a GPIO edge interrupt or a
  // PCNT unit is the upgrade if a fast roll on the bench undercounts.
  const Nav step =
      m_Trackball.sample(readPin(f.input.trackballLeft), readPin(f.input.trackballRight),
                         readPin(f.input.trackballUp), readPin(f.input.trackballDown));
  if (step != Nav::NONE) {
    injectStep(step);
  }
  if (readPin(f.input.trackballClick)) {
    levels |= 0x04;
  }
  if (readPin(f.input.sideButton)) {
    switch (f.input.sideButtonRole) {
      case Nav::LEFT:
        levels |= 0x01;
        break;
      case Nav::RIGHT:
        levels |= 0x02;
        break;
      case Nav::SELECT:
        levels |= 0x04;
        break;
      case Nav::NONE:
        break;
    }
  }

  // lgfx::millis() is esp_timer based and monotonic; the subtraction is wrap safe.
  static uint32_t s_KeyPollMs = 0;
  const uint32_t now = lgfx::millis();
  const bool pollDue = (m_Samples == 0) || ((now - s_KeyPollMs) >= KEYBOARD_POLL_MS);
  if ((f.i2c.keyboardAddress != 0) && pollDue) {
    s_KeyPollMs = now;
    uint8_t key = 0;
    if (keyboardDevice().receive(&key, 1) && (key != 0)) {
      // Queued, never latched for one sample: LVGL reads the input devices every
      // 33 ms and this sampler runs every 5 ms, so a key that lived for a
      // single sample would be lost about six times in seven.
      injectKey(key);
    }
  }

  m_Levels = levels;
  ++m_Samples;
}

}  // namespace LilyGo
}  // namespace Furble

#endif  // FURBLE_SIM || FURBLE_LILYGO_NO_DEVICE_IO
#endif  // FURBLE_LILYGO_BOARD
