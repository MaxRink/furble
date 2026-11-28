#include "TCA8418.h"

namespace Furble {
namespace HAL {

namespace {
// Register addresses, TI SCPS215G (revised June 2018), Table 9 Register
// Descriptions, section 8.6.2: CFG 0x01 (section 8.6.2.1), INT_STAT 0x02
// (8.6.2.2), KEY_LCK_EC 0x03 (8.6.2.3), KEY_EVENT_A 0x04 (8.6.2.4) and
// KP_GPIO1 to 3 at 0x1D to 0x1F (8.6.2.11).
constexpr uint8_t REG_CFG = 0x01;
constexpr uint8_t REG_INT_STAT = 0x02;
constexpr uint8_t REG_KEY_LCK_EC = 0x03;
constexpr uint8_t REG_KEY_EVENT_A = 0x04;
constexpr uint8_t REG_KP_GPIO1 = 0x1D;
constexpr uint8_t REG_KP_GPIO2 = 0x1E;
constexpr uint8_t REG_KP_GPIO3 = 0x1F;

// CFG bits, section 8.6.2.1: OVR_FLOW_M bit 5, OVR_FLOW_IEN bit 3, KE_IEN
// bit 0. AI (bit 7) and INT_CFG (bit 4) stay 0.
constexpr uint8_t CFG_OVR_FLOW_M = 1U << 5;
constexpr uint8_t CFG_OVR_FLOW_IEN = 1U << 3;
constexpr uint8_t CFG_KE_IEN = 1U << 0;
constexpr uint8_t CFG_VALUE = CFG_OVR_FLOW_M | CFG_OVR_FLOW_IEN | CFG_KE_IEN;

// INT_STAT bits, section 8.6.2.2: OVR_FLOW_INT bit 3, K_INT bit 0, and the
// five defined bits 4:0. Each clears on a written 1.
constexpr uint8_t INT_OVR_FLOW = 1U << 3;
constexpr uint8_t INT_K = 1U << 0;
constexpr uint8_t INT_DECODED = INT_OVR_FLOW | INT_K;
constexpr uint8_t INT_ALL = 0x1F;

// KEY_LCK_EC, section 8.6.2.3: K_LCK_EN bit 6, event count bits 3:0.
constexpr uint8_t LCK_EC_LOCK = 1U << 6;
constexpr uint8_t LCK_EC_COUNT = 0x0F;
}  // namespace

bool TCA8418::decode(uint8_t raw, Event &event) {
  // Section 8.3.1.3: bit 7 is press (1) or release (0), bits 6:0 the code.
  const uint8_t code = raw & 0x7FU;
  Event e = {};
  e.press = (raw & 0x80U) != 0;
  e.code = code;
  if ((code >= 1) && (code <= 80)) {
    // Table 1: the tens digit is the row and the ones digit the column + 1.
    e.source = Source::MATRIX;
    e.row = static_cast<uint8_t>((code - 1) / 10);
    e.column = static_cast<uint8_t>((code - 1) % 10);
  } else if ((code >= 97) && (code <= 104)) {
    // Table 2: R0 to R7 as GPI events.
    e.source = Source::GPI_ROW;
    e.row = static_cast<uint8_t>(code - 97);
  } else if ((code >= 105) && (code <= 114)) {
    // Table 3: C0 to C9 as GPI events.
    e.source = Source::GPI_COLUMN;
    e.column = static_cast<uint8_t>(code - 105);
  } else {
    return false;
  }
  event = e;
  return true;
}

bool TCA8418::begin(uint8_t rows, uint8_t columns) {
  if ((rows < 1) || (rows > MAX_ROWS) || (columns < 1) || (columns > MAX_COLUMNS)) {
    return false;
  }
  const uint8_t rowMask = static_cast<uint8_t>((1U << rows) - 1U);
  const uint16_t columnMask = static_cast<uint16_t>((1U << columns) - 1U);
  if (!m_Bus.write8(REG_KP_GPIO1, rowMask)
      || !m_Bus.write8(REG_KP_GPIO2, static_cast<uint8_t>(columnMask & 0xFFU))
      || !m_Bus.write8(REG_KP_GPIO3, static_cast<uint8_t>(columnMask >> 8))
      || !m_Bus.write8(REG_CFG, CFG_VALUE)) {
    return false;
  }
  uint8_t lock = 0;
  if (!m_Bus.read8(REG_KEY_LCK_EC, lock)) {
    return false;
  }
  if (((lock & LCK_EC_LOCK) != 0) && !m_Bus.write8(REG_KEY_LCK_EC, 0)) {
    return false;
  }
  Batch stale = {};
  uint8_t status = 0;
  return drain(stale, status) && m_Bus.write8(REG_INT_STAT, INT_ALL);
}

bool TCA8418::drain(Batch &batch, uint8_t &status) {
  uint8_t counter = 0;
  if (!m_Bus.read8(REG_INT_STAT, status) || !m_Bus.read8(REG_KEY_LCK_EC, counter)) {
    return false;
  }
  uint8_t pending = counter & LCK_EC_COUNT;
  if (pending > FIFO_DEPTH) {
    pending = FIFO_DEPTH;
  }
  Batch result = {};
  for (uint8_t i = 0; i < pending; i++) {
    uint8_t raw = 0;
    if (!m_Bus.read8(REG_KEY_EVENT_A, raw)) {
      return false;
    }
    if (raw == 0) {
      // Section 8.3.1.3 step 4: a 0 means the FIFO is empty.
      break;
    }
    if (decode(raw, result.events[result.count])) {
      result.count++;
    }
  }
  result.overflow = (status & INT_OVR_FLOW) != 0;
  batch = result;
  return true;
}

bool TCA8418::read(Batch &batch) {
  Batch result = {};
  uint8_t status = 0;
  if (!drain(result, status)) {
    return false;
  }
  // The events are already popped, so a failed clear must not lose them.
  const uint8_t clear = status & INT_DECODED;
  result.clearFailed = (clear != 0) && !m_Bus.write8(REG_INT_STAT, clear);
  batch = result;
  return true;
}

}  // namespace HAL
}  // namespace Furble
