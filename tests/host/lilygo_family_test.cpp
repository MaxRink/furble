// Pins the LilyGO family facts, the AXP2101 rail plans, the keyboard decoder,
// the trackball and power key step decoders, and checks every facts pin against
// the PSRAM mode of its image.
//
// The facts are wiring: a wrong pin here is a port that drives another chip's
// bus. Every value is from a LilyGO document, with the URL and retrieval date
// in plans/387-lilygo-family-port.md, plans/390-tbeam-supreme-port.md and
// plans/394-lilygo-hal.md, and the test states them from the vendor, never from
// the table it is checking. The decoders are the keyboard protocol, which the
// vendor's keyboard firmware source defines: one character per press, 0x0D for
// Enter, 0x08 for Backspace and 0x00 for nothing.
//
// The same source builds once per LilyGO image (lilygo-family,
// lilygo-family-twatch-ultra, lilygo-family-tbeam), because facts() and the
// power key role answer from the build macro.

#include <cstring>
#include <iostream>
#include <string>

#include "FurbleBoardCaps.h"
#include "FurbleLilyGo.h"

using Furble::AxpPower::Plan;
using Furble::AxpPower::RailStep;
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
  check(f.i2c.bus.sda == 18 && f.i2c.bus.scl == 8 && f.i2c.bus.port == 0, n + " I2C pins");
  check(f.i2c.keyboardAddress == 0x55, n + " keyboard controller address");
  check(f.i2c.expanderAddress == 0 && f.i2c.expanderPanelPin == -1, n + " no IO expander");
  check(f.pmic.address == 0 && f.pmic.plan == nullptr, n + " no PMIC");

  // Trackball right 2, up 3, left 1, down 15, click 0; no side button.
  check(f.input.trackballRight == 2 && f.input.trackballUp == 3, n + " trackball right/up");
  check(f.input.trackballLeft == 1 && f.input.trackballDown == 15, n + " trackball left/down");
  check(f.input.trackballClick == 0, n + " trackball center shares GPIO0");
  check(f.input.sideButton == -1 && f.input.sideButtonRole == Nav::NONE, n + " has no side button");
  check(f.input.pmicKeyRole == Nav::NONE, n + " has no PMIC power key");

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

  // I2C SDA 3, SCL 2; AXP2101 at 0x34 and XL9555 at 0x20 (V1.0 schematic p. 3
  // "I2C Address:0x20"), pin 7 the panel supply (LilyGoLib EXPANDS_DISP_EN); no
  // I2C keyboard. The PMIC is on the same bus.
  check(f.i2c.bus.sda == 3 && f.i2c.bus.scl == 2 && f.i2c.bus.port == 0, n + " I2C pins");
  check(f.i2c.expanderAddress == 0x20 && f.i2c.expanderPanelPin == 7, n + " XL9555 address");
  check(f.i2c.keyboardAddress == 0, n + " no I2C key matrix");
  check(f.pmic.bus.sda == 3 && f.pmic.bus.scl == 2 && f.pmic.bus.port == 0,
        n + " the AXP2101 shares the board bus");
  check(f.pmic.address == 0x34 && f.pmic.plan != nullptr, n + " AXP2101 at 0x34 with a plan");

  // No trackball. BOOT on GPIO0 is SELECT and the power key is LEFT, so the
  // watch can move focus and the long press on LEFT is back.
  check(f.input.trackballLeft == -1 && f.input.trackballRight == -1 && f.input.trackballUp == -1
            && f.input.trackballDown == -1 && f.input.trackballClick == -1,
        n + " has no trackball");
  check(f.input.sideButton == 0 && f.input.sideButtonRole == Nav::SELECT,
        n + " side button is BOOT on GPIO0, the select role");
  check(f.input.pmicKeyRole == Nav::LEFT, n + " the AXP2101 power key is the left role");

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

