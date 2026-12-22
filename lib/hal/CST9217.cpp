#include "CST9217.h"

namespace Furble {
namespace HAL {

namespace {

// VENDOR-CODE-DERIVED. Everything in this block comes from SensorLib
// TouchDrvCST92xx at commit 93d109d330a3b212b0a61236bbfcb1959df66f06, not
// from a Hynitron document, which has no register map. The file and line of
// each value is given beside it and in the Citation gaps rows of
// docs/components/cst9217.md. Registers are 16 bits, sent high byte first.
constexpr uint16_t REG_TOUCH = 0xD000;           // hpp line 117, cpp lines 47 to 57
constexpr uint16_t REG_COMMAND_MODE = 0xD101;    // hpp line 118, cpp line 313
constexpr uint16_t REG_SLEEP = 0xD105;           // hpp line 119, cpp lines 125 to 126
constexpr uint16_t REG_MODE_HANDSHAKE = 0xD11E;  // cpp lines 397 to 406
constexpr uint16_t REG_MODE_STATUS = 0x0002;     // cpp lines 411 to 418 and 512 to 518
constexpr uint16_t REG_CHECKCODE = 0xD1FC;       // cpp lines 315 to 324
constexpr uint16_t REG_RESOLUTION = 0xD1F8;      // cpp lines 328 to 332
constexpr uint16_t REG_CHIP_TYPE = 0xD204;       // cpp lines 335 to 345
constexpr uint16_t REG_FIRMWARE = 0xD208;        // cpp lines 348 to 366
constexpr uint8_t FRAME_ACK = 0xAB;              // hpp line 129, cpp lines 57 and 63
constexpr uint16_t CHIP_ID_CST9217 = 0x9217;     // hpp line 115
constexpr uint16_t CHIP_ID_CST9220 = 0x9220;     // hpp line 114
constexpr uint32_t CHECKCODE_MARK = 0xCACA0000;  // cpp line 375
constexpr uint32_t NO_FIRMWARE = 0xA5A5A5A5;     // cpp line 371
constexpr uint32_t COMMAND_SETTLE_US = 10000;    // cpp lines 314 and 522
constexpr uint32_t HANDSHAKE_RETRY_US = 200000;  // cpp lines 401, 408 and 415
constexpr uint8_t POINT_PRESSED = 0x06;          // cpp line 89

uint16_t le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

void CST9217::reset(void) {
  m_Port.setReset(true);
  m_Port.delayUs(RESET_PULSE_US);
  m_Port.setReset(false);
  m_Port.delayUs(RESET_READY_US);
}

bool CST9217::send(const uint8_t *tx, size_t length) {
  m_Port.delayUs(TBUF_US);
  return m_Port.write(tx, length);
}

bool CST9217::fetch(uint16_t reg, uint8_t *rx, size_t length) {
  const uint8_t tx[2] = {static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg & 0xFFU)};
  m_Port.delayUs(TBUF_US);
  return m_Port.writeRead(tx, sizeof(tx), rx, length);
}

CST9217::Attribute CST9217::readAttributes(Identity &identity) {
  const uint8_t command[2] = {static_cast<uint8_t>(REG_COMMAND_MODE >> 8),
                              static_cast<uint8_t>(REG_COMMAND_MODE & 0xFFU)};
  if (!send(command, sizeof(command))) {
    return Attribute::BUS;
  }
  m_Port.delayUs(COMMAND_SETTLE_US);

  uint8_t checkcode[4] = {};
  uint8_t resolution[4] = {};
  uint8_t type[4] = {};
  uint8_t firmware[8] = {};
  if (!fetch(REG_CHECKCODE, checkcode, sizeof(checkcode))
      || !fetch(REG_RESOLUTION, resolution, sizeof(resolution))
      || !fetch(REG_CHIP_TYPE, type, sizeof(type))
      || !fetch(REG_FIRMWARE, firmware, sizeof(firmware))) {
    return Attribute::BUS;
  }

  // The vendor order: the firmware word first, so a blank part fails at once
  // instead of spending every retry on a checkcode it may never produce, then
  // the checkcode, then the chip type.
  Identity id = {};
  id.resolutionX = le16(&resolution[0]);
  id.resolutionY = le16(&resolution[2]);
  id.projectId = le16(&type[0]);
  id.chipType = le16(&type[2]);
  id.firmwareVersion = le32(&firmware[0]);
  id.firmwareChecksum = le32(&firmware[4]);
  if (id.firmwareVersion == NO_FIRMWARE) {
    return Attribute::NO_FIRMWARE;
  }
  if ((le32(checkcode) & 0xFFFF0000U) != CHECKCODE_MARK) {
    return Attribute::BAD_CHECKCODE;
  }
  if ((id.chipType != CHIP_ID_CST9217) && (id.chipType != CHIP_ID_CST9220)) {
    return Attribute::WRONG_CHIP;
  }
  identity = id;
  return Attribute::OK;
}

bool CST9217::identify(Identity &identity) {
  Identity id = {};
  Attribute result = Attribute::BUS;
  for (uint8_t attempt = 0; attempt < IDENTIFY_ATTEMPTS; attempt++) {
    reset();
    result = readAttributes(id);
    if ((result != Attribute::BUS) && (result != Attribute::BAD_CHECKCODE)) {
      // OK, NO_FIRMWARE and WRONG_CHIP: a reset changes none of them.
      break;
    }
  }
  // Every exit leaves command mode for dynamic mode, the state after reset
  // (datasheet 10.2).
  reset();
  if (result != Attribute::OK) {
    return false;
  }
  identity = id;
  return true;
}

CST9217::Touch CST9217::decodeFrame(const uint8_t (&frame)[FRAME_BYTES]) {
  // Vendor frame, SensorLib cpp lines 63 to 92: byte 6 carries the
  // acknowledge marker, byte 0 must be neither the marker nor 0, byte 4 bit 7
  // is the cover gesture, byte 5 bits 6:0 the point count, and point i starts
  // at i * 5, plus 2 for every point after the first.
  Touch touch = {};
  if ((frame[6] != FRAME_ACK) || (frame[0] == FRAME_ACK) || (frame[0] == 0)) {
    return touch;
  }
  if ((frame[4] & 0x80U) != 0) {
    touch.valid = true;
    touch.cover = true;
    return touch;
  }
  const uint8_t count = frame[5] & 0x7FU;
  // The vendor decoder rejects zero as well (SensorLib cpp lines 75 to 81): an
  // ACK marker with no reported points is no data, not a valid empty sample.
  // The cover gesture above returns before this, so it stays a valid event.
  if ((count == 0) || (count > MAX_POINTS)) {
    return touch;
  }
  touch.valid = true;
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t *p = &frame[(i * 5) + ((i == 0) ? 0 : 2)];
    const uint8_t id = static_cast<uint8_t>(p[0] >> 4);
    const uint8_t event = p[0] & 0x0FU;
    if ((event != POINT_PRESSED) || (id >= MAX_POINTS)) {
      continue;
    }
    Point &point = touch.points[touch.count++];
    point.id = id;
    point.x = static_cast<uint16_t>((p[1] << 4) | (p[3] >> 4));
    point.y = static_cast<uint16_t>((p[2] << 4) | (p[3] & 0x0FU));
  }
  return touch;
}

bool CST9217::read(Touch &touch) {
  uint8_t frame[FRAME_BYTES] = {};
  if (!fetch(REG_TOUCH, frame, sizeof(frame))) {
    return false;
  }
  const uint8_t ack[3] = {static_cast<uint8_t>(REG_TOUCH >> 8),
                          static_cast<uint8_t>(REG_TOUCH & 0xFFU), FRAME_ACK};
  if (!send(ack, sizeof(ack))) {
    return false;
  }
  touch = decodeFrame(frame);
  return true;
}

bool CST9217::commandMode(void) {
  const uint8_t handshake[2] = {static_cast<uint8_t>(REG_MODE_HANDSHAKE >> 8),
                                static_cast<uint8_t>(REG_MODE_HANDSHAKE & 0xFFU)};
  bool ready = false;
  for (uint8_t attempt = 0; (attempt < HANDSHAKE_ATTEMPTS) && !ready; attempt++) {
    if (attempt != 0) {
      m_Port.delayUs(HANDSHAKE_RETRY_US);
    }
    uint8_t status[4] = {};
    // The vendor writes the handshake twice before it reads the echo back.
    ready = send(handshake, sizeof(handshake)) && send(handshake, sizeof(handshake))
            && fetch(REG_MODE_STATUS, status, sizeof(status))
            && (status[1] == (REG_MODE_HANDSHAKE & 0xFFU));
  }
  if (!ready) {
    // The vendor carries on regardless; this driver does not send a mode
    // command to a part that never answered the handshake.
    return false;
  }
  const uint8_t command[2] = {static_cast<uint8_t>(REG_COMMAND_MODE >> 8),
                              static_cast<uint8_t>(REG_COMMAND_MODE & 0xFFU)};
  uint8_t status[2] = {};
  if (!send(command, sizeof(command)) || !fetch(REG_MODE_STATUS, status, sizeof(status))
      || (status[1] != (REG_COMMAND_MODE & 0xFFU))) {
    return false;
  }
  m_Port.delayUs(COMMAND_SETTLE_US);
  return true;
}

bool CST9217::sleep(void) {
  const uint8_t command[2] = {static_cast<uint8_t>(REG_SLEEP >> 8),
                              static_cast<uint8_t>(REG_SLEEP & 0xFFU)};
  return commandMode() && send(command, sizeof(command));
}

}  // namespace HAL
}  // namespace Furble
