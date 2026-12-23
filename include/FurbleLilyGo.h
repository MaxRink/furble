#ifndef FURBLE_LILYGO_H
#define FURBLE_LILYGO_H

#include <cstdint>

#include "FurbleAxpPower.h"
#include "FurbleI2c.h"

/**
 * The LilyGO family: the facts every LilyGO board in this port shares, and the
 * seam its input devices and board bring-up go through.
 *
 * Why this exists. M5Unified knows no LilyGO board: its per-board pin table
 * describes M5 hardware, so a LilyGO image that let M5Unified choose would read
 * pins that are not there. Each LilyGO image therefore pins M5GFX at a
 * display-less M5 name only to suppress the autodetect probes
 * (`post:patches/m5gfx_board.py`), and everything board-specific comes from
 * here: the buses, the panel wiring, the input devices, the PMIC and its rail
 * plan.
 *
 * What another board costs. One row in this table, one arm in
 * `FURBLE_LILYGO_ROW` in FurbleBoardCaps.h, one profile row in
 * src/FurbleBoard.cpp, one environment, and a simulator row. The panel path
 * covers the three controllers the family uses (`PanelKind`), every I2C device
 * goes through one adapter (include/FurbleI2c.h), and an AXP2101 board's whole
 * power path is the row's rail plan (include/FurbleAxpPower.h), so a board built
 * from those parts needs no new code. A board with a controller M5GFX 0.2.27
 * does not carry, or a PMIC other than the AXP2101, needs a driver first:
 * plans/387 and plans/394 record which LilyGO products that is true for, and
 * they are deliberately absent from this table rather than guessed at.
 *
 * Every value below is cited to a LilyGO document in
 * plans/387-lilygo-family-port.md, plans/390-tbeam-supreme-port.md and
 * plans/394-lilygo-hal.md, which also list what the vendor does not settle.
 * Nothing here is inferred from a similar board.
 */
