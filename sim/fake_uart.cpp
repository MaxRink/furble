#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <driver/uart.h>

#include "FurbleSettings.h"
#include "clock.h"
#include "ubx_m10.h"
#include "vendor_gnss.h"

namespace {

QueueHandle_t gpsQueue = nullptr;
size_t gpsOffset = 0;
std::vector<std::string> uartWrites;
std::deque<uint8_t> rxBytes;
bool gpsEventQueued = false;
bool rxEventQueued = false;
uint32_t gpsNextEventMillis = 0;
std::mutex gpsMutex;
std::string uartMode = "ack";
// Forces uart_driver_install() to fail, so a scenario can prove the firmware
// boots without a receive queue instead of creating a task that blocks on one.
bool uartInstallFails = false;

// gpsEventQueued/gpsNextEventMillis belong only to the canned NMEA burst;
// rxBytes/rxEventQueued carry independent CASIC replies and must survive a
// fixture change.

constexpr uint8_t SYNC_0 = 0xBA;
constexpr uint8_t SYNC_1 = 0xCE;

constexpr char gpsData[] =
    "$GPRMC,123519.00,A,4807.038,N,01131.000,E,22.678,0.0,230394,,,A*67\r\n"
    "$GPGGA,123519.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*69\r\n";

// The same fix standing still. Fix hold extrapolation only projects a track
// above 2 m/s, so a scenario needs a receiver that reports motion below it to
// prove a parked user is never moved around by dead reckoning. Padded to the
// same length as the moving track so a burst already in flight stays coherent.
constexpr char gpsDataStationary[] =
    "$GPRMC,123519.00,A,4807.038,N,01131.000,E,00.412,0.0,230394,,,A*69\r\n"
    "$GPGGA,123519.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*69\r\n";

static_assert(sizeof(gpsDataStationary) == sizeof(gpsData),
              "both canned tracks must be the same length");

bool gpsStationary = false;

const char *gpsSentences(void) {
  return gpsStationary ? gpsDataStationary : gpsData;
}

// The 1 Hz fix burst. The default is the historic fixture above, byte for byte,
// so every existing scenario and documentation capture is unchanged. The
// "modern" variant only moves the RMC date inside the window
// TimeKeeperPolicy::valid() accepts, which the persisted clock and therefore
// the ephemeris cache freshness check both need.
std::string gpsStream(gpsData, sizeof(gpsData) - 1);

// The "modern" fix fixture advances its clock one second per burst, the way a
// receiver with a clock of its own does. The historic default fixture stays
// frozen so every scenario and capture written against it is unchanged.
bool fixDateAdvances = false;

// Seconds the advancing fixture clock has run for. It is seeded from the
// environment and handed back before a `restart` re-execs, because a real
// receiver's clock does not rewind when the ESP32 reboots. Letting it reset
// here made the positive ephemeris leg pass on a one second margin.
uint32_t fixSecond = [] {
  const char *carried = std::getenv("FURBLE_SIM_FIX_SECOND");
  return carried != nullptr ? static_cast<uint32_t>(std::strtoul(carried, nullptr, 10)) : 0u;
}();

// Bytes served per read from the fix burst, 0 for the whole burst at once. A
// real burst carrying GSA and GSV is larger than the driver's 256 byte read, so
// a sentence routinely spans two reads; scenarios set this to prove the parser
// path survives that. A fixture change restarts only this NMEA stream; CASIC
// replies remain in rxBytes.
size_t fixChunk = 0;
bool fixNoisePending = false;

// When the burst is chunked, the chunks arrive over time the way bytes off a
// real UART do, rather than all being drained inside one serviceSerial() call.
// That is the whole point of chunking: GPS::task runs serviceSerial() and then
// servicePoll() in the same iteration, so a sentence half delivered leaves the
// ephemeris arm reading a parser that still holds the previous date.
uint32_t fixChunkNext = 0;
constexpr uint32_t FIX_CHUNK_MS = 20;

// Bursts of coarse time a cold-start receiver reports before it decodes TOW and
// corrects itself. Deliberately not carried across a restart: every boot is a
// fresh cold start. A date behind the cache is what furble sees during it.
uint32_t fixColdBursts = 0;
constexpr uint32_t FIX_COLD_BURSTS = 5;

// How far behind the cold clock reads while the receiver is still waking. A
// quarter of an hour on the same UTC day, which is what a real unit reports
// before it decodes TOW, and which no date comparison can see.
constexpr uint32_t FIX_COLD_BEHIND_S = 900;

// A receiver on a noisy line whose RMC always arrives corrupt. The sentence is
// there, so anything counting sentence names in the raw bytes counts it, but
// the parser rejects it and never commits a date from it.
bool fixRmcCorrupt = false;

// The empty pre-fix RMC every receiver sends before it has a solution. TinyGPS++
// never dispatches its empty date term, but still commits and raises the update
// flag, so it is the exact sentence that fools an update-counted date.
bool fixRmcEmpty = false;

// A receiver whose date walks forward one day per burst from far enough behind
// the cache that it needs well over EPH_IMPLAUSIBLE_MAX readings to arrive. The
// bound has to stop it first; if it does not, the walk reaches the capture and
// replays, which is what makes the bound load-bearing in the certified leg.
//
// A clock merely stuck behind is not enough: an unbounded retry simply stays
// armed and never replays, so the leg passes either way. It has to be able to
// arrive.
//
// This receiver also reports no fix, so no ephemeris poll runs during the leg
// and the capture it is walking towards cannot move under it.
bool fixWalkback = false;
uint32_t fixWalkDay = 1;
uint32_t fixWalkMonth = 8;
// day-of-month of the advancing fixture. "modern" is the 6th and "stale" is
// the 13th, a week later, which is well past the four hour ephemeris window.
const char *fixDay = "06";

// Modelled receiver rate. 0 means the receiver answers whatever the driver
// programmed, which is the default and keeps every pre-existing scenario
// unchanged. A specific rate makes the receiver mute until the autobaud ladder
// reaches it, and receiverPresent false models no unit on the Grove port.
uint32_t uartBaud = 9600;
uint32_t receiverBaud = 0;
bool receiverPresent = true;

// Which GSV/GSA fixture the satellite page sees. The default set is the eight
// satellite fixture the documentation capture is pinned to; do not change its
// values without regenerating docs/img/gps-satellites.png.
std::string satelliteFixture = "default";

// Counters the scenarios assert on. Ephemeris replay and MON-HW polls are
// binary traffic, so a write count alone cannot see them.
uint32_t ephReplayFrames = 0;
uint32_t monHwPolls = 0;
bool monHwShort = false;

// Which receiver is on the port. "casic" is the historic AT6668 model and the
// default, so every scenario written before the u-blox model is unchanged.
// "m10" and "m10-mia" are the virtual L1-only u-blox M10 (MAX-M10S, MIA-M10Q),
// "f10" is the virtual L1/L5 F10 (NEO-F10N), "f10-unnamed" is the same
// firmware behind a MON-VER module string furble does not know, and "nmea" is a
// receiver that outputs NMEA and answers nothing binary at all.
std::string receiverModel = "casic";
Furble::Sim::VirtualM10 m10;
Furble::Sim::VirtualM10::Options m10Options;
Furble::Sim::VirtualQuectel quectel;
Furble::Sim::VirtualQuectel::Options quectelOptions;
Furble::Sim::VirtualUnicore unicore;
Furble::Sim::VirtualUnicore::Options unicoreOptions;
bool railOn = true;
bool m10Silent = false;

bool isM10Locked(void) {
  return receiverModel == "m10" || receiverModel == "m10-mia" || receiverModel == "f10"
         || receiverModel == "f10-unnamed";
}

/**
 * Is the modelled receiver one of the vendor text parts?
 *
 * "quectel" is an LC29H-like part that implements every command the driver
 * sends, and "unicore" a UC6580 with a flash. The variant flags below model the
 * documented gaps, so a scenario can watch the driver refuse rather than
 * pretend.
 */
bool isQuectelLocked(void) {
  return receiverModel == "quectel";
}

bool isUnicoreLocked(void) {
  return receiverModel == "unicore";
}

bool isTextLocked(void) {
  return isQuectelLocked() || isUnicoreLocked();
}

/** Fix interval the modelled text receiver reports, ms. */
uint32_t textPeriodMsLocked(void) {
  return isQuectelLocked() ? quectel.periodMs() : unicore.periodMs();
}

// `action gps-text-mute` stops the text receiver's NMEA output without
// touching its command port, so a scenario can hold off the first duty cycle.
bool textMuted = false;

bool textOutputtingLocked(void) {
  const uint32_t now = Furble::Sim::clockMillis();
  if (textMuted) {
    return false;
  }
  return isQuectelLocked() ? quectel.outputting(now) : unicore.outputting(now);
}

/** Rebuild the advancing fix burst at base 12:35:19 plus fixSecond. */
std::string modernFixStream(void);

/** Wrap an NMEA body in its '$' and its computed checksum. */
std::string nmea(const std::string &body) {
  uint8_t sum = 0;
  for (const char c : body) {
    sum ^= static_cast<uint8_t>(c);
  }
  char tail[8];
  std::snprintf(tail, sizeof(tail), "*%02X\r\n", sum);
  return "$" + body + tail;
}

/**
 * GSV and GSA fixtures for the satellite detail page.
 *
 * Each entry is a list of sentence bodies without the '$' or the checksum, so
 * a fixture cannot carry a stale hand computed checksum. The names are the
 * values of the `gps_sats` scenario seed.
 */
std::vector<std::string> satelliteBodies(const std::string &name) {
  if (name == "none") {
    // nothing in view, and a GSA with no used satellites and no DOP
    return {"GPGSV,1,1,00,1", "GPGSA,A,1,,,,,,,,,,,,,,,,1"};
  }
  if (name == "one") {
    return {"GPGSV,1,1,01,01,40,100,45,1", "GPGSA,A,2,01,,,,,,,,,,,,5.0,4.0,3.0,1"};
  }
  if (name == "twelve") {
    return {"GPGSV,3,1,12,01,40,100,45,02,30,200,44,03,20,300,43,04,10,050,42,1",
            "GPGSV,3,2,12,05,45,010,41,06,35,020,40,07,25,030,39,08,15,040,38,1",
            "GPGSV,3,3,12,09,50,060,37,10,55,070,36,11,60,080,35,12,65,090,34,1",
            "GPGSA,A,3,01,02,03,04,05,06,07,08,09,10,11,12,1.2,0.8,0.9,1"};
  }
  if (name == "partial") {
    // sentence 1 of 2 only, so the set can never complete
    return {"GPGSV,2,1,08,01,40,100,45,02,30,200,40,03,20,300,35,04,10,050,30,1",
            "GPGSA,A,3,01,02,03,04,,,,,,,,,2.5,2.0,1.5,1"};
  }
  if (name == "duplicate") {
    // the same PRN reported twice in one set, and twice in the GSA
    return {"GPGSV,2,1,04,01,40,100,45,01,40,100,45,02,30,200,40,02,30,200,40,1",
            "GPGSV,2,2,04,03,20,300,35,03,20,300,35,04,10,050,30,04,10,050,30,1",
            "GPGSA,A,3,01,01,02,02,,,,,,,,,2.5,2.0,1.5,1"};
  }
  if (name == "range") {
    // elevation, azimuth, C/N0 and PRN all past their documented maxima, plus
    // one satellite that is in range, which must be the only one published
    return {"GPGSV,1,1,04,01,91,100,45,02,30,400,40,03,20,300,120,70000,10,050,30,1",
            "GPGSA,A,3,01,,,,,,,,,,,,2.5,2.0,1.5,1"};
  }
  if (name == "multi") {
    return {"GPGSV,1,1,02,01,40,100,45,02,30,200,40,1", "GLGSV,1,1,02,65,50,110,44,66,20,210,33,1",
            "BDGSV,1,1,02,201,35,120,41,202,15,220,29,1", "GNGSA,A,3,01,02,,,,,,,,,,,2.5,2.0,1.5,1",
            "GNGSA,A,3,65,66,,,,,,,,,,,2.5,2.0,1.5,2"};
  }
  // default: the eight satellite documentation fixture
  return {"GPGSV,2,1,08,01,40,100,45,02,30,200,40,03,20,300,35,04,10,050,30,1",
          "GPGSV,2,2,08,05,45,010,50,06,35,020,42,07,25,030,38,08,15,040,33,1",
          "GPGSA,A,3,01,02,03,04,,,,,,,,,2.5,2.0,1.5,1"};
}

/** The bytes the fake receiver answers a GSV/GSA request with. */
std::vector<uint8_t> satelliteBytes(void) {
  std::string text;
  if (satelliteFixture == "malformed") {
    // a bad checksum, a sentence with no terminator field, a truncated line and
    // a run of raw noise. None of these may reach the satellite table.
    text =
        "$GPGSV,2,1,08,01,40,100,45,02,30,200,40,03,20,300,35,04,10,050,30,1*00\r\n"
        "$GPGSV,2,2,08,05,45\r\n"
        "$GPGSA,A,3,01,02\r\n"
        "$GPGS\r\n"
        "\x01\x02\x03\xff\xfe\r\n";
  } else {
    for (const auto &body : satelliteBodies(satelliteFixture)) {
      text += nmea(body);
    }
  }
  return std::vector<uint8_t>(text.begin(), text.end());
}

uint32_t gpsRatePeriodMillis(void) {
  if (isM10Locked()) {
    return m10.periodMs();
  }
  constexpr uint32_t periods[] = {1000, 1000, 500, 200, 100};
  const uint8_t rate = Furble::Settings::load<Furble::Settings::GPS_RATE>();
  return rate < (sizeof(periods) / sizeof(periods[0])) ? periods[rate] : periods[0];
}

uint16_t readU16(const uint8_t *data) {
  return static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8);
}