void checkTbeam(void) {
  const auto &f = Furble::LilyGo::factsFor(BoardId::TBEAM_SUPREME);
  const std::string n = "T-Beam Supreme";
  check(f.id == BoardId::TBEAM_SUPREME, n + " row id");
  check(std::strcmp(f.name, "T-Beam S") == 0, n + " name");
  check(f.spi.sck == -1 && f.qspi.sck == -1, n + " no SPI or quad-SPI panel bus");

  // SH1106 128x64 with a 2 column offset: U8g2 u8x8_sh1106_128x64_noname
  // default_x_offset 2 and ThingPulse SH1106Wire.h lower column 0x02.
  check(f.panel.kind == PanelKind::SH1106_I2C, n + " SH1106 over I2C");
  check(f.panel.cs == -1 && f.panel.dc == -1 && f.panel.rst == -1 && f.panel.backlight == -1,
        n + " an I2C OLED has no select, D/C, reset or backlight line");
  check(f.panel.width == 128 && f.panel.height == 64 && f.panel.rotation == 0,
        n + " 128x64 at rotation 0");
  check(f.panel.offsetX == 2 && f.panel.offsetY == 0, n + " columns 2 to 129 of the SH1106 RAM");

  // LilyGo-LoRa-Series examples/Factory/utilities.h T_BEAM_S3_SUPREME: the OLED
  // on I2C_SDA 17 / I2C_SCL 18, the PMIC on I2C1_SDA 42 / I2C1_SCL 41.
  check(f.i2c.bus.sda == 17 && f.i2c.bus.scl == 18 && f.i2c.bus.port == 0, n + " OLED bus 0");
  check(f.i2c.keyboardAddress == 0 && f.i2c.expanderAddress == 0, n + " no keyboard or expander");
  check(f.pmic.bus.sda == 42 && f.pmic.bus.scl == 41 && f.pmic.bus.port == 1,
        n + " AXP2101 on bus 1");
  check(f.pmic.address == 0x34 && f.pmic.plan != nullptr, n + " AXP2101 at 0x34 with a plan");
  check(f.pmic.bus.port != f.i2c.bus.port,
        n + " the PMIC bus is not the OLED's, which M5GFX drives through lgfx::i2c");

  // BOOT_PIN 0 is LEFT and the power key SELECT, the plan 390 mapping.
  check(f.input.sideButton == 0 && f.input.sideButtonRole == Nav::LEFT, n + " BOOT is left");
  check(f.input.pmicKeyRole == Nav::SELECT, n + " the power key is select");
  check(f.input.trackballClick == -1, n + " has no trackball");
  check(f.speaker.dataOut == -1, n + " has no speaker");
  check(f.peripheralPower == -1 && f.batteryAdc == -1, n + " no gate, no divider");
}

bool sameStep(const RailStep &s,
              Furble::AxpPower::Rail rail,
              uint16_t mv,
              bool on,
              bool cold,
              uint16_t settle) {
  return (s.rail == rail) && (s.millivolts == mv) && (s.on == on) && (s.coldBootOnly == cold)
         && (s.settleMs == settle);
}

