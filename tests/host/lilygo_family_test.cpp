// Pins the LilyGO family facts, the keyboard decoder and the trackball step
// decoder, and checks every facts pin against the PSRAM mode of its image.
//
// The facts are wiring: a wrong pin here is a port that drives another chip's
// bus. Every value is from a LilyGO document, with the URL and retrieval date
// in plans/387-lilygo-family-port.md, and the test states them from the vendor,
// never from the table it is checking. The decoders are the keyboard protocol,
// which the vendor's keyboard firmware source defines: one character per press,
// 0x0D for Enter, 0x08 for Backspace and 0x00 for nothing.

#include <cstring>
#include <iostream>
#include <string>

#include "FurbleLilyGo.h"

using Furble::LilyGo::BoardId;
using Furble::LilyGo::Nav;
using Furble::LilyGo::PanelKind;

namespace {

int g_Failures = 0;

void check(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

void checkTdeck(void) {
  const auto &f = Furble::LilyGo::factsFor(BoardId::TDECK);
  const std::string n = "T-Deck";
  check(f.id == BoardId::TDECK, n + " row id");
  check(std::strcmp(f.name, "T-Deck") == 0, n + " name");

  // LilyGoLib docs/hardware/lilygo-t-deck.md, "Pin Map": the display, MicroSD
  // and LoRa share SPI MOSI 41, MISO 38, SCK 40, driven on SPI2_HOST, which
  // is 1 in ESP-IDF's spi_host_device_t.
  check(f.spi.sck == 40 && f.spi.miso == 38 && f.spi.mosi == 41, n + " shared SPI pins");
  check(f.qspi.sck == -1 && f.qspi.io0 == -1 && f.qspi.io1 == -1 && f.qspi.io2 == -1
            && f.qspi.io3 == -1,
        n + " no quad-SPI panel bus");
  check(f.spi.host == 1, n + " SPI2_HOST");
  check(f.spi.frequency == 40000000, n + " 40 MHz panel clock");

  // Display CS 12, DC 11, no reset pin, backlight 42; 2.8 inch ST7789 driven as
  // 320x240 landscape.
  check(f.panel.kind == PanelKind::ST7789_SPI, n + " ST7789 over SPI");
  check(f.panel.cs == 12 && f.panel.dc == 11 && f.panel.rst == -1 && f.panel.backlight == 42,
        n + " panel control pins");
  check(f.panel.width == 240 && f.panel.height == 320, n + " native 240x320");
  check(drivenWidth(f.panel) == 320 && drivenHeight(f.panel) == 240,
        n + " driven as 320x240 landscape");
  check(f.panel.offsetX == 0 && f.panel.offsetY == 0, n + " no address-window offset");
  check(f.panel.rotation == 1, n + " rotation 1 is the landscape one");
  check(f.panel.invert, n + " IPS panel is inverted");

  // I2C SDA 18, SCL 8; keyboard controller at 0x55 (Keyboard_ESP32C3.ino
  // I2C_DEV_ADDR); no PMIC and no IO expander on this board.
  check(f.i2c.sda == 18 && f.i2c.scl == 8, n + " I2C pins");
  check(f.i2c.keyboardAddress == 0x55, n + " keyboard controller address");
  check(f.i2c.pmicAddress == 0 && f.i2c.expanderAddress == 0, n + " no PMIC or expander");

  // Trackball right 2, up 3, left 1, down 15, click 0; no side button.
  check(f.input.trackballRight == 2 && f.input.trackballUp == 3, n + " trackball right/up");
  check(f.input.trackballLeft == 1 && f.input.trackballDown == 15, n + " trackball left/down");
  check(f.input.trackballClick == 0, n + " trackball center shares GPIO0");
  check(f.input.sideButton == -1, n + " has no side button");

  // MAX98357A: BCLK 7, WS 5, data out 6.
  check(f.speaker.bck == 7 && f.speaker.ws == 5 && f.speaker.dataOut == 6, n + " I2S speaker pins");

  // GPIO10 gates the peripherals and GPIO4 is the battery divider.
  check(f.peripheralPower == 10, n + " peripheral power gate");
  check(f.batteryAdc == 4, n + " battery ADC pin");

  // T-Deck utilities.h BOARD_SDCARD_CS 39 and RADIO_CS_PIN 9, both driven high
  // in UnitTest.ino setup(); the panel's CS 12 is M5GFX's own.
  check(f.idleHigh[0] == 39 && f.idleHigh[1] == 9 && f.idleHigh[2] == -1,
        n + " holds the SD and LoRa selects high");
}

void checkUltra(void) {
  const auto &f = Furble::LilyGo::factsFor(BoardId::TWATCH_ULTRA);
  const std::string n = "T-Watch Ultra";
  check(f.id == BoardId::TWATCH_ULTRA, n + " row id");
  check(std::strcmp(f.name, "TWatch-U") == 0, n + " name");

  // No SPI panel bus: the card's bus (SCK 35, MISO 33, MOSI 34) is the board
  // row's, checked in board-profile-lilygo-twatch-ultra.
  check(f.spi.sck == -1 && f.spi.miso == -1 && f.spi.mosi == -1, n + " no SPI panel bus");
  // The panel bus is separate: SCK 40, D0 38, D1 39, D2 42, D3 45, from
  // LilyGoLib variants/lilygo_twatch_ultra/pins_arduino.h DISP_*, on SPI3_HOST
  // (2) as LilyGoLib LilyGoDispInterface.cpp SPI_DEV_HOST_ID drives it.
  check(f.qspi.sck == 40 && f.qspi.io0 == 38 && f.qspi.io1 == 39 && f.qspi.io2 == 42
            && f.qspi.io3 == 45,
        n + " panel quad-SPI pins");
  check(f.qspi.host == 2, n + " panel on SPI3_HOST, leaving SPI2_HOST to the card");
  check(f.qspi.frequency == 40000000, n + " 40 MHz panel clock");

  // Panel: CO5300 over QSPI, CS 41, reset 37, no GPIO backlight, native 410x502.
  check(f.panel.kind == PanelKind::CO5300_QSPI, n + " CO5300 over QSPI");
  check(f.panel.cs == 41 && f.panel.rst == 37, n + " panel CS and reset");
  check(f.panel.dc == -1, n + " a QSPI panel has no D/C line");
  check(f.panel.backlight == -1, n + " brightness is a panel command");
  // The controller's own init programs CASET 22..431 and RASET 0..501, so the
  // native panel is 410 wide by 502 tall at a 22 column offset. A 502 wide fact
  // with that offset would ask for CASET 22..523 and put 92 columns of every
  // frame off the panel.
  check(f.panel.width == 410 && f.panel.height == 502, n + " native 410x502");
  check(f.panel.offsetX == 22, n + " the panel window starts at column 22");
  check(f.panel.offsetY == 0, n + " no row offset");
  // CO5300 datasheet V0.01 7.5.29 MADCTL (p. 172) has MY, MX and RGB and no
  // row/column exchange bit, so an odd rotation cannot work: the panel is
  // driven at its native rotation and the UI draws 410x502 portrait.
  check(f.panel.rotation == 0, n + " native rotation: the CO5300 has no MV bit");
  check(drivenWidth(f.panel) == 410 && drivenHeight(f.panel) == 502,
        n + " driven as 410x502 portrait");
  // A full window is CASET 22..431 and RASET 0..501, the init list's own, and
  // every start and span is even, as CASET and RASET require (pp. 159, 161).
  check((f.panel.offsetX % 2) == 0 && (f.panel.width % 2) == 0 && (f.panel.height % 2) == 0,
        n + " the full window is a whole number of pairs");
  check(f.panel.offsetX + f.panel.width - 1 == 431, n + " the last column is 431");
  check(!f.panel.invert, n + " AMOLED is not inverted");

  // I2C SDA 3, SCL 2; AXP2101 at 0x34 and XL9555 at 0x20; no I2C keyboard.
  check(f.i2c.sda == 3 && f.i2c.scl == 2, n + " I2C pins");
  check(f.i2c.pmicAddress == 0x34, n + " AXP2101 address");
  check(f.i2c.expanderAddress == 0x20, n + " XL9555 address");
  check(f.i2c.keyboardAddress == 0, n + " no I2C key matrix");

  // No trackball; BOOT on GPIO0 is the only user switch.
  check(f.input.trackballLeft == -1 && f.input.trackballRight == -1 && f.input.trackballUp == -1
            && f.input.trackballDown == -1 && f.input.trackballClick == -1,
        n + " has no trackball");
  check(f.input.sideButton == 0, n + " side button is BOOT on GPIO0");

  // MAX98357A: BCLK 9, WS 10, data out 11.
  check(f.speaker.bck == 9 && f.speaker.ws == 10 && f.speaker.dataOut == 11,
        n + " I2S speaker pins");

  check(f.peripheralPower == -1, n + " no peripheral gate: the PMIC switches rails");
  check(f.batteryAdc == -1, n + " battery is the AXP2101's");

  // LilyGoLib pins_arduino.h NFC_CS 4, LORA_CS 36, SD_CS 21, the selects
  // LilyGoUltra::initShareSPIPins() drives high.
  check(f.idleHigh[0] == 4 && f.idleHigh[1] == 36 && f.idleHigh[2] == 21,
        n + " holds the NFC, LoRa and SD selects high");
}

// GPIO26 to GPIO32 are the memory SPI lines (ESP-IDF 5.5
// components/soc/esp32s3/include/soc/spi_pins.h MSPI_IOMUX_PIN_NUM_CS1 to
// MSPI_IOMUX_PIN_NUM_MOSI), and an octal PSRAM adds D4 to D7 and DQS on GPIO33 to
// GPIO37 (MSPI_IOMUX_PIN_NUM_D4 to MSPI_IOMUX_PIN_NUM_DQS).
bool memoryPin(int pin, bool octal) {
  return ((pin >= 26) && (pin <= 32)) || (octal && (pin >= 33) && (pin <= 37));
}

void checkPinsAgainstPsram(BoardId id, bool octal, const std::string &n) {
  const auto &f = Furble::LilyGo::factsFor(id);
  const int pins[] = {f.spi.sck,
                      f.spi.miso,
                      f.spi.mosi,
                      f.qspi.sck,
                      f.qspi.io0,
                      f.qspi.io1,
                      f.qspi.io2,
                      f.qspi.io3,
                      f.panel.cs,
                      f.panel.dc,
                      f.panel.rst,
                      f.panel.backlight,
                      f.i2c.sda,
                      f.i2c.scl,
                      f.input.trackballRight,
                      f.input.trackballUp,
                      f.input.trackballLeft,
                      f.input.trackballDown,
                      f.input.trackballClick,
                      f.input.sideButton,
                      f.speaker.bck,
                      f.speaker.ws,
                      f.speaker.dataOut,
                      f.peripheralPower,
                      f.batteryAdc,
                      f.idleHigh[0],
                      f.idleHigh[1],
                      f.idleHigh[2]};
  for (const int pin : pins) {
    check(!memoryPin(pin, octal),
          n + " pin " + std::to_string(pin) + " is a flash or PSRAM line in this image");
  }
}

void checkDecoders(void) {
  // The vendor keyboard firmware sends one character per press, with Shift
  // already applied, and 0x00 when nothing is pending.
  check(Furble::LilyGo::decodeKey(0x0D) == Nav::SELECT, "Enter is the select key");
  check(Furble::LilyGo::decodeKey(0x08) == Nav::LEFT, "Backspace is the back key");
  check(Furble::LilyGo::decodeKey(0x0C) == Nav::LEFT, "Alt+C is the cancel key");
  check(Furble::LilyGo::decodeKey(0x00) == Nav::NONE, "an idle read is not a key");
  check(Furble::LilyGo::decodeKey('a') == Nav::NONE, "a letter has no navigation role");
  check(Furble::LilyGo::decodeKey(0x7F) == Nav::NONE, "an unknown byte has no role");
}

void checkTrackball(void) {
  using Furble::LilyGo::TrackballSteps;
  // The lines are Hall switches that toggle per magnet pole and rest at any
  // level (T-Deck schematic UZ1 to UZ4, AN48841B), so a level is never motion.
  TrackballSteps ball;
  check(ball.sample(true, false, false, false) == Nav::NONE,
        "the first sample only primes: a line resting low is not a press");
  for (int i = 0; i < 50; ++i) {
    check(ball.sample(true, false, false, false) == Nav::NONE,
          "a ball at rest with a line low never repeats a direction");
  }

  // One step per EDGES_PER_STEP edges: low to high, then high to low again.
  check(TrackballSteps::EDGES_PER_STEP == 2, "one step is one magnet period, two edges");
  check(ball.sample(false, false, false, false) == Nav::NONE, "one edge is half a step");
  check(ball.sample(true, false, false, false) == Nav::LEFT, "the second left edge is a step");
  // Up folds into LEFT and down into RIGHT, because the UI's lists are 1-D.
  check(ball.sample(true, false, true, false) == Nav::NONE, "one up edge is half a step");
  check(ball.sample(true, false, false, false) == Nav::LEFT, "up steps as left");
  check(ball.sample(false, false, false, true) == Nav::NONE,
        "a left edge and a down edge in one sample complete neither role");
  check(ball.sample(false, true, false, true) == Nav::RIGHT,
        "the second forward edge steps right, on the right line this time");
  check(ball.sample(false, false, false, true) == Nav::NONE, "half a right step");
  check(ball.sample(false, true, false, true) == Nav::RIGHT, "right steps as right");

  // A diagonal toggling two lines of one role in one sample is a whole step.
  check(ball.sample(false, false, false, false) == Nav::RIGHT,
        "right and down toggling together is one step");

  // A stray edge does not combine with another long after it.
  check(ball.sample(true, false, false, false) == Nav::NONE, "a stray left edge");
  for (uint16_t i = 0; i < TrackballSteps::IDLE_RESET_SAMPLES; ++i) {
    check(ball.sample(true, false, false, false) == Nav::NONE, "quiet samples report nothing");
  }
  check(ball.sample(false, false, false, false) == Nav::NONE,
        "an edge after the idle reset starts a new count instead of completing a step");
  check(ball.sample(true, false, false, false) == Nav::LEFT, "and the next edge completes it");

  // Reset forgets the levels, so a re-begin cannot turn a resting level into
  // an edge.
  ball.reset();
  check(ball.sample(false, false, false, false) == Nav::NONE, "a reset primes again");
  check(ball.sample(false, false, false, false) == Nav::NONE, "no change is no motion");
}

void checkButtonLatch(void) {
  auto &buttons = Furble::LilyGo::Buttons::getInstance();
  buttons.begin();
  buttons.sample();
  check(!buttons.anyPressed(), "an idle sample has no press");

  // A key event is queued, not latched for one sample: the driver samples every
  // 5 ms and LVGL reads the input devices every 33 ms, so a press has to survive
  // several samples before it is read or it is lost.
  buttons.injectKey(0x0D);
  for (int i = 0; i < 5; ++i) {
    buttons.sample();
    check(buttons.anyPressed(), "a queued key survives a sample");
  }
  check(buttons.pressed(Nav::SELECT), "a keyboard Enter reads as select");
  check(!buttons.pressed(Nav::LEFT) && !buttons.pressed(Nav::RIGHT),
        "the Enter only reports the select role");
  check(!buttons.pressed(Nav::SELECT), "the read after the press is the release");
  check(!buttons.anyPressed(), "a consumed key is not held");

  buttons.injectKey(0x08);
  buttons.sample();
  check(buttons.pressed(Nav::LEFT), "a keyboard Backspace reads as left");
  check(!buttons.pressed(Nav::LEFT), "and releases on the next read");

  buttons.injectKey(0x7A);
  buttons.sample();
  check(!buttons.anyPressed(), "a character with no navigation role is dropped");

  buttons.injectNav(Nav::RIGHT);
  buttons.sample();
  check(buttons.pressed(Nav::RIGHT), "an injected right reads as right");
  check(!buttons.pressed(Nav::RIGHT), "an injected event releases on the next read");

  // A held role is a level: it reads pressed for as long as the simulator holds
  // it, which is what a scenario needs to reach the long-press handler.
  buttons.injectHold(Nav::LEFT, true);
  for (int i = 0; i < 3; ++i) {
    buttons.sample();
    check(buttons.pressed(Nav::LEFT), "a held role stays pressed across reads");
  }
  buttons.injectHold(Nav::LEFT, false);
  check(!buttons.pressed(Nav::LEFT), "a released hold reads released");
  check(!buttons.anyPressed(), "nothing is left pressed");

  // Trackball steps are counted, not merged: three steps inside one LVGL read
  // period come out as three press and release pairs, one step per press.
  using Furble::LilyGo::Buttons;
  for (int i = 0; i < 3; ++i) {
    buttons.injectStep(Nav::RIGHT);
  }
  int presses = 0;
  for (int read = 0; read < 12; ++read) {
    presses += buttons.pressed(Nav::RIGHT) ? 1 : 0;
  }
  check(presses == 3, "three queued steps are three presses");
  check(!buttons.anyPressed(), "the queue drains to nothing");

  // The queue is capped, so the focus stops soon after the ball does.
  for (int i = 0; i < 10; ++i) {
    buttons.injectStep(Nav::LEFT);
  }
  presses = 0;
  for (int read = 0; read < 40; ++read) {
    presses += buttons.pressed(Nav::LEFT) ? 1 : 0;
  }
  check(presses == Buttons::MAX_QUEUED_STEPS, "a long roll is capped at the queue size");

  // A step the other way drops the opposite queue: the hand reversed.
  buttons.injectStep(Nav::LEFT);
  buttons.injectStep(Nav::LEFT);
  buttons.injectStep(Nav::RIGHT);
  check(!buttons.pressed(Nav::LEFT), "a reversal drops the queued left steps");
  check(buttons.pressed(Nav::RIGHT), "and the new direction steps");
  check(!buttons.pressed(Nav::RIGHT), "once, then releases");
  check(!buttons.anyPressed(), "nothing is left queued");

  // SELECT is never a step, and begin() forgets queued steps.
  buttons.injectStep(Nav::SELECT);
  check(!buttons.anyPressed(), "select is not a trackball step");
  buttons.injectStep(Nav::RIGHT);
  buttons.begin();
  check(!buttons.anyPressed(), "begin() clears queued steps");
}

}  // namespace

int main() {
  checkTdeck();
  checkUltra();
  // The PSRAM mode each image's committed sdkconfig selects, read by CMake.
  checkPinsAgainstPsram(BoardId::TDECK, FURBLE_TEST_TDECK_PSRAM_OCTAL != 0, "T-Deck");
  checkPinsAgainstPsram(BoardId::TWATCH_ULTRA, FURBLE_TEST_ULTRA_PSRAM_OCTAL != 0, "T-Watch Ultra");
  check(FURBLE_TEST_TDECK_PSRAM_OCTAL == 1,
        "the T-Deck's WROOM-1 N16R8 has octal PSRAM (WROOM-1 datasheet v1.8 ordering table)");
  check(FURBLE_TEST_ULTRA_PSRAM_OCTAL == 0,
        "the T-Watch Ultra's APS6404L is quad PSRAM (schematic V1.0 p. 2)");
  checkDecoders();
  checkTrackball();
  checkButtonLatch();

  if (g_Failures == 0) {
    std::cout << "lilygo-family: PASS\n";
    return 0;
  }
  return 1;
}