uint32_t casicChecksum(uint8_t classId,
                       uint8_t messageId,
                       uint16_t length,
                       const uint8_t *payload) {
  uint32_t sum =
      (static_cast<uint32_t>(messageId) << 24) | (static_cast<uint32_t>(classId) << 16) | length;
  for (uint16_t offset = 0; offset < length; offset += 4) {
    uint32_t word = 0;
    for (uint16_t byte = 0; byte < 4 && offset + byte < length; byte++) {
      word |= static_cast<uint32_t>(payload[offset + byte]) << (byte * 8);
    }
    sum += word;
  }
  return sum;
}

std::vector<uint8_t> binaryFrame(uint8_t classId,
                                 uint8_t messageId,
                                 const std::vector<uint8_t> &payload) {
  const uint16_t length = static_cast<uint16_t>(payload.size());
  std::vector<uint8_t> frame = {
      SYNC_0,  SYNC_1,   static_cast<uint8_t>(length & 0xff), static_cast<uint8_t>(length >> 8),
      classId, messageId};
  frame.insert(frame.end(), payload.begin(), payload.end());
  const uint32_t sum = casicChecksum(classId, messageId, length, payload.data());
  frame.push_back(static_cast<uint8_t>(sum & 0xff));
  frame.push_back(static_cast<uint8_t>((sum >> 8) & 0xff));
  frame.push_back(static_cast<uint8_t>((sum >> 16) & 0xff));
  frame.push_back(static_cast<uint8_t>(sum >> 24));
  return frame;
}