namespace Furble {
namespace LilyGo {

/** The LilyGO products this port has a fact row for, in FURBLE_LILYGO_ROW order. */
enum class BoardId : uint8_t {
  TDECK = 0,
  TWATCH_ULTRA = 1,
  TBEAM_SUPREME = 2,
};

/** The panel controller, which is also the display code path. */
enum class PanelKind : uint8_t {
  ST7789_SPI,   // M5GFX lgfx::Panel_ST7789 over SPI
  CO5300_QSPI,  // M5GFX lgfx::Panel_CO5300 over QSPI
  SH1106_I2C,   // M5GFX lgfx::Panel_SH110x over the row's I2C bus
};

/** One navigation event, in the three roles the UI's input devices use. */
enum class Nav : uint8_t {
  NONE,
  LEFT,
  RIGHT,
  SELECT,
};

/**
 * The SPI bus an SPI panel hangs from, all -1 on a quad-SPI or I2C panel.
 *
 * `host` is an ESP-IDF `spi_host_device_t` value, not an index: SPI2_HOST is 1
 * and SPI3_HOST is 2, the two general purpose hosts of the ESP32-S3 (SPI0 and
 * SPI1 are the flash and PSRAM buses). A microSD card on the same wires is the
 * board row's business (`Board::Profile::sd`), not this table's.
 */
struct SpiBus {
  int8_t sck;
  int8_t miso;
  int8_t mosi;
  uint8_t host;
  uint32_t frequency;
};

/**
 * The quad-SPI panel bus: one clock and four data lines, no MISO/MOSI pair,
 * and the host it is driven on. All pins -1 on an SPI or I2C panel.
 */
struct QspiBus {
  int8_t sck;
  int8_t io0;
  int8_t io1;
  int8_t io2;
  int8_t io3;
  uint8_t host;
  uint32_t frequency;
};

/**
 * The panel's wiring and its native geometry.
 *
 * `width` and `height` are the panel's own size at rotation 0, which is the
 * size the controller's address window is programmed in, and `offsetX`/`offsetY`
 * are that window's offsets. The port then drives the panel at `rotation`, and
 * M5GFX swaps both the size and the offsets for an odd rotation, so the size the
 * UI draws in is drivenWidth()/drivenHeight(). Keeping the native numbers here
 * is what makes the driver's column window checkable: the CO5300's own init
 * programs columns 22 to 431, which is a 410 column panel at offset 22.
 *
 * An odd rotation needs a controller that can exchange rows and columns. The
 * ST7789 can (MADCTL MV); the CO5300 cannot, because its MADCTL has MY, MX and
 * RGB and no MV bit (CO5300 datasheet V0.01, 7.5.29 MADCTL, p. 172), so that
 * panel is driven at its native rotation 0. An SH1106_I2C panel sits on the
 * row's I2C bus (`Facts::i2c`) and has no CS, D/C, reset or backlight line.
 */
struct PanelWiring {
  PanelKind kind;
  int8_t cs;
  int8_t dc;  // -1 for a QSPI or I2C panel, which has no D/C line
  int8_t rst;
  int8_t backlight;  // -1 when the panel has no GPIO backlight
  int16_t width;
  int16_t height;
  uint16_t offsetX;
  uint16_t offsetY;
  uint8_t rotation;
  bool invert;
};

/** The width the UI draws in: the native width, swapped for an odd rotation. */
constexpr int16_t drivenWidth(const PanelWiring &panel) {
  return (panel.rotation & 1) != 0 ? panel.height : panel.width;
}

/** The height the UI draws in: the native height, swapped for an odd rotation. */
constexpr int16_t drivenHeight(const PanelWiring &panel) {
  return (panel.rotation & 1) != 0 ? panel.width : panel.height;
}

/**
 * The board I2C bus and the devices this port talks to on it.
 *
 * On the T-Beam this is the OLED's bus; its PMIC is on a second bus, which is
 * `PmicWiring::bus`. On the T-Watch Ultra both are one bus.
 */
struct I2cWiring {
  I2c::Bus bus;
  // 0 when the board has no I2C key matrix. The T-Deck schematic routes a
  // C3_INT net to GPIO46, but the shipped keyboard firmware never drives it,
  // so the controller is polled and no interrupt pin is a fact here.
  uint8_t keyboardAddress;
  uint8_t expanderAddress;  // XL9555, 0 when the board has no IO expander
  int8_t expanderPanelPin;  // the expander output that enables the panel supply, -1 for none
};

/**
 * The board's AXP2101 and its power path. `address` 0 means no PMIC, and then
 * `plan` is null. The plan is the whole bring-up: the rails in order, the
 * charger, the TS pin, the backup cell and the GPS rail (AxpPower::Plan).
 */
struct PmicWiring {
  I2c::Bus bus;
  uint8_t address;
  const AxpPower::Plan *plan;
};

/**
 * The navigation hardware.
 *
 * A `-1` pin means the board does not have that switch. The T-Watch Ultra and
 * the T-Beam have no trackball, so every trackball pin is -1 there. The side
 * button (a GPIO switch to ground) and the AXP2101 power key each fill the UI
 * role their column names; NONE leaves the switch out of the UI.
 */
struct InputWiring {
  int8_t trackballRight;
  int8_t trackballUp;
  int8_t trackballLeft;
  int8_t trackballDown;
  int8_t trackballClick;
  int8_t sideButton;
  Nav sideButtonRole;
  Nav pmicKeyRole;
};

/**
 * The I2S speaker the board wires.
 *
 * The two boards with a speaker use a MAX98357A class-D amplifier with no
 * enable pin, so the amplifier is always powered and the fields describe the
 * I2S clocks only. A `-1` data pin means the board has no speaker.
 */
struct SpeakerWiring {
  int8_t bck;
  int8_t ws;
  int8_t dataOut;
  uint8_t port;
};

/** The most chip selects a board holds high before its shared bus is used. */
constexpr int IDLE_HIGH_PINS = 3;

/** Everything one LilyGO board's bring-up needs. */
struct Facts {
  BoardId id;
  const char *name;
  SpiBus spi;
  /** The quad-SPI bus a CO5300 panel hangs from; all -1 otherwise. */
  QspiBus qspi;
  PanelWiring panel;
  I2cWiring i2c;
  PmicWiring pmic;
  InputWiring input;
  SpeakerWiring speaker;
  /**
   * Driven high before any peripheral is used.
   *
   * The T-Deck gates its keyboard, panel, SD and radio supply with GPIO10 and
   * the vendor says peripherals may only be used while it is high on battery
   * power. -1 on a board without the gate.
   */
  int8_t peripheralPower;
  /** Battery voltage divider input, -1 when the board has no ADC divider. */
  int8_t batteryAdc;
  /**
   * Chip selects driven high when the peripherals power up, -1 for an unused
   * slot. A shared SPI bus may carry only one selected device, and a part
   * furble does not drive (a radio, an NFC reader) must not float its select
   * while the panel or the card is clocked. The vendor sets the same pins in
   * the same place: T-Deck UnitTest.ino setup(), LilyGoLib
   * LilyGoUltra::initShareSPIPins().
   */
  int8_t idleHigh[IDLE_HIGH_PINS];
};

/** The fact row for one board. Valid for every BoardId. */
const Facts &factsFor(BoardId id);

/** The fact row of the board this image is built for (FURBLE_LILYGO_ROW). */
const Facts &facts(void);

/**
 * Decode one byte from the T-Deck keyboard controller.
 *
 * The ESP32-C3 keyboard firmware sends one character per key press and 0x00
 * when nothing is pending. Enter is 0x0D and Backspace is 0x08; Alt+C sends
 * 0x0C. Every other byte is the key's character, with Shift already applied,
 * and has no navigation meaning in a UI with no text entry: it decodes to
 * NONE. The key map has no arrow keys, so the keyboard cannot move focus; see
 * plans/387.
 */
Nav decodeKey(uint8_t byte);

/**
 * The T-Deck trackball, turned from line toggles into navigation steps.
 *
 * The four direction lines are AN48841B Hall switches (T-Deck schematic UZ1 to
 * UZ4), not switches to ground: each line toggles as a magnet pole passes and
 * rests at whatever level the last pole left. A level therefore means nothing,
 * and reading one as "held" repeats a direction forever after the ball stops.
 * Motion is the edges. The vendor counts them the same way: T-Deck
 * UnitTest.ino mouse_read() steps once per level change, and LilyGoLib attaches
 * one FALLING interrupt per line, which is one step per two edges.
 *
 * Left and Up fold into LEFT, Right and Down into RIGHT, because every list in
 * the UI is one-dimensional. A role steps once per `EDGES_PER_STEP` edges on
 * its lines, and partial counts are dropped after `IDLE_RESET_SAMPLES` quiet
 * samples, so one stray edge cannot combine with another minutes later.
 */
class TrackballSteps {
 public:
  /**
   * Edges per navigation step. Two is one full magnet period, the vendor's
   * one-FALLING-edge-per-step rate. A calibration knob, not a datasheet value:
   * the ball's feel on the bench decides it.
   */
  static constexpr uint8_t EDGES_PER_STEP = 2;
  /** Quiet samples after which a partial count is dropped (about 0.5 s). */
  static constexpr uint16_t IDLE_RESET_SAMPLES = 100;

