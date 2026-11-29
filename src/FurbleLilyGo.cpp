#include "FurbleLilyGo.h"

#include "FurbleBoardCaps.h"

/*
 * The LilyGO family table.
 *
 * Every row is a read of a LilyGO document, never a copy from a similar board.
 * plans/387-lilygo-family-port.md, plans/390-tbeam-supreme-port.md and
 * plans/394-lilygo-hal.md carry the URL, the pinned commit and the retrieval
 * date for each column and list the facts the vendor does not settle, which are
 * marked UNVERIFIED there rather than filled in here. Two products of the
 * family are deliberately absent: the T-LoRa Pager and the T4-S3 whose panels
 * M5GFX 0.2.27 cannot drive, and the T-Display S3 and T4-S3, which are bare
 * boards with no cell. An absent row is cheaper than a guessed one.
 *
 * SPI host numbers are ESP-IDF `spi_host_device_t` values: SPI2_HOST is 1 and
 * SPI3_HOST is 2, the ESP32-S3's two general purpose hosts. SPI0 and SPI1 are
 * the flash and PSRAM buses and are not available to a driver.
 *
 * No pin here may sit on GPIO26 to GPIO32, the memory SPI lines of the flash
 * and a quad PSRAM, and an image whose sdkconfig selects octal PSRAM must keep
 * GPIO33 to GPIO37 free too, its D4 to D7 and DQS lines (ESP-IDF 5.5
 * components/soc/esp32s3/include/soc/spi_pins.h MSPI_IOMUX_PIN_NUM_CS1 to
 * MSPI_IOMUX_PIN_NUM_DQS; ESP32-S3-WROOM-1 datasheet v1.8 Table 3-1 note b,
 * p. 12, for GPIO35 to GPIO37 on an octal module).
 * tests/host/lilygo_family_test.cpp and board_profile_test.cpp check every
 * facts and row pin against the committed sdkconfig of each image.
 */