/** Does the modelled receiver answer at the baud the driver has programmed? */
bool receiverAnswersLocked(void) {
  return receiverPresent && ((receiverBaud == 0) || (receiverBaud == uartBaud));
}

void queueRxLocked(const std::vector<uint8_t> &bytes) {
  rxBytes.insert(rxBytes.end(), bytes.begin(), bytes.end());
  if (!rxEventQueued && gpsQueue != nullptr) {
    const uart_event_t event = {.type = UART_DATA, .size = rxBytes.size()};
    rxEventQueued = xQueueSend(gpsQueue, &event, 0) == pdTRUE;
  }
}

void queueAckLocked(const uint8_t *request, bool ack) {
  const uint16_t length = readU16(request + 2);
  if (length > 2048 || (length % 4) != 0) {
    return;
  }
  queueRxLocked(binaryFrame(0x05, ack ? 0x01 : 0x00, {request[4], request[5], 0, 0}));
  if (ack && request[4] == 0x06 && request[5] == 0x07 && length == 0) {
    queueRxLocked(binaryFrame(0x06, 0x07, std::vector<uint8_t>(44, 0)));
  }
}

std::string modernFixStream(void) {
  uint32_t total = (12 * 3600) + (35 * 60) + 19 + fixSecond;
  if (fixColdBursts > 0) {
    // Still waking: the clock reads behind, on the same day.
    total -= FIX_COLD_BEHIND_S;
  }
  char stamp[16];
  std::snprintf(stamp, sizeof(stamp), "%02u%02u%02u.00", (total / 3600) % 24, (total / 60) % 60,
                total % 60);
  const std::string time(stamp);
  const std::string quality = fixWalkback ? "0" : "1";
  const std::string gga =
      nmea("GPGGA," + time + ",4807.038,N,01131.000,E," + quality + ",08,0.9,545.4,M,46.9,M,,");
  // A null day is the RMC-pruned receiver: a ticking time and no date at all.
  if (fixDay == nullptr) {
    return gga;
  }
  if (fixRmcEmpty) {
    // No fix yet: every field empty, exactly as a receiver reports on power up.
    return nmea("GNRMC,,V,,,,,,,,,,N") + gga;
  }

  std::string date = std::string(fixDay) + "0926";
  if (fixWalkback) {
    char walked[8];
    std::snprintf(walked, sizeof(walked), "%02u%02u26", fixWalkDay, fixWalkMonth);
    date = walked;
  }
  // A walking receiver reports its date but no fix, so nothing re-caches under
  // it. V and quality 0 are what a receiver without a solution sends.
  const std::string status = fixWalkback ? "V" : "A";
  std::string rmc =
      nmea("GPRMC," + time + "," + status + ",4807.038,N,01131.000,E,22.678,0.0," + date + ",,,A");
  if (fixRmcCorrupt) {
    // Break the checksum, not the shape. The token is still in the stream.
    const size_t star = rmc.rfind('*');
    if (star != std::string::npos) {
      rmc[star + 1] = (rmc[star + 1] == '0') ? '1' : '0';
    }
  }
  return rmc + gga;
}