// The rail plans, stated from the vendor bring-up code at the pinned commits in
// plans/394 rather than from the table under test.
void checkPlans(void) {
  using Furble::AxpPower::Rail;
  using Furble::HAL::AXP2101;

  // T-Watch Ultra, LilyGoLib 1189726f src/LilyGoWatchUltra.cpp initPMU().
  {
    const Plan &p = *Furble::LilyGo::factsFor(BoardId::TWATCH_ULTRA).pmic.plan;
    const std::string n = "T-Watch Ultra plan";
    const RailStep *s = p.steps;
    check(p.count == 9, n + " nine steps");
    check(sameStep(s[0], Rail::ALDO1, 3300, true, false, 0), n + " ALDO1 3.3 V microSD first");
    check(sameStep(s[1], Rail::ALDO2, 3300, true, false, 0), n + " ALDO2 3.3 V panel");
    check(sameStep(s[2], Rail::BLDO1, 3300, true, false, 0), n + " BLDO1 3.3 V GNSS");
    check(sameStep(s[3], Rail::BLDO2, 3300, true, false, 0), n + " BLDO2 3.3 V speaker");
    check(sameStep(s[4], Rail::DCDC2, 0, false, false, 0)
              && sameStep(s[5], Rail::DCDC3, 0, false, false, 0)
              && sameStep(s[6], Rail::DCDC4, 0, false, false, 0)
              && sameStep(s[7], Rail::DCDC5, 0, false, false, 0)
              && sameStep(s[8], Rail::CPUSLDO, 0, false, false, 0),
          n + " DCDC2 to DCDC5 and CPUSLDO off, the vendor's unused channels");
    check(p.protectedRails == AXP2101::railBit(Rail::DCDC1), n + " DCDC1 feeds the SoC");
    // DEVICE_CHARGE_CURRENT_RECOMMEND 512 mA, at or below half the 1100 mAh
    // cell; the AXP2101's 100 mA step at or below it is 500 mA.
    check(p.chargeCurrentMa == 500, n + " 500 mA charge current");
    check(p.ts == Furble::AxpPower::TsPin::MEASURE,
          n + " measures TS: the vendor enables its NTC (enableModule(TS_MEASURE))");
    // setChargeVoltage(4288) is no REG 64 step, so the vendor's call writes
    // nothing and the cell charges at the 4.2 V POR value; the cell is 3.7 V
    // nominal ("1100mA (4.07 Wh)").
    check(p.chargeMillivolts == 4200, n + " 4.2 V charge target");
    check(p.panelStep == 1 && p.steps[1].rail == Rail::ALDO2 && p.steps[1].on,
          n + " the panel gate is the ALDO2 on step");
    check(p.backupCharge && p.backupMillivolts == 3300,
          n + " charges the RTC button cell at 3.3 V as the vendor does");
    check(!p.hasGpsRail, n + " does not cut the GNSS rail yet");
  }

  // T-Beam Supreme, LilyGo-LoRa-Series 5f537f17 examples/Factory/LoRaBoards.cpp
  // beginPower(), T_BEAM_S3_SUPREME, with the ALDO3 and DCDC3/4/5 deviations.
  {
    const Plan &p = *Furble::LilyGo::factsFor(BoardId::TBEAM_SUPREME).pmic.plan;
    const std::string n = "T-Beam plan";
    const RailStep *s = p.steps;
    check(p.count == 15, n + " fifteen steps");
    check(sameStep(s[0], Rail::ALDO4, 3300, true, false, 0), n + " ALDO4 3.3 V GNSS first");
    check(sameStep(s[1], Rail::ALDO3, 0, false, false, 0), n + " ALDO3 (SX1262) left off");
    check(sameStep(s[2], Rail::ALDO1, 0, false, true, 0)
              && sameStep(s[3], Rail::ALDO2, 0, false, true, 0)
              && sameStep(s[4], Rail::BLDO1, 0, false, true, 250),
          n + " the cold-boot bus reset cuts ALDO1, ALDO2, BLDO1 and waits 250 ms");
    check(sameStep(s[5], Rail::ALDO1, 3300, true, false, 0)
              && sameStep(s[6], Rail::ALDO2, 3300, true, false, 0)
              && sameStep(s[7], Rail::BLDO1, 3300, true, false, 0)
              && sameStep(s[8], Rail::BLDO2, 3300, true, false, 0),
          n + " then ALDO1, ALDO2, BLDO1 and BLDO2 at 3.3 V");
    for (uint8_t i = 9; i < p.count; ++i) {
      check(!s[i].on && !s[i].coldBootOnly, n + " step " + std::to_string(i) + " is an off step");
    }
    check(s[9].rail == Rail::DCDC3 && s[10].rail == Rail::DCDC4 && s[11].rail == Rail::DCDC5
              && s[12].rail == Rail::DCDC2 && s[13].rail == Rail::DLDO1
              && s[14].rail == Rail::DLDO2,
          n + " M.2 DCDC3/4/5 off (deviation), DCDC2, DLDO1 and DLDO2 off");
    check(p.protectedRails == AXP2101::railBit(Rail::DCDC1), n + " DCDC1 feeds the SoC");
    check(p.chargeCurrentMa == 500, n + " XPOWERS_AXP2101_CHG_CUR_500MA");
    // PMU->init() runs XPowersLib initImpl() disableTSPinMeasure(); Meshtastic
    // Power.cpp says the T-Beam S3 charges abnormally with TS enabled.
    check(p.ts == Furble::AxpPower::TsPin::DETACH, n + " detaches TS, no thermistor fitted");
    check(p.chargeMillivolts == 4200, n + " XPOWERS_AXP2101_CHG_VOL_4V2");
    check(p.panelStep == 5 && p.steps[5].rail == Rail::ALDO1 && p.steps[5].on,
          n + " the panel gate is the ALDO1 on step after the bus reset");
    check(!p.backupCharge, n + " VBACKUP off, no cell fitted");
    check(p.hasGpsRail && p.gpsRail == Rail::ALDO4, n + " ALDO4 is the GPS rail");
  }

  // No plan may switch off a protected rail: the driver refuses, so the step
  // would fail on every boot.
  for (const BoardId id : {BoardId::TWATCH_ULTRA, BoardId::TBEAM_SUPREME}) {
    const Plan &p = *Furble::LilyGo::factsFor(id).pmic.plan;
    check(p.count <= Furble::AxpPower::MAX_STEPS, "a plan fits the failed-step mask");
    for (uint8_t i = 0; i < p.count; ++i) {
      check(p.steps[i].on || ((p.protectedRails & AXP2101::railBit(p.steps[i].rail)) == 0),
            "no plan step cuts a protected rail");
    }
  }
}