  /**
   * Feed one sample of the four line levels. The first sample only primes the
   * last levels, so power-on resting levels are never motion. Returns LEFT or
   * RIGHT when a step completes, otherwise NONE.
   */
  Nav sample(bool left, bool right, bool up, bool down);

  /** Forget the last levels and any partial count. */
  void reset(void) { *this = TrackballSteps(); }

 private:
  uint8_t m_Last = 0;
  bool m_Primed = false;
  uint8_t m_Back = 0;
  uint8_t m_Forward = 0;
  uint16_t m_Idle = 0;
};

/**
 * The AXP2101 power key, turned from its REG 49 latches into a level and taps.
 *
 * The platform polls the latches at 50 Hz and each read clears them
 * (AXP2101::readPowerKey()), so one poll can carry a falling edge, a rising
 * edge, both, and the short or long press latch. The PMIC has no key level
 * register, so the level is rebuilt from those:
 *
 * - The short press latch is a completed click: the key went down and came
 *   back up before the long press time. The vendor factory code treats it as
 *   "pressed" (LilyGo-LoRa-Series LoRaBoards.cpp loopPMU(),
 *   isPekeyShortPressIrq()). With a falling edge in the same poll from rest it
 *   is a tap; in every case the key ends released.
 * - Both edges with no short press latch are contact bounce around one
 *   transition, so the level ends opposite to where it started: a bouncing
 *   press holds, a bouncing release lets go.
 * - A falling edge alone starts a hold and a rising edge alone ends it.
 * - The long press latch means the PMIC still sees the key down past its long
 *   press time, so a poll that carries it without a rising edge holds.
 *
 * ponytail: a release and a new press inside one 20 ms poll, with no short
 * latch, reads as a release; the next long press latch or edge restores it.
 * The UI times its 800 ms hold itself, as on every other board.
 */
class PmicKeySteps {
 public:
  struct Step {
    bool held;
    bool tap;
  };

  /** Feed one poll's latches. */
  Step sample(bool falling, bool rising, bool shortPress, bool longPress);

  void reset(void) { m_Held = false; }

 private:
  bool m_Held = false;
};

/**
 * The board's input devices, sampled once per UI cycle.
 *
 * The three roles are the ones the UI already has: LEFT and RIGHT move the
 * focused row, SELECT activates it. On the T-Deck the trackball drives all
 * three and the keyboard's Enter and Backspace drive SELECT and LEFT; on the
 * T-Watch Ultra and the T-Beam the side button and the AXP2101 power key drive
 * the roles their row names. A keyboard key, a trackball step and a power key
 * tap are one-shot events, so they are latched here and consumed by the next
 * read; the click, the side button and a held power key read as levels.
 */
class Buttons {
 public:
  static Buttons &getInstance();