/**
 * One M10 epoch: the NMEA burst it prints, then its UBX output. Before the
 * first fix the NMEA carries no solution, as a real receiver's does.
 */
std::string m10Burst(void) {
  const uint32_t now = Furble::Sim::clockMillis();
  const uint32_t secondOfDay = (12 * 3600) + (35 * 60) + 19 + fixSecond;
  std::string text;
  if (m10.fixed(now)) {
    text = modernFixStream();
  } else {
    char stamp[16];
    std::snprintf(stamp, sizeof(stamp), "%02u%02u%02u.00", (secondOfDay / 3600) % 24,
                  (secondOfDay / 60) % 60, secondOfDay % 60);
    text = nmea(std::string("GNRMC,") + stamp + ",V,,,,,,,,,,N")
           + nmea(std::string("GNGGA,") + stamp + ",,,,,0,00,99.99,,,,,,");
  }
  const auto binary = m10.epoch(now, 2026, 9, 6, secondOfDay);
  text.append(binary.begin(), binary.end());
  return text;
}

/**
 * Answer a CFG-MSG poll at rate 0xFFFF with the message it asked for.
 *
 * The firmware polls MON-HW for the interference snapshot and MSG-GPSEPH,
 * MSG-GPSION and MSG-GPSUTC for the tier 2 ephemeris cache. Payload lengths are
 * multiples of four and the content is fixed, so a scenario can assert exact
 * decoded values.
 */
void queuePollResponseLocked(const uint8_t *request, uint16_t length) {
  if ((length != 4) || (request[4] != 0x06) || (request[5] != 0x01)) {
    return;
  }
  const uint8_t wantClass = request[6];
  const uint8_t wantId = request[7];
  const uint16_t rate = readU16(request + 8);
  if (rate != 0xFFFF) {
    return;
  }

  if ((wantClass == 0x0A) && (wantId == 0x09)) {
    monHwPolls++;
    // A receiver that answers MON-HW with a truncated payload. The decode has
    // to refuse it rather than read past the end of the frame.
    std::vector<uint8_t> payload(monHwShort ? 20 : 56, 0);
    payload[0] = 0x11;  // noise, little endian 0x00000311
    payload[1] = 0x03;
    payload[12] = 0x2a;  // agc 42
    if (!monHwShort) {
      payload[20] = 2;  // antenna ok
      payload[24] = 7;  // jamming[0]
    }
    queueRxLocked(binaryFrame(wantClass, wantId, payload));
    return;
  }

  if (wantClass != 0x08) {
    return;
  }
  size_t payloadLength = 0;
  if (wantId == 0x07) {
    payloadLength = 72;
  } else if ((wantId == 0x06) || (wantId == 0x05)) {
    payloadLength = 40;
  } else {
    return;
  }
  std::vector<uint8_t> payload(payloadLength, 0);
  for (size_t i = 0; i < payload.size(); i++) {
    payload[i] = static_cast<uint8_t>(wantId + i);
  }
  queueRxLocked(binaryFrame(wantClass, wantId, payload));
}

void queueGpsEvent(QueueHandle_t queue) {
  {
    std::lock_guard<std::mutex> lock(gpsMutex);
    if (uartMode == "pause") {
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      rxBytes.clear();
      rxEventQueued = false;
      gpsEventQueued = false;
      gpsNextEventMillis = UINT32_MAX;
      return;
    }
    if (isTextLocked() && !textOutputtingLocked()) {
      // A part in backup mode, with its GNSS stopped, or with no supply prints
      // nothing. Look again shortly, the way a host sees the line come back.
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      gpsEventQueued = false;
      gpsNextEventMillis = Furble::Sim::clockMillis() + 100;
      m10Silent = true;
      return;
    }
    if (isTextLocked() && m10Silent) {
      m10Silent = false;
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      gpsEventQueued = false;
      gpsNextEventMillis = Furble::Sim::clockMillis() + textPeriodMsLocked();
      return;
    }
    if (isM10Locked() && !m10.outputting(Furble::Sim::clockMillis())) {
      // Standby, a stopped GNSS or no supply: the receiver prints nothing.
      // Look again shortly, the way a host sees the line come back.
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      gpsEventQueued = false;
      gpsNextEventMillis = Furble::Sim::clockMillis() + 100;
      m10Silent = true;
      return;
    }
    if (isM10Locked() && m10Silent) {
      // A receiver that has just woken or powered up prints its first epoch
      // one measurement period later, not the moment it starts.
      m10Silent = false;
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      gpsEventQueued = false;
      gpsNextEventMillis = Furble::Sim::clockMillis() + m10.periodMs();
      return;
    }
    if (fixDateAdvances) {
      fixSecond++;
      if (fixColdBursts > 0) {
        fixColdBursts--;
      }
      if (fixWalkback && (++fixWalkDay > 31)) {
        fixWalkDay = 1;
        fixWalkMonth++;
      }
      gpsStream = modernFixStream();
    }
    if (isM10Locked()) {
      gpsStream = m10Burst();
    }
    if (!receiverAnswersLocked()) {
      gpsQueue = queue;
      gpsOffset = gpsStream.size();
      rxBytes.clear();
      rxEventQueued = false;
      gpsEventQueued = false;
      gpsNextEventMillis = Furble::Sim::clockMillis();
      return;
    }
    if (fixNoisePending) {
      // Unterminated line noise must be bounded by the production evidence
      // parser and must not prevent the next '$' sentence from being seen.
      gpsStream.insert(0, 128, 'x');
      fixNoisePending = false;
    }
    gpsQueue = queue;
    gpsOffset = 0;
    rxBytes.clear();
    rxEventQueued = false;
    gpsEventQueued = true;
    gpsNextEventMillis = Furble::Sim::clockMillis();
  }
  const uart_event_t event = {.type = UART_PATTERN_DET, .size = gpsStream.size()};
  xQueueSend(queue, &event, 0);
}

}  // namespace