void checkPmicKey(void) {
  using Furble::LilyGo::PmicKeySteps;
  PmicKeySteps key;
  // sample(falling, rising, shortPress, longPress).
  auto step = key.sample(false, false, false, false);
  check(!step.held && !step.tap, "an empty poll is no press");
  step = key.sample(true, false, false, false);
  check(step.held && !step.tap, "a falling edge starts a hold");
  step = key.sample(false, false, false, false);
  check(step.held && !step.tap, "a hold lasts across empty polls");
  step = key.sample(false, true, true, false);
  check(!step.held && !step.tap, "a short click's release ends the hold, not a second press");
  step = key.sample(true, true, true, false);
  check(!step.held && step.tap, "a whole click inside one poll is one tap, left released");
  // A bouncing press: both edges in one poll and no completed click. The key
  // ended down, so the hold the UI times its 800 ms back on survives.
  step = key.sample(true, true, false, false);
  check(step.held && !step.tap, "a press that bounced and ended down is held");
  step = key.sample(false, false, false, false);
  check(step.held, "and stays held across quiet polls");
  step = key.sample(true, true, false, false);
  check(!step.held && !step.tap, "a release that bounced and ended up lets go");
  // The long press latch means the PMIC still sees the key down.
  step = key.sample(false, false, false, true);
  check(step.held && !step.tap, "the long press latch restores a hold the edges lost");
  step = key.sample(false, true, false, true);
  check(!step.held, "a long press latch with its release is a release");
  // A late short latch after its release has been seen is not a new tap.
  step = key.sample(false, false, true, false);
  check(!step.held && !step.tap, "a short latch with no falling edge never taps");
  key.reset();
  step = key.sample(false, true, false, false);
  check(!step.held && !step.tap,
        "after a reset a lone release (the boot press let go) reports nothing");

  // Through Buttons, on the role this image's row names.
  auto &buttons = Furble::LilyGo::Buttons::getInstance();
  buttons.reset();
  buttons.begin();
  const Nav role = Furble::LilyGo::facts().input.pmicKeyRole;
  buttons.pmicKey(true, true, true, false);
  if (role == Nav::NONE) {
    check(!buttons.anyPressed(), "a row with no power key role ignores the key");
    return;
  }
  check(buttons.pressed(role), "a tap reads as the row's role");
  check(!buttons.pressed(role), "and releases on the next read");
  buttons.pmicKey(true, true, false, false);
  for (int i = 0; i < 3; ++i) {
    buttons.pmicKey(false, false, false, false);
    check(buttons.pressed(role), "a bounced press stays pressed, so the UI can time a long press");
  }
  buttons.pmicKey(false, true, false, false);
  check(!buttons.pressed(role), "the release ends the hold");
  check(!buttons.anyPressed(), "nothing is left pressed");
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
                      f.i2c.bus.sda,
                      f.i2c.bus.scl,
                      f.pmic.bus.sda,
                      f.pmic.bus.scl,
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
  buttons.reset();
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

  // SELECT is never a step.
  buttons.injectStep(Nav::SELECT);
  check(!buttons.anyPressed(), "select is not a trackball step");

  // The first begin() after reset configures and clears queued state.
  buttons.injectStep(Nav::RIGHT);
  buttons.injectHold(Nav::LEFT, true);
  buttons.injectNav(Nav::SELECT);
  buttons.reset();
  buttons.begin();
  check(!buttons.anyPressed(), "the first begin() after reset clears queued and held state");

  // A retried begin() is a keyboard probe, not a state reset: events sampled
  // while the UI retries must survive for LVGL to read.
  buttons.injectStep(Nav::RIGHT);
  buttons.begin();
  check(buttons.pressed(Nav::RIGHT), "a retried begin() keeps a queued trackball step");
  check(!buttons.pressed(Nav::RIGHT), "and the step releases once");

  buttons.injectKey(0x0D);
  buttons.begin();
  check(buttons.pressed(Nav::SELECT), "a retried begin() keeps a queued key");
  check(!buttons.pressed(Nav::SELECT), "and the key releases once");

  buttons.injectHold(Nav::LEFT, true);
  buttons.begin();
  check(buttons.pressed(Nav::LEFT), "a retried begin() keeps a held role");
  buttons.injectHold(Nav::LEFT, false);
  check(!buttons.pressed(Nav::LEFT), "and releasing the hold reads released");

  buttons.pmicKey(true, true, true, false);
  buttons.begin();
  check(Furble::LilyGo::facts().input.pmicKeyRole == Nav::NONE
            || buttons.pressed(Furble::LilyGo::facts().input.pmicKeyRole),
        "a retried begin() keeps a queued power-key tap");
}

}  // namespace