  /**
   * Configure the pins once, then probe the keyboard bus.
   *
   * The first call configures the input pins and clears the latches. Later
   * calls are retry probes for a keyboard controller that has not answered
   * yet, so they keep queued key and trackball events, held roles and the
   * power key level instead of wiping input the UI has already sampled.
   * Returns false when the keyboard bus does not answer; the UI retries
   * without resetting state.
   */
  bool begin(void);

  /**
   * Clear the latches and forget the pin configuration, so the next begin()
   * configures and resets again. Used by host tests to start a case clean.
   */
  void reset(void);

  /** Read the hardware into this cycle's level state and queue key events. */
  void sample(void);

  /**
   * True when `role` reads as pressed.
   *
   * The level devices (the trackball click, the side button, a held power key)
   * answer directly. A key, a queued trackball step or a power key tap is a
   * one-shot: the first call that sees it reports pressed and arms a release,
   * and the next call for that role reports released. That keeps a press alive
   * until LVGL actually reads the input device, which polls at about 33 ms
   * against this driver's 5 ms sample, so a press cannot be swallowed between
   * two samples. Not const: a read consumes the event.
   */
  bool pressed(Nav role);

  /** True when any role is pressed or a key event is still queued. */
  bool anyPressed(void) const;

  /** Number of latched samples, for the host test. */
  uint32_t samples(void) const { return m_Samples; }

  /** Test and simulator seam: feed one keyboard byte without a bus. */
  void injectKey(uint8_t byte);

  /** Test and simulator seam: feed one navigation event without a bus. */
  void injectNav(Nav nav);

  /**
   * Most trackball steps queued per direction. A step needs a pressed read and
   * a released read, so LVGL takes one about every 66 ms; a fast roll queues
   * the rest instead of merging them. The cap bounds how far the focus keeps
   * moving after the ball stops: four steps is about a quarter second.
   */
  static constexpr uint8_t MAX_QUEUED_STEPS = 4;

  /**
   * Queue one trackball step (LEFT or RIGHT). Steps are counted, not merged,
   * and a step the other way drops the opposite queue, because the hand
   * reversed. The sampler calls it; the host test drives it directly.
   */
  void injectStep(Nav step);

  /**
   * Feed one poll of the power key's edge latches. The platform owns the PMIC
   * and its poll rate and calls this; the role is the row's pmicKeyRole, and a
   * row whose role is NONE ignores the key.
   */
  void pmicKey(bool falling, bool rising, bool shortPress, bool longPress);

  /**
   * Test and simulator seam: hold or release a navigation role.
   *
   * A keyboard key is momentary, so a scenario that wants a held key cannot get
   * one by injecting a byte. This asserts the role as a level for as long as the
   * caller keeps it down, through the same pressed() seam the read callbacks
   * use, so a hold really does reach the long-press handler. The firmware never
   * calls it.
   */
  void injectHold(Nav role, bool held);

 private:
  Buttons(void) = default;

  uint8_t m_Levels = 0;     // level devices, one bit per Nav role
  uint8_t m_Pending = 0;    // key events not yet read by LVGL
  uint8_t m_Releasing = 0;  // key events whose press was read, release next
  uint8_t m_Held = 0;       // simulator-only held roles
  uint8_t m_Steps[2] = {};  // queued trackball steps: [0] LEFT, [1] RIGHT
  uint8_t m_PmicLevel = 0;  // the held power key, one bit per Nav role
  uint32_t m_Samples = 0;
  bool m_Configured = false;
  TrackballSteps m_Trackball;
  PmicKeySteps m_PmicKey;
};

/**
 * Bring the board's peripheral gates up, after the platform ran the PMIC plan.
 *
 * The T-Deck needs its peripheral gate, then its idle chip selects high and a
 * settle before the panel's first command. The T-Watch Ultra needs the XL9555
 * output that enables the panel supply; its AXP2101 rails are the row's plan,
 * which the platform runs first. When `panelRailReady` is false, returns false
 * before enabling the panel supply or driving any select, so a failed panel
 * rail step leaves the panel unpowered. Returns false when a device the board
 * needs did not answer; the caller keeps the panel off rather than drawing
 * into a dark screen.
 */
bool powerOn(bool panelRailReady);

}  // namespace LilyGo
}  // namespace Furble

#endif