esp_err_t uart_driver_install(uart_port_t, int, int, int, QueueHandle_t *uart_queue, int) {
  if (uartInstallFails) {
    // The allocation path this models writes no queue handle and reports
    // ESP_FAIL, which is what esp_driver_uart returns when its internal-RAM
    // allocations fail and what a release build logs.
    return ESP_FAIL;
  }
  gpsQueue = xQueueCreate(32, sizeof(uart_event_t));
  if (uart_queue != nullptr) {
    *uart_queue = gpsQueue;
  }
  furble_sim_queue_set_reset_callback(gpsQueue, queueGpsEvent);
  queueGpsEvent(gpsQueue);
  return ESP_OK;
}

esp_err_t uart_param_config(uart_port_t, const uart_config_t *) {
  return ESP_OK;
}

esp_err_t uart_set_pin(uart_port_t, int, int, int, int) {
  return ESP_OK;
}

esp_err_t uart_enable_pattern_det_baud_intr(uart_port_t, char, int, int, int, int) {
  return ESP_OK;
}

esp_err_t uart_pattern_queue_reset(uart_port_t, int) {
  return ESP_OK;
}

esp_err_t uart_flush(uart_port_t) {
  return ESP_OK;
}

esp_err_t uart_set_baudrate(uart_port_t, uint32_t baud) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  uartBaud = baud;
  return ESP_OK;
}

int uart_read_bytes(uart_port_t, uint8_t *buffer, uint32_t length, TickType_t) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  if (gpsQueue == nullptr || buffer == nullptr || length == 0) {
    return 0;
  }
  if (!rxBytes.empty()) {
    const size_t count = uartMode == "partial" ? 1 : std::min<size_t>(length, rxBytes.size());
    for (size_t i = 0; i < count; i++) {
      buffer[i] = rxBytes.front();
      rxBytes.pop_front();
    }
    rxEventQueued = false;
    if (!rxBytes.empty()) {
      const uart_event_t event = {.type = UART_DATA, .size = rxBytes.size()};
      rxEventQueued = xQueueSend(gpsQueue, &event, 0) == pdTRUE;
    }
    return static_cast<int>(count);
  }
  if (gpsOffset >= gpsStream.size()) {
    return 0;
  }
  const size_t remaining = (gpsStream.size()) - gpsOffset;
  size_t count = std::min<size_t>(length, remaining);
  if (fixChunk != 0) {
    const uint32_t now = Furble::Sim::clockMillis();
    if (static_cast<int32_t>(now - fixChunkNext) < 0) {
      return 0;  // these bytes have not arrived off the wire yet
    }
    fixChunkNext = now + FIX_CHUNK_MS;
    if (count > fixChunk) {
      count = fixChunk;
    }
  }
  std::memcpy(buffer, gpsStream.data() + gpsOffset, count);
  gpsOffset += count;
  if (gpsOffset >= gpsStream.size()) {
    gpsEventQueued = false;
    gpsNextEventMillis = Furble::Sim::clockMillis() + gpsRatePeriodMillis();
  }
  return static_cast<int>(count);
}

void furble_sim_uart_update(void) {
  QueueHandle_t queue = nullptr;
  {
    std::lock_guard<std::mutex> lock(gpsMutex);
    // A chunked burst is delivered a chunk at a time as the bytes arrive, so
    // each one needs its own event. Without this the burst stalls half read.
    if ((fixChunk != 0) && (gpsQueue != nullptr) && (gpsOffset < gpsStream.size())
        && (static_cast<int32_t>(Furble::Sim::clockMillis() - fixChunkNext) >= 0)) {
      const uart_event_t event = {.type = UART_DATA, .size = gpsStream.size() - gpsOffset};
      xQueueSend(gpsQueue, &event, 0);
    }
    const uint32_t now = Furble::Sim::clockMillis();
    const bool due = (uartMode != "pause") && receiverAnswersLocked()
                     && (static_cast<int32_t>(now - gpsNextEventMillis) >= 0);
    if (gpsQueue != nullptr && !gpsEventQueued && rxBytes.empty() && gpsOffset >= gpsStream.size()
        && due) {
      queue = gpsQueue;
    }
  }
  if (queue != nullptr) {
    queueGpsEvent(queue);
  }
}

int uart_write_bytes(uart_port_t, const void *data, size_t length) {
  if (data == nullptr || length == 0) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(gpsMutex);
  const std::string command(static_cast<const char *>(data), length);
  uartWrites.push_back(command);
  if (uartMode == "write-error") {
    return -1;
  }
  const auto *bytes = static_cast<const uint8_t *>(data);
  if (!receiverAnswersLocked()) {
    // nothing on the port, or the driver is still probing another rate
    return static_cast<int>(length);
  }
  if (isM10Locked()) {
    // A u-blox receiver: UBX frames reach the virtual M10, and CASIC frames
    // and $PCAS sentences mean nothing to it.
    queueRxLocked(m10.receive(bytes, length, Furble::Sim::clockMillis()));
    return static_cast<int>(length);
  }
  if (isQuectelLocked()) {
    // A Quectel part answers $PAIR and $PQTM, acks with $PAIR001 and ignores
    // everything else the driver might send.
    queueRxLocked(quectel.receive(bytes, length, Furble::Sim::clockMillis()));
    return static_cast<int>(length);
  }
  if (isUnicoreLocked()) {
    // A Unicore part answers $CFG, $OK and $FAIL, and ignores an illegal
    // command outright (UC 3.2 page 31).
    queueRxLocked(unicore.receive(bytes, length, Furble::Sim::clockMillis()));
    return static_cast<int>(length);
  }
  if (receiverModel == "nmea") {
    // An NMEA-only receiver answers no binary protocol at all.
    return static_cast<int>(length);
  }
  if (command.find("PCAS03,1,0,1,1,1,0,0,0") != std::string::npos) {
    queueRxLocked(satelliteBytes());
  }
  if (length >= 10 && bytes[0] == SYNC_0 && bytes[1] == SYNC_1) {
    // a replayed assistance frame is class 0x08 arriving from the host
    if (bytes[4] == 0x08) {
      ephReplayFrames++;
    }
    if (uartMode == "timeout") {
      return static_cast<int>(length);
    }
    if (uartMode == "malformed") {
      auto malformed = binaryFrame(0x05, 0x01, {bytes[4], bytes[5], 0, 0});
      malformed.back() ^= 0xff;
      queueRxLocked(malformed);
    } else {
      queueAckLocked(bytes, uartMode != "nack");
      queuePollResponseLocked(bytes, readU16(bytes + 2));
    }
  }
  const std::string prefix = "PCAS12,";
  const size_t offset = command.find(prefix);
  if (offset != std::string::npos) {
    const size_t start = offset + prefix.size();
    const size_t end = command.find_first_not_of("0123456789", start);
    const uint32_t seconds = static_cast<uint32_t>(
        std::strtoul(command.substr(start, end - start).c_str(), nullptr, 10));
    if (seconds > 0 && gpsQueue != nullptr && !gpsEventQueued && gpsOffset >= gpsStream.size()) {
      gpsNextEventMillis = Furble::Sim::clockMillis() + seconds * 1000;
    }
  }
  return static_cast<int>(length);
}