int main() {
  check(Furble::LilyGo::facts().id == static_cast<BoardId>(FURBLE_LILYGO_ROW),
        "facts() answers the row the build names");
  checkTdeck();
  checkUltra();
  checkTbeam();
  checkPlans();
  // The PSRAM mode each image's committed sdkconfig selects, read by CMake.
  checkPinsAgainstPsram(BoardId::TDECK, FURBLE_TEST_TDECK_PSRAM_OCTAL != 0, "T-Deck");
  checkPinsAgainstPsram(BoardId::TWATCH_ULTRA, FURBLE_TEST_ULTRA_PSRAM_OCTAL != 0, "T-Watch Ultra");
  checkPinsAgainstPsram(BoardId::TBEAM_SUPREME, FURBLE_TEST_TBEAM_PSRAM_OCTAL != 0, "T-Beam");
  check(FURBLE_TEST_TDECK_PSRAM_OCTAL == 1,
        "the T-Deck's WROOM-1 N16R8 has octal PSRAM (WROOM-1 datasheet v1.8 ordering table)");
  check(FURBLE_TEST_ULTRA_PSRAM_OCTAL == 0,
        "the T-Watch Ultra's APS6404L is quad PSRAM (schematic V1.0 p. 2)");
  checkDecoders();
  checkTrackball();
  checkButtonLatch();
  checkPmicKey();

  if (g_Failures == 0) {
    std::cout << "lilygo-family: PASS\n";
    return 0;
  }
  return 1;
}
