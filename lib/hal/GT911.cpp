#include "GT911.h"

namespace Furble {
namespace HAL {

namespace {

// VENDOR-CODE-DERIVED. Every byte below comes from the pinned graphics library 0.2.36
// Touch_GT911.inl, not from a Goodix document; each is a gap row in
// docs/components/gt911.md. There is no datasheet section to cite.
constexpr uint8_t REG_STATUS_HI = 0x81;         // inl:31
constexpr uint8_t REG_STATUS_LO = 0x4E;         // inl:31
constexpr uint8_t REG_REFRESH_RATE_HI = 0x80;   // inl:76
constexpr uint8_t REG_REFRESH_RATE_LO = 0x56;   // inl:76
constexpr uint8_t REG_SLEEP_HI = 0x80;          // inl:138
constexpr uint8_t REG_SLEEP_LO = 0x40;          // inl:138
constexpr uint8_t SLEEP_VALUE = 0x05;           // inl:138
constexpr uint8_t REG_TOUCH_COUNT_HI = 0x80;    // inl:217
constexpr uint8_t REG_TOUCH_COUNT_LO = 0x4C;    // inl:217
constexpr uint8_t REG_CONFIG_HI = 0x80;         // inl:231
constexpr uint8_t REG_CONFIG_LO = 0x47;         // inl:231
constexpr uint8_t STATUS_READY = 0x80;          // inl:152
constexpr uint8_t STATUS_COUNT_MASK = 0x0F;     // inl:155
constexpr uint8_t REFRESH_RATE_BASE = 5;        // inl:79
constexpr uint8_t REFRESH_RATE_MASK = 0x0F;     // inl:79
constexpr size_t CONFIG_CHECKSUM_OFFSET = 186;  // inl:235 (writedata[0xBA])
constexpr size_t CONFIG_FRESH_OFFSET = 187;     // inl:236 (writedata[0xBB])
constexpr uint8_t CONFIG_FRESH_VALUE = 0x01;    // inl:236

constexpr uint8_t STATUS_COMMAND[3] = {REG_STATUS_HI, REG_STATUS_LO, 0x00};  // inl:31

}  // namespace

uint8_t GT911::checksum(const uint8_t *buffer, size_t length) {
  uint8_t sum = 0;
  for (size_t i = 0; i < length; ++i) {
    sum = static_cast<uint8_t>(sum + buffer[i]);
  }
  return static_cast<uint8_t>((~sum) + 1);
}

GT911::Touch GT911::decodeFrame(uint8_t status, const uint8_t *frame, size_t length) {
  Touch touch = {};
  if ((status & STATUS_READY) == 0) {
    return touch;
  }
  uint8_t count = static_cast<uint8_t>(status & STATUS_COUNT_MASK);
  if (count > MAX_POINTS) {
    count = MAX_POINTS;
  }
  if (length < static_cast<size_t>(count) * POINT_BYTES) {
    return touch;
  }
  touch.valid = true;
  touch.count = count;
  for (uint8_t i = 0; i < count; ++i) {
    const uint8_t *p = &frame[static_cast<size_t>(i) * POINT_BYTES];
    Point &point = touch.points[i];
    // the pinned library stores the 8-byte point shifted one byte in _readdata so a
    // little-endian uint16_t read yields the fields (inl:204 to 208): the
    // track id is byte 0, x bytes 1..2, y bytes 3..4 and size bytes 5..6.
    point.id = p[0];
    point.x = static_cast<uint16_t>(p[1] | (p[2] << 8));
    point.y = static_cast<uint16_t>(p[3] | (p[4] << 8));
    point.size = static_cast<uint16_t>(p[5] | (p[6] << 8));
  }
  return touch;
}

bool GT911::init(void) {
  if (m_Ready) {
    return true;
  }
  if (m_Port.hasResetPin()) {
    m_Port.setReset(true);
    m_Port.delayMs(RESET_LOW_MS);
    m_Port.setReset(false);
  }
  for (uint8_t retry = 0; retry < INIT_RETRIES; ++retry) {
    if (m_Port.write(m_Address, STATUS_COMMAND, sizeof(STATUS_COMMAND))) {
      m_Ready = true;
      wakeup();
      const uint8_t tx[2] = {REG_REFRESH_RATE_HI, REG_REFRESH_RATE_LO};
      uint8_t value = 0;
      m_RefreshRate = 0;
      if (m_Port.writeRead(m_Address, tx, sizeof(tx), &value, sizeof(value))) {
        m_RefreshRate = static_cast<uint8_t>(REFRESH_RATE_BASE + (value & REFRESH_RATE_MASK));
      }
      return true;
    }
    m_Port.delayMs(RETRY_DELAY_MS);
    if (m_Address == ADDRESS_1) {
      m_Address = ADDRESS_2;
    } else if (m_Address == ADDRESS_2) {
      m_Address = ADDRESS_1;
    }
  }
  return false;
}

void GT911::wakeup(void) {
  if (!m_Ready || !m_Port.hasInterruptPin()) {
    return;
  }
  m_Port.setInterrupt(true);
  m_Port.delayMs(WAKEUP_LOW_MS);
  m_Port.setInterrupt(false);
  m_Port.delayMs(WAKEUP_HIGH_MS);
}

bool GT911::sleep(void) {
  if (!m_Ready) {
    return false;
  }
  if (m_Port.hasInterruptPin()) {
    m_Port.setInterrupt(true);
  }
  const uint8_t command[3] = {REG_SLEEP_HI, REG_SLEEP_LO, SLEEP_VALUE};
  return m_Port.write(m_Address, command, sizeof(command));
}

bool GT911::read(Touch &touch) {
  if (!m_Ready) {
    return false;
  }
  const uint8_t command[2] = {REG_STATUS_HI, REG_STATUS_LO};
  uint8_t rx[1 + FRAME_BYTES] = {};
  if (!m_Port.writeRead(m_Address, command, sizeof(command), rx, sizeof(rx))) {
    return false;
  }
  Touch result = {};
  if ((rx[0] & STATUS_READY) != 0) {
    result = decodeFrame(rx[0], &rx[1], FRAME_BYTES);
    if (!m_Port.write(m_Address, STATUS_COMMAND, sizeof(STATUS_COMMAND))) {
      return false;
    }
  }
  touch = result;
  return true;
}

bool GT911::refreshConfig(void) {
  uint8_t packet[CONFIG_PACKET_BYTES] = {};
  const uint8_t start[2] = {REG_CONFIG_HI, REG_CONFIG_LO};
  uint8_t *payload = &packet[2];
  if (!m_Port.writeRead(m_Address, start, sizeof(start), payload, CONFIG_PAYLOAD_BYTES)) {
    return false;
  }
  packet[0] = REG_CONFIG_HI;
  packet[1] = REG_CONFIG_LO;
  packet[CONFIG_CHECKSUM_OFFSET] = checksum(payload, CONFIG_PAYLOAD_BYTES);
  packet[CONFIG_FRESH_OFFSET] = CONFIG_FRESH_VALUE;
  return m_Port.write(m_Address, packet, sizeof(packet));
}

bool GT911::setTouchCount(uint8_t count) {
  if (count < MIN_TOUCH_COUNT) {
    count = MIN_TOUCH_COUNT;
  } else if (count > MAX_TOUCH_COUNT) {
    count = MAX_TOUCH_COUNT;
  }
  const uint8_t command[2] = {REG_TOUCH_COUNT_HI, REG_TOUCH_COUNT_LO};
  uint8_t current = 0;
  if (!m_Port.writeRead(m_Address, command, sizeof(command), &current, sizeof(current))) {
    return false;
  }
  if (current == count) {
    return true;
  }
  const uint8_t write[3] = {REG_TOUCH_COUNT_HI, REG_TOUCH_COUNT_LO, count};
  if (!m_Port.write(m_Address, write, sizeof(write))) {
    return false;
  }
  return refreshConfig();
}

}  // namespace HAL
}  // namespace Furble