std::vector<std::string> furble_sim_uart_writes_snapshot(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return uartWrites;
}

std::vector<std::string> furble_sim_uart_take_writes(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  std::vector<std::string> writes;
  writes.swap(uartWrites);
  return writes;
}

void furble_sim_uart_clear_writes(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  uartWrites.clear();
}

void furble_sim_uart_set_fix_chunk(size_t bytes) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  fixChunk = bytes;
}

void furble_sim_uart_set_noise(bool enabled) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  fixNoisePending = enabled;
}

uint32_t furble_sim_uart_fix_second(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return fixSecond;
}

void furble_sim_uart_set_stationary(bool stationary) {
  const std::lock_guard<std::mutex> lock(gpsMutex);
  gpsStationary = stationary;
  // The fix burst is a single buffer now, so choosing the stationary track
  // swaps the buffer rather than switching a pointer at read time. Both canned
  // tracks are the same length, which the static_assert above holds.
  fixDateAdvances = false;
  gpsStream.assign(gpsSentences(), sizeof(gpsData) - 1);
  gpsOffset = gpsStream.size();
  gpsEventQueued = false;
  fixChunkNext = Furble::Sim::clockMillis();
  gpsNextEventMillis = Furble::Sim::clockMillis();
}

void furble_sim_uart_set_fix_date(const char *name) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  fixDateAdvances = false;
  fixDay = "06";
  fixColdBursts = 0;
  fixRmcCorrupt = false;
  fixRmcEmpty = false;
  fixWalkback = false;
  if ((name != nullptr) && (std::string(name) == "emptyrmc")) {
    // A receiver that has not fixed yet: the RMC is well formed and its
    // checksum passes, but every field including the date is empty.
    fixRmcEmpty = true;
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "walkback")) {
    // The date walks a day per burst from 1 August, more than a month before any
    // capture this scenario takes, so the bound has to stop it before it
    // arrives.
    fixWalkback = true;
    fixWalkDay = 1;
    fixWalkMonth = 8;
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "badrmc")) {
    // Every RMC arrives with a broken checksum. The parser commits no date from
    // it, so the ephemeris arm must never commit either.
    fixRmcCorrupt = true;
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "coldstart")) {
    // The modern burst, but the receiver spends its first few seconds reporting
    // a clock a quarter hour behind on the same day, as a cold unit does before
    // it decodes TOW. Same day on purpose: a date a day behind is the easy case
    // and it hid a bug where re-entry needed a new calendar date.
    fixColdBursts = FIX_COLD_BURSTS;
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "stale")) {
    fixDay = "13";
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "nodate")) {
    // GGA only, with a ticking clock. It carries a position and a time but no
    // date, so the parser keeps whatever date the previous session left it
    // with. That is a receiver with RMC pruned, and it is the case where the
    // cache age can never be established. The clock has to tick: a frozen one
    // would let a rule that keys off the time pass for the wrong reason.
    fixDay = nullptr;
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else if ((name != nullptr) && (std::string(name) == "modern")) {
    fixDateAdvances = true;
    gpsStream = modernFixStream();
  } else {
    gpsStream.assign(gpsData, sizeof(gpsData) - 1);
  }
  gpsOffset = gpsStream.size();
  // Discard only the old NMEA burst. CASIC responses in rxBytes are a separate
  // queue and remain available to the GPS task.
  gpsEventQueued = false;
  fixChunkNext = Furble::Sim::clockMillis();
  gpsNextEventMillis = Furble::Sim::clockMillis();
}

void furble_sim_uart_set_model(const char *model,
                               bool vbckp,
                               bool flash,
                               bool hot,
                               uint32_t unknownKey,
                               bool unresolved) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  receiverModel = (model == nullptr) ? "casic" : model;
  if (isQuectelLocked()) {
    quectelOptions.backup = vbckp;
    quectel.reset(quectelOptions, Furble::Sim::clockMillis());
    if (!railOn) {
      quectel.setPower(false, Furble::Sim::clockMillis());
    }
    fixDateAdvances = true;
    gpsStream = modernFixStream();
    gpsOffset = gpsStream.size();
  } else if (isUnicoreLocked()) {
    unicore.reset(unicoreOptions, Furble::Sim::clockMillis());
    if (!railOn) {
      unicore.setPower(false, Furble::Sim::clockMillis());
    }
    fixDateAdvances = true;
    gpsStream = modernFixStream();
    gpsOffset = gpsStream.size();
  }
  if (isM10Locked()) {
    m10Options.vbckp = vbckp;
    m10Options.flash = flash;
    m10Options.hot = hot;
    m10Options.unknownKey = unknownKey;
    m10Options.unresolved = unresolved;
    const bool dual = receiverModel == "f10" || receiverModel == "f10-unnamed";
    // f10-unnamed is the same firmware and the same L5 key set behind a module
    // string capsFromVersion does not match, which is the case the capability
    // probe has to settle on its own.
    m10Options.module = (receiverModel == "f10")           ? "NEO-F10N"
                        : (receiverModel == "f10-unnamed") ? "NEO-F10X"
                        : (receiverModel == "m10-mia")     ? "MIA-M10Q"
                                                           : "MAX-M10S";
    // The dual-band firmware implements the four L5 keys, has no CFG-PM group
    // and no GLONASS key (F10 IFD UBX-23002975 R02, 4.9.20 pages 158 and 159;
    // NEO-F10N integration manual UBXDOC-963802114-12193 R04, appendix
    // migration table, page 64). The probe is what discovers the difference.
    m10Options.bands = dual ? static_cast<uint8_t>(Furble::Ubx::BAND_L1 | Furble::Ubx::BAND_L5)
                            : Furble::Ubx::BAND_L1;
    m10.reset(m10Options, Furble::Sim::clockMillis());
    if (!railOn) {
      m10.setPower(false, Furble::Sim::clockMillis());
    }
    // The M10 clock ticks on its own, like the "modern" fixture.
    fixDateAdvances = true;
    gpsStream = m10Burst();
    gpsOffset = gpsStream.size();
  }
}