namespace Furble {
namespace LilyGo {
namespace {

using AxpPower::RailStep;
using Rail = AxpPower::Rail;

// The AXP2101 7-bit address on every board here (AXP2101::ADDRESS).
constexpr uint8_t AXP2101_ADDRESS = HAL::AXP2101::ADDRESS;
// DCDC1 feeds the ESP32-S3 on both AXP2101 boards (LilyGoLib Ultra power table
// "DC1 3.3V ESP32-S3"; LilyGo-LoRa-Series LoRaBoards.cpp
// setProtectedChannel(XPOWERS_DCDC1)), so no step and no runtime switch may cut
// it.
constexpr uint16_t SOC_RAIL = HAL::AXP2101::railBit(Rail::DCDC1);

// LilyGO T-Deck and T-Deck Plus (same mainboard GPIO map):
// - LilyGoLib docs/hardware/lilygo-t-deck.md, "Pin Map", "I2C Device
//   Addresses", "Power Notes" and "Electrical Specifications".
// - LilyGO T-Deck wiki page, "Pin Mapping" and "Product Parameters".
// - Xinyuan-LilyGO/T-Deck examples/UnitTest/utilities.h (BOARD_* pins) and
//   examples/Keyboard_ESP32C3/Keyboard_ESP32C3.ino (keyboard protocol).
// The Plus difference is the GNSS, which takes the Grove UART pins 43 and 44;
// the base board leaves them on the Grove connector.
constexpr Facts TDECK_FACTS = {
    BoardId::TDECK,
    "T-Deck",
    // Display, MicroSD and the optional SX1262 share this one bus, on SPI2_HOST.
    {40, 38, 41, 1, 40000000},
    // No quad-SPI bus: the display is an ordinary SPI panel.
    {-1, -1, -1, -1, -1, 0, 0},
    // ST7789, 2.8 inch, native 240x320 at rotation 0, driven at rotation 1 so
    // the UI draws 320x240. No reset line: the panel resets with the peripheral
    // rail.
    {PanelKind::ST7789_SPI, 12, 11, -1, 42, 240, 320, 0, 0, 1, true},
    // Touch, keyboard and the ES7210 microphone codec share this bus. No
    // expander.
    {{18, 8, 0}, 0x55, 0, -1},
    // No PMIC: the battery is a 2:1 divider and the switch is mechanical.
    {{-1, -1, 0}, 0, nullptr},
    // Trackball: four Hall-switch direction lines (decoded from their edges,
    // see TrackballSteps) and a center switch to ground that is also the
    // ESP32-S3 BOOT strapping pin, which is the SELECT role.
    {2, 3, 1, 15, 0, -1, Nav::NONE, Nav::NONE},
    // MAX98357A: BCLK 7, WS 5, data out 6 (LilyGoLib I2S_SCK/WS/SDOUT).
    {7, 5, 6, 1},
    10, // GPIO10 gates the peripherals and must be high on battery power
    4, // battery voltage through a 2:1 divider
    // SD CS 39 and LoRa CS 9 share the panel's bus; the panel's CS 12 belongs
    // to M5GFX (T-Deck examples/UnitTest/utilities.h BOARD_SDCARD_CS and
    // RADIO_CS_PIN, driven high in UnitTest.ino setup()).
    {39, 9, -1},
};

// The T-Watch Ultra's AXP2101 plan. LilyGoLib at
// 1189726f8bd76e436ded757ac4e6136889c98740, src/LilyGoWatchUltra.cpp
// LilyGoUltra::initPMU(): ALDO1 3300 mV SD card, ALDO2 3300 mV display, BLDO1
// 3300 mV GPS, BLDO2 3300 mV speaker, in that order, then DCDC2 to DCDC5 and
// CPUSLDO off as unused (the power table above initPMU() marks DC2 to DC5 and
// CPUSLDO "Unused"). The vendor also powers ALDO3 (radio), ALDO4 (1.8 V
// sensors) and DLDO1 (NFC); furble drives none of those parts, so it leaves
// their rails as the eFuse sets them, as it did before this plan.
constexpr RailStep ULTRA_RAILS[] = {
    {Rail::ALDO1,   3300, true,  false, 0}, // microSD
    {Rail::ALDO2,   3300, true,  false, 0}, // CO5300 panel
    {Rail::BLDO1,   3300, true,  false, 0}, // MIA-M10Q GNSS
    {Rail::BLDO2,   3300, true,  false, 0}, // MAX98357A speaker
    {Rail::DCDC2,   0,    false, false, 0},
    {Rail::DCDC3,   0,    false, false, 0},
    {Rail::DCDC4,   0,    false, false, 0},
    {Rail::DCDC5,   0,    false, false, 0},
    {Rail::CPUSLDO, 0,    false, false, 0},
};

// Charger and TS for the Ultra, same file and commit:
// - setFastChargeCurrent(DEVICE_CHARGE_CURRENT_RECOMMEND), which
//   src/LilyGoWatchUltra.h defines as 512 mA, under the comment "the charging
//   current should not be greater than half of the battery capacity". The cell
//   is 1100 mAh, so half is 550 mA; the AXP2101 has 100 mA steps above 200 mA
//   (REG 62, AXP2101::setChargeCurrent()), so 500 mA is the step at or below
//   both the vendor value and the half-capacity rule.
// - enableModule(TS_MEASURE, true) "Enable the battery NTC temperature
//   detection function", and the V1.0 schematic routes a battery connector NTC
//   net to the AXP2101 TS pin, so the TS pin keeps the charger's thermistor
//   input and is not detached. The vendor enables the measurement explicitly,
//   and so does furble: REG 30 bit 1 resets on a PMIC power-on reset only
//   (revision 1.4, 6.13.2.29), and any firmware built on XPowersLib clears it
//   at init (XPowersAXP2101.tpp initImpl() disableTSPinMeasure()), so the bit
//   a previous image left is not known.
// - Charge target 4.2 V. The vendor calls setChargeVoltage(4288), which is not
//   a REG 64 step: SensorLib v0.5.2 (93d109d3) AXP2101Charger::setChargeVoltage()
//   accepts only 5000, 4000, 4100, 4200, 4350 and 4400 and returns false for any
//   other value without writing, so the shipped firmware leaves the POR value,
//   4.2 V. The cell is "1100mA (4.07 Wh)" on the product page, 3.7 V nominal,
//   a standard Li-ion cell, for which 4.2 V is the full charge voltage. furble
//   writes it because REG 64 survives an ESP32 reset.
// - setButtonBatteryChargeVoltage(3300) with BTN_CHARGE enabled: VBACKUP feeds
//   the RTC button cell ("VBACKUP 3.3V RTC Button battery" in the power table),
//   a rechargeable cell the vendor charges.
// - No GPS rail: BLDO1 stays on. Cutting it is a follow-up once the receiver's
//   backup supply on VRTC ("LDO1(VRTC) GPS BackUp") is checked on a device.
// - The panel rail is ALDO2, step 1.
constexpr AxpPower::Plan ULTRA_PLAN = {
    ULTRA_RAILS, sizeof(ULTRA_RAILS) / sizeof(ULTRA_RAILS[0]),
    SOC_RAIL,    500,
    4200,        AxpPower::TsPin::MEASURE,
    true,        3300,
    false,       Rail::BLDO1,
    1,
};

// LilyGO T-Watch Ultra:
// - LilyGoLib docs/hardware/lilygo-t-watch-ultra.md, "Pin Map", "I2C Device
//   Addresses", "Power Management Channels" and "Electrical Specifications".
// - LilyGoLib variants/lilygo_twatch_ultra/pins_arduino.h (DISP_*, TP_*,
//   LORA_*, SD_CS, I2S_*, TX/RX/GPS_PPS, EXPANDS_*).
// - LilyGO T-Watch Ultra schematic V1.0 dated 2025-07-24 (MIA-M10Q, PPS).
constexpr Facts TWATCH_ULTRA_FACTS = {
    BoardId::TWATCH_ULTRA,
    "TWatch-U",
    // No SPI panel bus. The microSD card, LoRa and NFC share SCK 35, MISO 33,
    // MOSI 34 on SPI2_HOST; the card's wiring is the board row's
    // (Board::Profile::sd), not this table's.
    {-1, -1, -1, 0, 0},
    // Panel quad-SPI: SCK 40, D0 38, D1 39, D2 42, D3 45 (LilyGoLib
    // pins_arduino.h DISP_SCK/DISP_D0/DISP_D1/DISP_D2/DISP_D3), on SPI3_HOST as
    // the vendor drives it (LilyGoLib LilyGoDispInterface.cpp SPI_DEV_HOST_ID),
    // which leaves SPI2_HOST to the card. 40 MHz is below the vendor's 80 MHz.
    {40, 38, 39, 42, 45, 2, 40000000},
    // CO5300 AMOLED, 2.06 inch, native 410x502 portrait at rotation 0. The
    // controller's own init programs its column window as 22 to 431 (410
    // columns) and its row window as 0 to 501, so the panel is 410 wide with a
    // 22 column offset and 502 tall with none. Rotation 0 is the only one the
    // part supports for this geometry: its MADCTL has no row/column exchange
    // bit (CO5300 datasheet V0.01, 7.5.29, p. 172), and the vendor's own
    // rotation 0 is this 410x502 window at offset 22
    // (LilyGoDispInterface.cpp setRotation()).
    {PanelKind::CO5300_QSPI, 41, -1, 37, -1, 410, 502, 22, 0, 0, false},
    // AXP2101, XL9555, BHI260AP, PCF85063A, DRV2605 and the CST9217 touch
    // controller share this bus. XL9555 at 0x20 (V1.0 schematic "I2C
    // Address:0x20"), pin 7 the panel supply enable (LilyGoLib
    // EXPANDS_DISP_EN).
    {{3, 2, 0}, 0, 0x20, 7},
    // The AXP2101 on the same bus.
    {{3, 2, 0}, AXP2101_ADDRESS, &ULTRA_PLAN},
    // No trackball. BOOT on GPIO0 is SELECT; the AXP2101 power key is LEFT, so
    // a click moves the focus and a hold is the UI's long-press back.
    {-1, -1, -1, -1, -1, 0, Nav::SELECT, Nav::LEFT},
    // MAX98357A: BCLK 9, WS 10, data out 11 (LilyGoLib I2S_BCLK/WCLK/DOUT).
    {9, 10, 11, 1},
    -1, // no peripheral gate: the PMIC rails are switched instead
    -1, // the battery is the AXP2101's, read through the plan's PMIC
    // NFC CS 4, LoRa CS 36 and SD CS 21 share the card's bus (LilyGoLib
    // pins_arduino.h NFC_CS, LORA_CS, SD_CS; LilyGoUltra::initShareSPIPins()).
    {4, 36, 21},
};

// The T-Beam Supreme's AXP2101 plan. LilyGo-LoRa-Series at
// 5f537f1783933eae79723478c80b69d8c1530b99, examples/Factory/LoRaBoards.cpp
// beginPower(), the T_BEAM_S3_SUPREME branch: ALDO4 3300 mV (GPS), ALDO3
// 3300 mV (LoRa), then on a cold boot ALDO1, ALDO2 and BLDO1 off and a 250 ms
// wait "to avoid bus occupation", then ALDO1, ALDO2, BLDO1 and BLDO2 at
// 3300 mV, DCDC3 3300 mV, DCDC4 at its maximum and DCDC5 3300 mV for the M.2
// interface, and DCDC2, DLDO1, DLDO2 and VBACKUP off. Two deviations, recorded
// in plans/390: ALDO3 is off because furble does not drive the SX1262, and
// DCDC3/4/5 are off because nothing on furble's side uses the M.2 socket.
// ALDO1 feeds the OLED, the BME280 with its I2C pull-ups and the magnetometer,
// so outside the cold-boot reset it is never cut (plans/322 verification pass,
// finding 1).
constexpr RailStep TBEAM_RAILS[] = {
    {Rail::ALDO4, 3300, true,  false, 0  }, // GNSS VCC
    {Rail::ALDO3, 0,    false, false, 0  }, // SX1262, deviation: left off
    {Rail::ALDO1, 0,    false, true,  0  }, // cold-boot bus reset
    {Rail::ALDO2, 0,    false, true,  0  },
    {Rail::BLDO1, 0,    false, true,  250},
    {Rail::ALDO1, 3300, true,  false, 0  }, // OLED, BME280, QMC6310
    {Rail::ALDO2, 3300, true,  false, 0  },
    {Rail::BLDO1, 3300, true,  false, 0  }, // microSD
    {Rail::BLDO2, 3300, true,  false, 0  },
    {Rail::DCDC3, 0,    false, false, 0  }, // M.2, deviation: left off
    {Rail::DCDC4, 0,    false, false, 0  },
    {Rail::DCDC5, 0,    false, false, 0  },
    {Rail::DCDC2, 0,    false, false, 0  },
    {Rail::DLDO1, 0,    false, false, 0  },
    {Rail::DLDO2, 0,    false, false, 0  },
};

// Charger and TS for the T-Beam, same file and commit:
// - setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA) (LoRaBoards.cpp:262).
//   The cell is the user's 18650, so the vendor's value is the one to keep.
// - setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2) (LoRaBoards.cpp:265).
//   furble writes it because REG 64 resets on a PMIC power-on reset only.
// - TS detached. beginPower() calls PMU->init() (LoRaBoards.cpp:69), and the
//   XPowersLib that repository pins runs disableTSPinMeasure() in initImpl()
//   (lib/XPowersLib/src/XPowersAXP2101.tpp:3023, "Disable NTC temperature
//   detection by default"). Meshtastic says the same for this board
//   (src/Power.cpp:1325-1327: the T-Beam S3-Core "has no external TS
//   detection, it needs to be disabled, otherwise it will cause abnormal
//   charging"). The vendor clears only REG 30 bit 1; disableTsPin() also sets
//   REG 50 bit 4, the fixed-input mode in which the TS voltage does not gate
//   the charger (AXP2101 revision 1.4, sections 6.7.4.4 and 6.13.2.46).
// - VBACKUP off (disablePowerOutput(XPOWERS_VBACKUP)): no cell is fitted, the
//   GNSS backup is fed from the battery.
// - ALDO4 is the GPS rail, with its own enable bit and no shared net.
// - The panel rail is ALDO1, switched back on at step 5.
constexpr AxpPower::Plan TBEAM_PLAN = {
    TBEAM_RAILS, sizeof(TBEAM_RAILS) / sizeof(TBEAM_RAILS[0]),
    SOC_RAIL,    500,
    4200,        AxpPower::TsPin::DETACH,
    false,       3300,
    true,        Rail::ALDO4,
    5,
};

// LilyGO T-Beam Supreme (ESP32-S3FN8, AXP2101, SH1106, L76K or MAX-M10S):
// - LilyGo-LoRa-Series examples/Factory/utilities.h, T_BEAM_S3_SUPREME:
//   I2C_SDA 17 / I2C_SCL 18 (OLED and sensors), I2C1_SDA 42 / I2C1_SCL 41
//   (PMIC and RTC), PMU_IRQ 40, BUTTON_PIN 0.
// - plans/390-tbeam-supreme-port.md for the panel, the GPS pins and the card.
constexpr Facts TBEAM_SUPREME_FACTS = {
    BoardId::TBEAM_SUPREME,
    "T-Beam S",
    // No SPI panel bus: the card has its own bus, which is the row's.
    {-1, -1, -1, 0, 0},
    {-1, -1, -1, -1, -1, 0, 0},
    // SH1106, 1.3 inch 128x64. The controller has 132 columns of RAM and the
    // module shows columns 2 to 129: U8g2 u8x8_sh1106_128x64_noname_display_info
    // default_x_offset 2 and ThingPulse SH1106Wire.h lower column 0x02, the two
    // drivers the vendor's factory code names (DISPLAY_MODEL,
    // DISPLAY_MODEL_SSD_LIB). The address is strapped and probed (0x3C, 0x3D).
    {PanelKind::SH1106_I2C, -1, -1, -1, -1, 128, 64, 2, 0, 0, false},
    // The OLED bus on port 0. No keyboard, no expander.
    {{17, 18, 0}, 0, 0, -1},
    // The AXP2101 on its own bus, port 1.
    {{42, 41, 1}, AXP2101_ADDRESS, &TBEAM_PLAN},
    // BOOT on GPIO0 (button to ground, external pull-up) is LEFT and the
    // AXP2101 power key is SELECT, the two controls plans/390 maps.
    {-1, -1, -1, -1, -1, 0, Nav::LEFT, Nav::SELECT},
    // No speaker.
    {-1, -1, -1, 0},
    -1, // no peripheral gate
    -1, // the battery is the AXP2101's
    // The QMI8658 select (34) shares the card's bus; the vendor's factory code
    // does not drive it either (plans/390 follow-up), so nothing is held here.
    {-1, -1, -1},
};

}  // namespace

const Facts &factsFor(BoardId id) {
  switch (id) {
    case BoardId::TWATCH_ULTRA:
      return TWATCH_ULTRA_FACTS;
    case BoardId::TBEAM_SUPREME:
      return TBEAM_SUPREME_FACTS;
    case BoardId::TDECK:
      break;
  }
  return TDECK_FACTS;
}

const Facts &facts(void) {
  // The build names the row; FurbleBoardCaps.h is the one place that reads a
  // board macro. A non-LilyGO build has no row and answers the T-Deck's, which
  // no M5 path reads.
#if FURBLE_LILYGO_BOARD
  return factsFor(static_cast<BoardId>(FURBLE_LILYGO_ROW));
#else
  return factsFor(BoardId::TDECK);
#endif
}

Nav decodeKey(uint8_t byte) {
  switch (byte) {
    case 0x0D:  // Enter, firmware key (3,3)
      return Nav::SELECT;
    case 0x08:  // Backspace, firmware key (4,3); the UI's back action
    case 0x0C:  // Alt+C, which the firmware sends as a "cancel" byte
      return Nav::LEFT;
    default:
      break;
  }
  // Every other byte is a character. There is no text entry in the UI, so a
  // character has no navigation role; it is dropped rather than mapped onto a
  // direction the key map does not have.
  return Nav::NONE;
}

Nav TrackballSteps::sample(bool left, bool right, bool up, bool down) {
  constexpr uint8_t LEFT_LINE = 0x01;
  constexpr uint8_t UP_LINE = 0x02;
  constexpr uint8_t RIGHT_LINE = 0x04;
  constexpr uint8_t DOWN_LINE = 0x08;
  const uint8_t lines = static_cast<uint8_t>((left ? LEFT_LINE : 0) | (up ? UP_LINE : 0)
                                             | (right ? RIGHT_LINE : 0) | (down ? DOWN_LINE : 0));
  if (!m_Primed) {
    m_Last = lines;
    m_Primed = true;
    return Nav::NONE;
  }
  const uint8_t changed = lines ^ m_Last;
  m_Last = lines;

  const uint8_t back =
      static_cast<uint8_t>(((changed & LEFT_LINE) != 0) + ((changed & UP_LINE) != 0));
  const uint8_t forward =
      static_cast<uint8_t>(((changed & RIGHT_LINE) != 0) + ((changed & DOWN_LINE) != 0));
  if ((back == 0) && (forward == 0)) {
    if (m_Idle < IDLE_RESET_SAMPLES) {
      ++m_Idle;
      if (m_Idle == IDLE_RESET_SAMPLES) {
        m_Back = 0;
        m_Forward = 0;
      }
    }
    return Nav::NONE;
  }
  m_Idle = 0;
  m_Back = static_cast<uint8_t>(m_Back + back);
  m_Forward = static_cast<uint8_t>(m_Forward + forward);
  // A reversal starts the new direction from zero, so a roll back and forth
  // reports what the hand did last rather than the sum of both.
  if (m_Back >= EDGES_PER_STEP) {
    m_Back = static_cast<uint8_t>(m_Back - EDGES_PER_STEP);
    m_Forward = 0;
    return Nav::LEFT;
  }
  if (m_Forward >= EDGES_PER_STEP) {
    m_Forward = static_cast<uint8_t>(m_Forward - EDGES_PER_STEP);
    m_Back = 0;
    return Nav::RIGHT;
  }
  return Nav::NONE;
}

PmicKeySteps::Step PmicKeySteps::sample(bool falling,
                                        bool rising,
                                        bool shortPress,
                                        bool longPress) {
  bool tap = false;
  if (shortPress) {
    // A completed click. From rest with its press in this poll it never showed
    // LVGL a level, so it is a tap; either way the key is up now.
    tap = falling && !m_Held;
    m_Held = false;
  } else if (falling && rising) {
    // Bounce around one transition: the key ends opposite to where it began.
    m_Held = !m_Held;
  } else if (falling) {
    m_Held = true;
  } else if (rising) {
    m_Held = false;
  }
  if (longPress && !rising) {
    m_Held = true;
  }
  return {m_Held, tap};
}

namespace {

/** One bit per role in the Buttons state bytes, 0 for NONE. */
uint8_t roleBit(Nav role) {
  switch (role) {
    case Nav::LEFT:
      return 0x01;
    case Nav::RIGHT:
      return 0x02;
    case Nav::SELECT:
      return 0x04;
    case Nav::NONE:
      break;
  }
  return 0;
}

}  // namespace

Buttons &Buttons::getInstance() {
  static Buttons instance;
  return instance;
}

void Buttons::injectNav(Nav nav) {
  m_Pending |= roleBit(nav);
}

void Buttons::injectStep(Nav step) {
  if ((step != Nav::LEFT) && (step != Nav::RIGHT)) {
    return;
  }
  const uint8_t index = (step == Nav::LEFT) ? 0 : 1;
  m_Steps[1 - index] = 0;
  if (m_Steps[index] < MAX_QUEUED_STEPS) {
    ++m_Steps[index];
  }
}

void Buttons::injectKey(uint8_t byte) {
  injectNav(decodeKey(byte));
}

void Buttons::pmicKey(bool falling, bool rising, bool shortPress, bool longPress) {
  const Nav role = facts().input.pmicKeyRole;
  if (role == Nav::NONE) {
    return;
  }
  const PmicKeySteps::Step step = m_PmicKey.sample(falling, rising, shortPress, longPress);
  if (step.tap) {
    injectNav(role);
  }
  m_PmicLevel = step.held ? roleBit(role) : 0;
}

void Buttons::injectHold(Nav role, bool held) {
  const uint8_t bit = roleBit(role);
  if (held) {
    m_Held |= bit;
  } else {
    m_Held &= static_cast<uint8_t>(~bit);
  }
}

bool Buttons::pressed(Nav role) {
  const uint8_t bit = roleBit(role);
  if (bit == 0) {
    return false;
  }
  if ((m_Held & bit) != 0) {
    return true;
  }
  if ((m_Releasing & bit) != 0) {
    m_Releasing &= static_cast<uint8_t>(~bit);
    return false;
  }
  if ((m_Pending & bit) != 0) {
    m_Pending &= static_cast<uint8_t>(~bit);
    m_Releasing |= bit;
    return true;
  }
  if (role != Nav::SELECT) {
    uint8_t &steps = m_Steps[(role == Nav::LEFT) ? 0 : 1];
    if (steps > 0) {
      --steps;
      m_Releasing |= bit;
      return true;
    }
  }
  return ((m_Levels | m_PmicLevel) & bit) != 0;
}

bool Buttons::anyPressed(void) const {
  return ((m_Levels | m_PmicLevel | m_Pending | m_Held) != 0) || (m_Steps[0] != 0)
         || (m_Steps[1] != 0);
}
}

}  // namespace LilyGo
}  // namespace Furble
