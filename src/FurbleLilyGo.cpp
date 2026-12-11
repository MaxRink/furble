#include "FurbleLilyGo.h"

#include "FurbleBoardCaps.h"

/*
 * The LilyGO family table.
 *
 * Every row is a read of a LilyGO document, never a copy from a similar board.
 * plans/387-lilygo-family-port.md carries the URL and retrieval date for each
 * column and lists the facts the vendor does not settle, which are marked
 * UNVERIFIED there rather than filled in here. Two products of the family are
 * deliberately absent: the T-LoRa Pager and the T4-S3 whose panels M5GFX
 * 0.2.27 cannot drive, and the T-Display S3 and T4-S3, which are bare boards
 * with no cell. An absent row is cheaper than a guessed one.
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
    // Touch, keyboard and the ES7210 microphone codec share this bus.
    {18, 8, 0, 0x55, 0, 0},
    // Trackball: four Hall-switch direction lines (decoded from their edges,
    // see TrackballSteps) and a center switch to ground that is also the
    // ESP32-S3 BOOT strapping pin.
    {2, 3, 1, 15, 0, -1},
    // MAX98357A: BCLK 7, WS 5, data out 6 (LilyGoLib I2S_SCK/WS/SDOUT).
    {7, 5, 6, 1},
    10, // GPIO10 gates the peripherals and must be high on battery power
    4, // battery voltage through a 2:1 divider
    // SD CS 39 and LoRa CS 9 share the panel's bus; the panel's CS 12 belongs
    // to M5GFX (T-Deck examples/UnitTest/utilities.h BOARD_SDCARD_CS and
    // RADIO_CS_PIN, driven high in UnitTest.ino setup()).
    {39, 9, -1},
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
    // controller share this bus.
    {3, 2, 0, 0, 0x34, 0x20},
    // No trackball. The BOOT button on GPIO0 is the only user switch; the
    // POWER key belongs to the AXP2101.
    {-1, -1, -1, -1, -1, 0},
    // MAX98357A: BCLK 9, WS 10, data out 11 (LilyGoLib I2S_BCLK/WCLK/DOUT).
    {9, 10, 11, 1},
    -1, // no peripheral gate: the PMIC rails are switched instead
    -1, // battery is the AXP2101's, and this port does not read it yet
    // NFC CS 4, LoRa CS 36 and SD CS 21 share the card's bus (LilyGoLib
    // pins_arduino.h NFC_CS, LORA_CS, SD_CS; LilyGoUltra::initShareSPIPins()).
    {4, 36, 21},
};

}  // namespace

const Facts &factsFor(BoardId id) {
  switch (id) {
    case BoardId::TWATCH_ULTRA:
      return TWATCH_ULTRA_FACTS;
    case BoardId::TDECK:
      break;
  }
  return TDECK_FACTS;
}

const Facts &facts(void) {
  // The panel class names the row: each LilyGO panel tier has one board.
#if FURBLE_PANEL_410X502
  return factsFor(BoardId::TWATCH_ULTRA);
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

Buttons &Buttons::getInstance() {
  static Buttons instance;
  return instance;
}

void Buttons::injectNav(Nav nav) {
  switch (nav) {
    case Nav::LEFT:
      m_Pending |= 0x01;
      break;
    case Nav::RIGHT:
      m_Pending |= 0x02;
      break;
    case Nav::SELECT:
      m_Pending |= 0x04;
      break;
    case Nav::NONE:
      break;
  }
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

void Buttons::injectHold(Nav role, bool held) {
  uint8_t bit = 0;
  switch (role) {
    case Nav::LEFT:
      bit = 0x01;
      break;
    case Nav::RIGHT:
      bit = 0x02;
      break;
    case Nav::SELECT:
      bit = 0x04;
      break;
    case Nav::NONE:
      return;
  }
  if (held) {
    m_Held |= bit;
  } else {
    m_Held &= static_cast<uint8_t>(~bit);
  }
}

bool Buttons::pressed(Nav role) {
  uint8_t bit = 0;
  switch (role) {
    case Nav::LEFT:
      bit = 0x01;
      break;
    case Nav::RIGHT:
      bit = 0x02;
      break;
    case Nav::SELECT:
      bit = 0x04;
      break;
    case Nav::NONE:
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
  return (m_Levels & bit) != 0;
}

bool Buttons::anyPressed(void) const {
  return ((m_Levels | m_Pending | m_Held) != 0) || (m_Steps[0] != 0) || (m_Steps[1] != 0);
}

}  // namespace LilyGo
}  // namespace Furble