bool furble_sim_uart_gps_backup(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  if (isM10Locked()) {
    return m10Options.vbckp;
  }
  // A Quectel part keeps its RAM across a rail cut only with a backup domain,
  // so this is the flag the save-on-shutdown path reads there too.
  return isQuectelLocked() && quectelOptions.backup;
}

void furble_sim_uart_set_text_variant(bool noFixRate,
                                      bool noSearch,
                                      bool lc76g,
                                      bool noFlash,
                                      bool silent,
                                      bool qzssStuck,
                                      bool saveDropsSys) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  quectelOptions.noFixRate = noFixRate;
  quectelOptions.noSearchMode = noSearch;
  quectelOptions.qzssStuck = qzssStuck;
  unicoreOptions.saveDropsSys = saveDropsSys;
  // An LC76G version string selects the Q76 search-mode and navigation tables
  // in the model, as the string selects them in the driver.
  quectelOptions.version =
      lc76g ? "LC76GABNR02A01S" : Furble::Sim::VirtualQuectel::Options().version;
  unicoreOptions.flash = !noFlash;
  unicoreOptions.silent = silent;
  if (isQuectelLocked()) {
    quectel.reset(quectelOptions, Furble::Sim::clockMillis());
    if (!railOn) {
      quectel.setPower(false, Furble::Sim::clockMillis());
    }
  } else if (isUnicoreLocked()) {
    unicore.reset(unicoreOptions, Furble::Sim::clockMillis());
    if (!railOn) {
      unicore.setPower(false, Furble::Sim::clockMillis());
    }
  }
}

bool furble_sim_uart_rail_on(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return railOn;
}

void furble_sim_uart_set_rail(bool on) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  // The hardware model owns the switched 5 V output and reports the read-back,
  // so this is the receiver's view of that answer and not a second authority.
  // A rail the board cannot switch, or a cut the PMIC refuses, arrives here
  // already resolved.
  railOn = on;
  if (isM10Locked()) {
    m10.setPower(on, Furble::Sim::clockMillis());
  } else if (isQuectelLocked()) {
    quectel.setPower(on, Furble::Sim::clockMillis());
  } else if (isUnicoreLocked()) {
    unicore.setPower(on, Furble::Sim::clockMillis());
  }
}

std::string furble_sim_m10_query(const std::string &key) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  const uint32_t now = Furble::Sim::clockMillis();
  if (key == "model") {
    return receiverModel;
  }
  if (!isM10Locked()) {
    return "";
  }
  m10.tick(now);
  if (key == "state") {
    return Furble::Sim::VirtualM10::stateName(m10.state());
  }
  if (key == "start") {
    return m10.startName();
  }
  if (key == "fixed") {
    return m10.fixed(now) ? "1" : "0";
  }
  if (key == "avg_ua") {
    return std::to_string(m10.averageMicroamps(now));
  }
  if (key == "period_ms") {
    return std::to_string(m10.periodMs());
  }
  const std::pair<const char *, uint32_t> counters[] = {
      {"valsets",      m10.valsets    },
      {"naks",         m10.naks       },
      {"valgets",      m10.valgets    },
      {"pmreqs",       m10.pmreqs     },
      {"sos_creates",  m10.sosCreates },
      {"sos_polls",    m10.sosPolls   },
      {"monver_polls", m10.monVerPolls},
      {"resets",       m10.resets     },
      {"cold_starts",  m10.coldStarts },
      {"warm_starts",  m10.warmStarts },
      {"hot_starts",   m10.hotStarts  },
      {"uart_wakes",   m10.uartWakes  },
  };
  for (const auto &counter : counters) {
    if (key == counter.first) {
      return std::to_string(counter.second);
    }
  }
  // ram.<hex key> and bbr.<hex key> read the configuration database.
  const bool ram = key.rfind("ram.", 0) == 0;
  if (ram || (key.rfind("bbr.", 0) == 0)) {
    const uint32_t id = static_cast<uint32_t>(std::strtoul(key.c_str() + 4, nullptr, 16));
    if (!ram && !m10.hasBbr(id)) {
      return "unset";
    }
    return std::to_string(m10.value(id));
  }
  return "";
}

/**
 * Virtual Quectel and Unicore observability, the text twin of
 * furble_sim_m10_query. Keys are "<field>" with the dialect selected by the
 * model on the port.
 */
bool furble_sim_text_action(const std::string &name) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  const uint32_t now = Furble::Sim::clockMillis();
  const bool quectelOn = isQuectelLocked();
  if (!quectelOn && !isUnicoreLocked()) {
    return false;
  }
  if (name == "gps-text-mute" || name == "gps-text-unmute") {
    textMuted = (name == "gps-text-mute");
  } else if (name == "gps-text-deaf" || name == "gps-text-hear") {
    const bool deaf = (name == "gps-text-deaf");
    quectel.deaf = deaf;
    unicore.deaf = deaf;
  } else if (name == "gps-text-reboot") {
    if (quectelOn) {
      quectel.reboot(now);
    } else {
      unicore.reboot(now);
    }
  } else if (name == "gps-text-swap") {
    if (quectelOn) {
      quectel.swap();
    } else {
      unicore.swap();
    }
  } else {
    return false;
  }
  return true;
}

std::string furble_sim_text_query(const std::string &key) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  const uint32_t now = Furble::Sim::clockMillis();
  if (key == "model") {
    return receiverModel;
  }
  if (isQuectelLocked()) {
    quectel.tick(now);
    if (key == "state") {
      return Furble::Sim::VirtualQuectel::stateName(quectel.state());
    }
    if (key == "sleeping") {
      return quectel.sleeping(now) ? "1" : "0";
    }
    if (key == "gnss_off") {
      return quectel.gnssOff() ? "1" : "0";
    }
    if (key == "saved") {
      return quectel.saved() ? "1" : "0";
    }
    if (key == "rate_ms") {
      return std::to_string(quectel.settings().rate_ms);
    }
    if (key == "version") {
      return quectel.model();
    }
    if (key == "fw") {
      // one token for the scenario parser, as m10.firmware does
      std::string out = quectel.firmware();
      std::replace(out.begin(), out.end(), ' ', '_');
      return out;
    }
    if (key == "standby_s") {
      return std::to_string(quectel.standbyS);
    }
    if (key == "sentence") {
      // the ten PAIR062 rates as one token, in type order
      std::string out;
      for (const uint8_t rate : quectel.settings().sentence) {
        out += std::to_string(rate);
      }
      return out;
    }
    const std::pair<const char *, uint32_t> counters[] = {
        {"commands",     quectel.commands   },
        {"acks",         quectel.acks       },
        {"naks",         quectel.naks       },
        {"unsupported",  quectel.unsupported},
        {"bad_checksum", quectel.badChecksum},
        {"saves",        quectel.saves      },
        {"backups",      quectel.backups    },
        {"restarts",     quectel.restarts   },
        {"power_ons",    quectel.powerOns   },
        {"reboots",      quectel.reboots    },
        {"unknown",      quectel.unknown    },
    };
    for (const auto &counter : counters) {
      if (key == counter.first) {
        return std::to_string(counter.second);
      }
    }
    if (key == "gnss") {
      // the search-mode flags as one token: GPS, GLONASS, Galileo, BDS, QZSS, SBAS
      const auto &s = quectel.settings();
      std::string out;
      out += s.gps ? '1' : '0';
      out += s.glonass ? '1' : '0';
      out += s.galileo ? '1' : '0';
      out += s.bds ? '1' : '0';
      out += s.qzss ? '1' : '0';
      out += s.sbas ? '1' : '0';
      return out;
    }
    return "";
  }
  if (isUnicoreLocked()) {
    unicore.tick(now);
    if (key == "state") {
      return Furble::Sim::VirtualUnicore::stateName(unicore.state());
    }
    if (key == "saved") {
      return unicore.saved() ? "1" : "0";
    }
    if (key == "rate_ms") {
      return std::to_string(unicore.settings().rate_ms);
    }
    if (key == "version") {
      std::string out = unicore.model();
      std::replace(out.begin(), out.end(), ' ', '_');
      return out;
    }
    if (key == "fw") {
      return unicore.firmware();
    }
    if (key == "sys") {
      char text[16];
      std::snprintf(text, sizeof(text), "h%lx", static_cast<unsigned long>(unicore.settings().sys));
      return text;
    }
    if (key == "dyn") {
      // CFGDYN DynModel: 0 portable, 1 static (UC 3.3 Table 3-41, page 58)
      return std::to_string(unicore.settings().dyn);
    }
    if (key == "sentence") {
      std::string out;
      for (const uint8_t rate : unicore.settings().sentence) {
        out += std::to_string(rate);
      }
      return out;
    }
    const std::pair<const char *, uint32_t> counters[] = {
        {"commands",     unicore.commands   },
        {"acks",         unicore.acks       },
        {"fails",        unicore.fails      },
        {"bad_checksum", unicore.badChecksum},
        {"saves",        unicore.saves      },
        {"resets",       unicore.resets     },
        {"early_cuts",   unicore.earlyCuts  },
        {"unknown",      unicore.unknown    },
    };
    for (const auto &counter : counters) {
      if (key == counter.first) {
        return std::to_string(counter.second);
      }
    }
    return "";
  }
  return "";
}

void furble_sim_uart_set_receiver(uint32_t baud, bool present) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  receiverBaud = baud;
  receiverPresent = present;
}

void furble_sim_uart_set_monhw_short(bool shortFrame) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  monHwShort = shortFrame;
}

void furble_sim_uart_set_satellite_fixture(const char *name) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  satelliteFixture = (name == nullptr) ? "default" : name;
}

uint32_t furble_sim_uart_baud(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return uartBaud;
}

uint32_t furble_sim_uart_eph_replay_frames(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return ephReplayFrames;
}

uint32_t furble_sim_uart_monhw_polls(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return monHwPolls;
}

bool furble_sim_uart_rx_pending(void) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  return !rxBytes.empty() || rxEventQueued || gpsEventQueued || (gpsOffset < gpsStream.size());
}

void furble_sim_uart_set_install_failure(bool fail) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  uartInstallFails = fail;
}

void furble_sim_uart_set_mode(const char *mode) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  uartMode = mode == nullptr ? "ack" : mode;
  if (uartMode == "pause") {
    gpsNextEventMillis = UINT32_MAX;
  } else if (gpsQueue != nullptr && rxBytes.empty() && gpsOffset >= gpsStream.size()) {
    gpsNextEventMillis = Furble::Sim::clockMillis();
  }
}

void furble_sim_uart_inject_event(const char *eventName) {
  std::lock_guard<std::mutex> lock(gpsMutex);
  if (gpsQueue == nullptr || eventName == nullptr) {
    return;
  }
  static const std::array<std::pair<const char *, uart_event_type_t>, 7> events = {
      {
       {"data", UART_DATA},
       {"fifo", UART_FIFO_OVF},
       {"buffer", UART_BUFFER_FULL},
       {"break", UART_BREAK},
       {"parity", UART_PARITY_ERR},
       {"frame", UART_FRAME_ERR},
       {"pattern", UART_PATTERN_DET},
       }
  };
  for (const auto &entry : events) {
    if (entry.first == std::string(eventName)) {
      const uart_event_t event = {.type = entry.second, .size = 0};
      xQueueSend(gpsQueue, &event, 0);
      return;
    }
  }
}

esp_err_t uart_wait_tx_done(uart_port_t, TickType_t) {
  return ESP_OK;
}
