/*
 * The vendor text backends of the GPS driver: Quectel $PAIR and $PQTM, Unicore
 * $CFG. The protocol itself is the pure code in lib/furble/protocol/GpsText,
 * GpsQuectel and GpsUnicore; plans/388-gnss-vendor-text.md cites the
 * Quectel and Unicore documents for every command, and
 * docs/protocols/gnss-quectel-pair.md and docs/protocols/gnss-unicore-cfg.md
 * hold the tables.
 *
 * The split with src/FurbleGPSUbx.cpp is the same one the UBX backend uses: the
 * codec decides what to send and how a reply reads, and this file owns the UART
 * writes, the one-command-in-flight queue, and the settings the plan is built
 * from.
 *
 * FURBLE_GPS_TEXT turns the backend off for a build that has no room for it:
 * the seam, both dialects and this file cost about 20 KB of flash, and the Core
 * debug profile's 1,740,800 byte OTA slot cannot take it. Off means the stubs
 * below, no allocation, and the NMEA path unchanged; every other build keeps
 * the backend. plans/388-gnss-vendor-text.md section 9 records the measurement.
 */
#include <algorithm>
#include <array>
#include <memory>
#include <string>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "FurbleGPS.h"
#include "FurblePlatform.h"
#include "FurbleSettings.h"
#include "FurbleTypes.h"

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT

namespace Furble {

namespace {

/** The GpsText::Op a plugin reports, clamped into the status byte. */
uint8_t opByte(GpsText::Op op) {
  return static_cast<uint8_t>(op);
}

uint8_t verdictByte(GpsText::Verdict verdict) {
  return static_cast<uint8_t>(verdict);
}

/** Has the tick passed target? Wrap safe, as the cycle's own tickReached(). */
bool reached(uint32_t now, uint32_t target) {
  return static_cast<int32_t>(now - target) >= 0;
}

}  // namespace

GpsText::Dialect GPS::textIdentity(void) const {
  return static_cast<GpsText::Dialect>(m_TextIdentity.load());
}

bool GPS::ensureTextState(void) {
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  if (m_TextState == nullptr) {
    // enable() calls this before the UART task can reach a text path. Every
    // board aborts on a failed allocation (CONFIG_HEAP_ABORT_WHEN_ALLOCATION_
    // FAILS), so the gate is the only refusal there is: the state's size plus
    // headroom in one internal block, or the backends stay off. The allocation
    // goes straight into an owner, so the only raw pointer is the singleton
    // member that freeTextState() hands back to one.
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (largest < (sizeof(text_state_t) + TEXT_STATE_HEADROOM)) {
      ESP_LOGE(LOG_TAG,
               "GPS text backend needs %u internal bytes, %u free; the text backends stay off",
               static_cast<unsigned>(sizeof(text_state_t) + TEXT_STATE_HEADROOM),
               static_cast<unsigned>(largest));
      return false;
    }
    m_TextState = std::make_unique<text_state_t>().release();
  }
  return true;
}

void GPS::freeTextState(void) {
  std::unique_ptr<text_state_t> state;
  {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    state.reset(m_TextState);
    m_TextState = nullptr;
  }
  // Outside the lock: the destructor may run while a reader waits, and a reader
  // that already copied the pointer cannot exist here, because disable() holds
  // the service mutex and the only other reader takes this mutex.
}

void GPS::resetText(void) {
  m_TextIdentity.store(static_cast<uint8_t>(GpsText::Dialect::NONE));
  if (m_TextState == nullptr) {
    return;
  }
  text().session.clear();
  text().stopped = false;
  text().save_session.clear();
  text().save_queue.clear();
  text().save_next = 0;
  text().save_refused = false;
  text().save_hold = false;
  // a new identification may be a new receiver: what it runs and holds is unknown
  text().ledger.reset();
  text().restarted.store(false);
  text().check = GpsText::Check();
  text().check_ok = false;
  text().save_aborted = false;
  text().save_wait = false;
  text().wake_identify = false;
  text().retry_armed = false;
  text().retries = 0;
  textResetBounds();
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status = {};
}

void GPS::textResetBounds(void) {
  text().check_misses = 0;
  text().check_distrusted = false;
  text().save_unverified = false;
  text().save_misses = 0;
  text().save_distrusted = false;
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status.readback_off = false;
  text().status.flash_off = false;
}

GPS::text_status_t GPS::getTextStatus(void) const {
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  if (m_TextState == nullptr) {
    return text_status_t();
  }
  return m_TextState->status;
}

bool GPS::sendText(const GpsText::Command &command) {
  {
    // A console restart reaches here off the GPS task, so the pointer is read
    // under the mutex disable() frees it under.
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    if (m_TextState == nullptr) {
      // no allocation, no text backend: the receiver keeps the NMEA path
      return false;
    }
  }
  const std::string frame = GpsText::frame(command.body);
  if (frame.empty()) {
    ESP_LOGW(LOG_TAG, "GPS text command %s has no frame", GpsText::opName(command.op));
    return false;
  }
  const std::lock_guard<std::mutex> lock(m_TxMutex);
  const int written = uart_write_bytes(m_UART, frame.data(), frame.size());
  uart_wait_tx_done(m_UART, pdMS_TO_TICKS(TX_MS));
  if (written != static_cast<int>(frame.size())) {
    ESP_LOGE(LOG_TAG, "GPS text write failed: %d of %u", written,
             static_cast<unsigned>(frame.size()));
    return false;
  }
  return true;
}

void GPS::sendIdentifyProbes(void) {
  // Three probes in one window: a receiver answers the one it implements and
  // ignores the rest. Sent together so the NMEA fallback costs the same two
  // seconds it always did, rather than one window per vendor.
  sendUbx(Ubx::pollMonVer());
  sendText(Quectel::verNo());
  sendText(Unicore::productInfo());
}

void GPS::serviceText(const uint8_t *data, size_t length) {
  if (m_TextState == nullptr) {
    return;
  }
  GpsText::Line line;
  if (!GpsText::parse(reinterpret_cast<const char *>(data), length, line)) {
    return;
  }
  if (!line.checksum_ok) {
    // A corrupt line is dropped rather than half believed: the retry covers a
    // lost acknowledgement, and a broken line may never identify a receiver.
    ESP_LOGW(LOG_TAG, "GPS vendor reply %s failed its checksum", line.name.c_str());
    return;
  }
  if (!m_ConfigSettle.open(Platform::getInstance().tick()) && GpsText::windowed(line)) {
    // A Unicore $OK names no command (UC 3.2 page 30), so one that arrives
    // after its command failed would be credited to the next one. The window
    // is armed by that failure and this drops what falls inside it.
    ESP_LOGW(LOG_TAG, "GPS vendor reply %s arrived inside the settle window", line.name.c_str());
    return;
  }

  bool identified = false;
  GpsText::Dialect identity = GpsText::Dialect::NONE;
  std::string model;
  std::string firmware;
  if ((line.dialect == GpsText::Dialect::QUECTEL) && (line.name == "PQTMVERNO")) {
    // $PQTMVERNO,<VerStr>,<BuildDate>,<BuildTime> (Q76 2.4.5 page 100). An
    // ERROR reply is still a Quectel answer.
    if (!line.fields.empty() && (line.fields[0] != "ERROR")) {
      model = line.fields[0];
      if (line.fields.size() >= 3) {
        firmware = line.fields[1] + " " + line.fields[2];
      }
    } else if (!line.fields.empty()) {
      model = "error";
    }
    identified = !line.fields.empty();
    identity = GpsText::Dialect::QUECTEL;
  } else if ((line.dialect == GpsText::Dialect::UNICORE) && (line.name == "PDTINFO")) {
    // $PDTINFO,<pdtName>,<config>,<hwVer>,<fwVer>,<PN>,<SN> (UC 3.2 Table 3-2,
    // page 26).
    if (line.fields.size() >= 4) {
      model = line.fields[0] + " " + line.fields[1];
      firmware = line.fields[3];
    } else if (!line.fields.empty()) {
      model = line.fields[0];
    }
    identified = true;
    identity = GpsText::Dialect::UNICORE;
  } else if (line.dialect == GpsText::Dialect::NONE) {
    return;
  }

  if (identified) {
    std::string previous;
    {
      const std::lock_guard<std::mutex> lock(m_TextMutex);
      previous = text().status.model;
      text().status.have_version = !model.empty();
      text().status.model = model;
      text().status.firmware = firmware;
    }
    const backend_t current = getBackend();
    if (!previous.empty() && (previous != model)
        && ((current == backend_t::QUECTEL) || (current == backend_t::UNICORE))) {
      // The read a wake queued names another part: what it runs and what its
      // flash holds are unknown, so the plan goes out in full.
      ESP_LOGW(LOG_TAG, "GPS receiver changed from %s to %s, configuring it again",
               previous.c_str(), model.c_str());
      text().ledger.reset();
      // the bounds were learned on the other part
      textResetBounds();
      textReconfigure();
    }
    m_TextIdentity.store(static_cast<uint8_t>(identity));
    if (!model.empty()) {
      ESP_LOGI(LOG_TAG, "GPS %s receiver: %s %s",
               (identity == GpsText::Dialect::QUECTEL) ? "Quectel" : "Unicore", model.c_str(),
               firmware.c_str());
    }
    if (getBackend() == backend_t::NMEA) {
      // A late answer after detection gave up. The receiver is what it is, so
      // configure it as that backend; the CASIC frames it got were ignored.
      m_Backend.store(static_cast<uint8_t>(
          (identity == GpsText::Dialect::QUECTEL) ? backend_t::QUECTEL : backend_t::UNICORE));
      {
        // Only the character count: a whole snapshot here would sit on the
        // deepest GPS task path.
        const std::lock_guard<std::mutex> lock(m_GPSMutex);
        m_ConfigChars = m_GPS.charsProcessed();
      }
      m_ConfigStart = Platform::getInstance().tick();
      m_ConfigPending = true;
      return;
    }
  }

  const GpsText::Verdict verdict = text().session.accept(line);
  const GpsText::Command &asked = text().session.command();
  if ((verdict == GpsText::Verdict::ACKED) && asked.check) {
    if (textCheckOutcome(GpsText::checkMatches(text().check, line), false, true)) {
      textCheckFailed();
    }
  } else if ((verdict == GpsText::Verdict::ACKED) && asked.query && (asked.ack == "CFGSYS")) {
    uint32_t current = 0;
    if (Unicore::parseSystem(line, current)) {
      // The receiver's own CFGSYS mask is in, so the write can keep the bands
      // furble has no setting for. It goes to the front of the queue, so it is
      // the next command and the reset it causes comes before the rest of the
      // plan (UC 3.3 page 44).
      enqueueTextConfig(Unicore::system(text().sys_gnss, current), true);
    } else {
      textConfigFinished(true, false, asked.op, GpsText::Verdict::BAD_REPLY);
    }
  }
  if (verdict != GpsText::Verdict::NONE) {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    text().status.last_op = opByte(text().session.command().op);
    text().status.last_verdict = verdictByte(verdict);
    if (verdict == GpsText::Verdict::ACKED) {
      text().status.acks++;
    } else if (GpsText::refused(verdict)) {
      // a "being processed" answer is neither an acknowledgement nor a refusal
      text().status.naks++;
    }
    // The line belongs to the configuration session, so it does not also go to
    // the save session: one bare $OK must not be counted twice.
    return;
  }
  if (text().save_session.active()) {
    textSaveLine(line);
  }
}

void GPS::textSaveLine(const GpsText::Line &line) {
  const GpsText::Verdict saved = text().save_session.accept(line);
  if (saved != GpsText::Verdict::ACKED) {
    return;
  }
  if (text().save_session.command().check) {
    text().check_ok = GpsText::checkMatches(text().check, line);
  }
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status.acks++;
}

GpsText::Request GPS::textRequest(bool sentences) const {
  GpsText::Request request = {};
  const uint8_t rate = Settings::load<Settings::GPS_RATE>();
  request.rate_ms = (rate < RATE_MS.size()) ? RATE_MS[rate] : 0;

  const uint8_t gnss = Settings::load<Settings::GPS_GNSS>();
  const uint8_t constellation = Settings::load<Settings::GPS_CONSTEL>();
  if ((gnss != 0) && (gnss <= GpsText::GNSS_ALL)) {
    request.gnss = gnss;
    request.gnss_set = GpsText::GNSS_ALL;
  } else if ((constellation > 0) && (constellation <= CONSTELLATION_MAX)) {
    // One mask, one mapping: the CASIC constellation value is the same three
    // low bits the UBX planner maps, and the mask values are shared with it.
    request.gnss = Ubx::gnssFromConstellation(constellation);
    request.gnss_set = GpsText::GNSS_ALL;
  }
  request.psm = Settings::load<Settings::GPS_PSM>();
  request.duty_s = m_DutySeconds;
  request.platform = Settings::load<Settings::GPS_PLATFORM>();
  if (getBackend() == backend_t::QUECTEL) {
    // the PQTMVERNO answer names the module, and with it the document
    request.q29 = Quectel::q29Model(getTextStatus().model);
  }
  if (sentences && Settings::load<Settings::GPS_NMEA>()) {
    // The setting is "cut the receiver down", so off means leave the sentence
    // set alone, exactly as the CASIC path sends no $PCAS03 then. A receiver
    // that a previous session pruned stays pruned until it is power cycled,
    // which is the behaviour the CASIC path already has.
    request.sentences_set = true;
    request.sentences = GpsText::SentenceSet::PRUNE;
  }
  return request;
}

void GPS::publishTextPlan(const GpsText::Request &request,
                          uint16_t rate_ms,
                          uint8_t gnss,
                          bool gnss_refused,
                          bool sbas,
                          bool sbas_refused,
                          uint8_t platform,
                          bool platform_refused,
                          bool rate_refused,
                          bool psm_refused) {
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status.configured = true;
  text().status.rate_ms = rate_ms;
  text().status.gnss = gnss;
  text().status.gnss_refused = gnss_refused;
  text().status.sbas = sbas;
  text().status.sbas_refused = sbas_refused;
  text().status.platform = platform;
  text().status.platform_refused = platform_refused;
  text().status.rate_refused = rate_refused;
  text().status.psm_refused = psm_refused;
  text().status.sentences_set = request.sentences_set;
  text().status.sentences = static_cast<uint8_t>(request.sentences);
}

void GPS::enqueueTextConfig(const GpsText::Command &command, bool front) {
  size_t status_index;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    if (m_ConfigStatusCount >= MAX_CONFIG_COMMANDS) {
      ESP_LOGE(LOG_TAG, "GPS configuration queue is full, %s dropped", GpsText::opName(command.op));
      return;
    }
    status_index = m_ConfigStatusCount++;
    // The status record keeps the class and message columns for a binary
    // command. A text command has neither, so the operation fills the message
    // column and the class stays zero.
    m_ConfigStatus[status_index] = {
        0,
        opByte(command.op),
        CONFIG_QUEUED,
        0,
    };
  }

  binary_command_t entry = {};
  entry.status_index = status_index;
  entry.text = true;
  entry.text_command = command;
  if (front) {
    m_ConfigQueue.push_front(std::move(entry));
  } else {
    m_ConfigQueue.push_back(std::move(entry));
  }
}

GpsText::Ledger::Begin GPS::textBeginPlan(uint32_t fingerprint, const GpsText::Check &check) {
  const bool busy = m_ConfigInFlight.has_value() || !m_ConfigQueue.empty();
  text().check = check;
  if (!check.valid() && !busy) {
    // A plan with nothing to read back is never trusted to be running: it is
    // sent on every pass and never saved.
    text().ledger.forget();
  }
  const GpsText::Ledger::Begin begin = text().ledger.begin(fingerprint, busy);
  if (begin == GpsText::Ledger::Begin::KEEP) {
    // the same plan is already going out: clearing it would drop the rest of
    // its commands and the answer to the one in flight
    return begin;
  }
  m_ConfigQueue.clear();
  m_ConfigInFlight.reset();
  text().session.clear();
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    m_ConfigStatusCount = 0;
  }
  if ((begin == GpsText::Ledger::Begin::SKIP) && !text().check_distrusted) {
    // A rail wake boots the receiver from the flash this plan was saved to, so
    // it should run it, and resending would cost a PAIR066 or CFGSYS reboot
    // (Q76 2.3.15 page 43, UC 3.3 page 44) on every wake. A part that
    // rebooted, browned out or was swapped would not, so one read confirms it
    // first; a mismatch or no answer sends the plan (textCheckFailed()). Once
    // the read-back is distrusted the skip stands on the save alone.
    ESP_LOGD(LOG_TAG, "GPS receiver should run this configuration, reading it back");
    enqueueTextConfig(check.read);
  }
  return begin;
}

void GPS::textConfigFinished(bool sysRead, bool check, GpsText::Op op, GpsText::Verdict verdict) {
  if (check) {
    // A read-back that is not answered proves nothing: send the plan, unless
    // the read-back is no longer trusted.
    if ((verdict != GpsText::Verdict::ACKED)
        && textCheckOutcome(false, GpsText::settled(verdict), true)) {
      textCheckFailed();
    }
    return;
  }
  // A CFGSYS read that was not answered with a mask leaves the constellation
  // write unsent, so the receiver does not run the plan either. The plan counts
  // only once the queue has drained, every command answered definitely.
  const bool gnssLost = sysRead && (verdict != GpsText::Verdict::ACKED);
  const bool refusedHere =
      (verdict != GpsText::Verdict::ACKED)
      && (GpsText::settled(verdict) || (verdict == GpsText::Verdict::BAD_REPLY));
  if (text().check.valid() && (op == text().check.read.op) && refusedHere) {
    // The receiver refused the very value the read-back compares, or answered
    // the mask read with no mask, so it runs its own value and no read will
    // ever match the plan. A command that went unanswered says nothing.
    textDistrustCheck("the receiver refused the value it checks");
  }
  const GpsText::Ledger::Drain drain =
      text().ledger.finished(verdict, gnssLost, m_ConfigQueue.empty());
  if (gnssLost) {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    text().status.gnss_refused = true;
  }
  if (drain == GpsText::Ledger::Drain::CLEAN) {
    text().retries = 0;
    text().retry_armed = false;
  } else if ((drain == GpsText::Ledger::Drain::SPOILED) && (text().retries < TEXT_RETRY_MAX)) {
    // An unanswered plan is not given up on: a duty wake resends it anyway,
    // and in continuous mode this is the only thing that will.
    text().retry_at = Platform::getInstance().tick() + (TEXT_RETRY_MS << text().retries);
    text().retry_armed = true;
  }
}

void GPS::textForget(void) {
  if (m_TextState != nullptr) {
    text().ledger.forget();
  }
}

bool GPS::textCheckOutcome(bool matched, bool refused, bool skip) {
  if (skip && text().save_unverified) {
    // The first read after a save: does the flash keep what the read checks?
    text().save_unverified = false;
    if (matched) {
      text().save_misses = 0;
    } else if ((++text().save_misses >= TEXT_SAVE_MISS_MAX) && !text().save_distrusted) {
      text().save_distrusted = true;
      ESP_LOGW(LOG_TAG,
               "GPS receiver did not keep its saved configuration over a rail cut, no further "
               "saves this session");
      const std::lock_guard<std::mutex> lock(m_TextMutex);
      text().status.flash_off = true;
    }
  }
  if (matched) {
    text().check_misses = 0;
    return false;
  }
  if (refused) {
    // the receiver has no such read, or not in this mode
    textDistrustCheck("the receiver refused the read-back");
  } else if (++text().check_misses >= TEXT_CHECK_MISS_MAX) {
    textDistrustCheck("the read-back did not match twice in a row");
  }
  return !text().check_distrusted;
}

void GPS::textDistrustCheck(const char *why) {
  if (text().check_distrusted) {
    return;
  }
  text().check_distrusted = true;
  ESP_LOGW(LOG_TAG, "GPS configuration read-back is off for this session: %s", why);
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status.readback_off = true;
}

void GPS::textCheckFailed(void) {
  ESP_LOGW(LOG_TAG, "GPS receiver does not run the configuration it was given, sending it again");
  // Neither what it runs nor what its flash holds is the plan: a part that
  // booted from its flash into something else has something else saved.
  text().ledger.reset();
  textReconfigure();
}

void GPS::textReconfigure(void) {
  {
    // only the character count, as the late identification path takes it
    const std::lock_guard<std::mutex> lock(m_GPSMutex);
    m_ConfigChars = m_GPS.charsProcessed();
  }
  m_ConfigStart = Platform::getInstance().tick();
  m_ConfigPending = true;
}

void GPS::textQueueIdentify(const GpsText::Command &identify) {
  if (!text().wake_identify) {
    return;
  }
  // A rail wake or a retry may find another unit on the port. The read goes
  // first; a different answer resets the ledger (serviceText()).
  text().wake_identify = false;
  enqueueTextConfig(identify, true);
}

void GPS::configureQuectel(void) {
  if (m_TextState == nullptr) {
    return;
  }
  const GpsText::Request request = textRequest(true);
  const Quectel::Plan plan = Quectel::plan(request);
  if (plan.gnss_refused) {
    ESP_LOGW(LOG_TAG,
             "GPS constellation mask 0x%02x is not a documented Quectel combination, left alone",
             plan.gnss);
  }
  if (plan.sbas_refused) {
    ESP_LOGW(LOG_TAG, "GPS SBAS is not supported in Quectel fitness mode, left alone");
  }
  if (plan.platform_refused) {
    ESP_LOGW(LOG_TAG, "GPS platform setting has no Quectel navigation mode, left alone");
  }
  if (plan.rate_refused) {
    ESP_LOGW(LOG_TAG, "GPS rate is outside PAIR050's 100 to 1000 ms, left alone");
  }
  // GPS_PSM names the u-blox power save modes. furble drives no Quectel mode
  // for it (GLP and periodic mode, Q76 2.3.47 and 2.3.49, are not used), so a
  // non-zero value is refused. PAIR650 standby follows the power policy and the
  // duty interval instead, and textStandby() reports its own refusal.
  const bool psm_refused = request.psm != GpsText::PSM_OFF;
  if (psm_refused) {
    ESP_LOGW(LOG_TAG, "GPS power save mode has no Quectel command furble drives, left alone");
  }

  const GpsText::Ledger::Begin begin = textBeginPlan(plan.fingerprint, plan.check);
  if (begin == GpsText::Ledger::Begin::SEND) {
    for (const auto &command : plan.commands) {
      enqueueTextConfig(command);
    }
    if (plan.commands.empty()) {
      (void)text().ledger.drained();
    }
  }
  if (begin != GpsText::Ledger::Begin::KEEP) {
    textQueueIdentify(Quectel::verNo());
  }
  // Only Portable and Pedestrian, and Stationary on a Q29 part, have a PAIR080
  // mode, so those are the settings that reach the receiver.
  const uint8_t platform = plan.platform_refused ? 0 : request.platform;
  publishTextPlan(request, plan.rate_ms, plan.gnss, plan.gnss_refused, plan.sbas, plan.sbas_refused,
                  platform, plan.platform_refused, plan.rate_refused, psm_refused);

  // The receiver's own rate, so the burst predictor expects what it will do.
  const uint16_t interval = (plan.rate_ms != 0) ? plan.rate_ms : RATE_MS[1];
  const std::lock_guard<std::mutex> lock(m_CycleMutex);
  m_RateMs = interval;
  m_ExpectedInterval = interval;
}

void GPS::configureUnicore(void) {
  if (m_TextState == nullptr) {
    return;
  }
  const GpsText::Request request = textRequest(true);
  const Unicore::Plan plan = Unicore::plan(request);
  if (plan.gnss_refused) {
    ESP_LOGW(LOG_TAG, "GPS constellation mask 0x%02x breaks a Unicore rule, left alone", plan.gnss);
  }
  if (plan.platform_refused) {
    ESP_LOGW(LOG_TAG,
             "GPS platform setting has no Unicore dynamic model, left alone (CFGDYN has portable "
             "and static only)");
  }
  if (plan.psm_refused) {
    ESP_LOGW(LOG_TAG, "GPS standby has no documented Unicore command, the receiver stays awake");
  }
  if (plan.rate_refused) {
    ESP_LOGW(LOG_TAG, "GPS rate is outside CFGNAV's 100 to 1000 ms, left alone");
  }

  text().sys_gnss = plan.gnss;
  const GpsText::Ledger::Begin begin = textBeginPlan(plan.fingerprint, plan.check);
  if (begin == GpsText::Ledger::Begin::SEND) {
    for (const auto &command : plan.commands) {
      enqueueTextConfig(command);
    }
    if (plan.commands.empty()) {
      (void)text().ledger.drained();
    }
  }
  if (begin != GpsText::Ledger::Begin::KEEP) {
    // $PDTINFO with the read's settle, so a trailing $OK cannot be credited
    // to the command after it
    GpsText::Command identify = Unicore::productInfo();
    identify.query = true;
    identify.settle_ms = Unicore::QUERY_SETTLE_MS;
    textQueueIdentify(identify);
  }
  publishTextPlan(request, plan.rate_ms, plan.gnss, plan.gnss_refused, false, false, plan.platform,
                  plan.platform_refused, plan.rate_refused, plan.psm_refused);

  const uint16_t interval = (plan.rate_ms != 0) ? plan.rate_ms : RATE_MS[1];
  const std::lock_guard<std::mutex> lock(m_CycleMutex);
  m_RateMs = interval;
  m_ExpectedInterval = interval;
}

bool GPS::textStandby(uint32_t now) {
  (void)now;
  if (m_TextState == nullptr) {
    return false;
  }
  const backend_t backend = getBackend();
  GpsText::Command command;
  bool supported = false;

  if (backend == backend_t::QUECTEL) {
    supported = Quectel::standby(m_DutySeconds, command);
    if (!supported) {
      ESP_LOGW(LOG_TAG,
               "GPS Quectel backup mode needs %u s or more, %u s is not supported; the receiver "
               "stays awake",
               static_cast<unsigned>(Quectel::BACKUP_MIN_S), static_cast<unsigned>(m_DutySeconds));
    }
  } else if (backend == backend_t::UNICORE) {
    ESP_LOGW(LOG_TAG,
             "GPS Unicore documents no standby command, the receiver stays awake for the whole "
             "duty cycle");
  } else {
    return false;
  }

  {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    text().status.standby = supported ? 1 : 2;
  }
  if (!supported) {
    return false;
  }
  // One frame, no retry: the receiver stops accepting commands once it is in
  // backup mode (Q76 2.3.46 page 69), so a resend would only wake it.
  return sendText(command);
}

void GPS::textSaveQueueBuild(void) {
  text().save_queue.clear();
  text().save_next = 0;
  text().save_refused = false;
  text().save_hold = false;
  text().save_aborted = false;
  text().save_wait = false;
  text().check_ok = false;
  // The read-back goes first: a receiver that rebooted or was swapped since
  // the plan went out runs its defaults, and saving those would make every
  // later wake skip a plan the flash does not hold. A distrusted read-back is
  // left out and the save stands on the drained plan alone.
  if (!text().check_distrusted) {
    text().save_queue.push_back(text().check.read);
  }
  if (getBackend() == backend_t::QUECTEL) {
    // A fix rate above 1 Hz needs the GNSS engine off before it saves, and the
    // lock is what keeps the port answering a command after PAIR003 (Q76
    // 2.3.3 note 1 page 34, 2.3.30 note 2 page 57, 2.3.45 note 2 page 69). Sent
    // in that order whatever the rate, because the cost is three short frames
    // and the rail is going away.
    text().save_queue.push_back(Quectel::lockSleep());
    text().save_queue.push_back(Quectel::powerOff());
    // PAIR003 powers the GNSS engine off (Q76 2.3.3 page 34). If the rail cut
    // that follows is refused, railOffOrRestart() is the only path that can
    // bring it back, so the state is carried until it does.
    text().stopped = true;
    text().save_queue.push_back(Quectel::saveSettings());
    text().save_queue.push_back(Quectel::saveParameters());
    // textSave() only gets here without a backup supply: "If RTC cannot be
    // powered after module power supply is cut off, this command must be sent
    // every time the parameters are modified" (Q76 2.3.44 note 1 page 68).
    text().save_queue.push_back(Quectel::saveNavigation());
    return;
  }
  text().save_queue.push_back(Unicore::save());
}

bool GPS::textSave(uint32_t now) {
  if (m_TextState == nullptr) {
    return false;
  }
  const backend_t backend = getBackend();
  // A rail that is already off has nothing left to save, and a rail the board
  // cannot cut must not lose a running receiver to a GNSS stop nothing undoes.
  if (((backend != backend_t::QUECTEL) && (backend != backend_t::UNICORE))
      || Platform::hasGpsBackupSupply() || !Platform::canCutGpsRail()
      || (m_CycleState == cycle_state_t::RAIL_OFF) || !text().check.valid()
      || text().save_distrusted || !Platform::gpsSaveAllowed()) {
    // nor is a plan with nothing to read back saved, nor one on a receiver
    // whose saves did not survive, and nothing starts once a power off has
    // begun its teardown
    return false;
  }
  // Both documents tie the save to a change: "this command must be sent every
  // time the parameters are modified" (Q76 2.3.44 and 2.3.45 note 1, pages 68
  // and 69), and CFGSAVE is what makes a configuration survive a reset (UC 3.3
  // Table 3-24 page 47). So only a configuration the receiver runs in full and
  // its flash does not have yet is saved; a duty wake that changed nothing
  // writes no flash. A plan still going out is not one the receiver runs.
  const bool configIdle =
      !m_ConfigPending && !m_ConfigInFlight.has_value() && m_ConfigQueue.empty();
  if (!configIdle || !text().ledger.needsSave()) {
    return false;
  }
  {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    if (text().status.save == 2) {
      // refused once this session: do not retry on every duty cycle
      return false;
    }
    text().status.save = 0;
  }

  textSaveQueueBuild();
  text().save_session.clear();
  m_RailOffPending = true;
  m_RailOffDeadline = now + TEXT_SAVE_BUDGET_MS;
  // The first frame goes out now; the rest follow on the cycle passes.
  textSaveService(now);
  return true;
}

bool GPS::sendSaveFrame(uint32_t now) {
  const GpsText::Command &command = text().save_session.command();
  const bool holds = (command.op == GpsText::Op::SAVE) && (command.settle_ms != 0);
  if (holds) {
    // "Do NOT power off the product within one second after entering the
    // $CFGSAVE command" (UC 3.3 Table 3-24 page 47): counted from every send,
    // answered or not, because an unanswered save may still be writing. The
    // budget stretches to cover it, so the deadline cannot cut the rail first.
    // The hold is published before the power-off flag is read, so a power off
    // either sees the hold or this sees the flag.
    text().save_hold_until = now + command.settle_ms;
    text().save_hold = true;
    Platform::holdGpsRail(text().save_hold_until);
    if (!Platform::gpsSaveAllowed()) {
      text().save_aborted = true;
      text().save_session.clear();
      text().save_queue.clear();
      textSaveFinished();
      m_RailOffPending = false;
      return true;
    }
    if (reached(text().save_hold_until, m_RailOffDeadline)) {
      m_RailOffDeadline = text().save_hold_until;
    }
  }
  return sendText(command);
}

bool GPS::textSaveHeld(uint32_t now) const {
  return (m_TextState != nullptr) && m_TextState->save_hold
         && !reached(now, m_TextState->save_hold_until);
}

bool GPS::textSaveService(uint32_t now) {
  if ((m_TextState == nullptr) || text().save_queue.empty()) {
    return true;
  }
  if (text().save_refused || text().save_aborted) {
    // finished, and waiting out a save frame's hold before the cut
    return !textSaveHeld(now);
  }

  if (!text().save_session.active()) {
    if (text().save_next >= text().save_queue.size()) {
      return !textSaveHeld(now);
    }
    if (text().save_wait && !reached(now, text().save_wait_until)) {
      // a read's settle window: a trailing $OK must not answer the save
      return false;
    }
    text().save_wait = false;
    text().save_session.begin(text().save_queue[text().save_next], now);
    text().save_next++;
    if (!sendSaveFrame(now)) {
      text().save_refused = true;
      return !textSaveHeld(now);
    }
    return false;
  }

  const GpsText::Command &command = text().save_session.command();
  switch (text().save_session.service(now)) {
    case GpsText::Session::Step::SEND:
      if (!sendSaveFrame(now)) {
        text().save_refused = true;
        return !textSaveHeld(now);
      }
      return false;
    case GpsText::Session::Step::WAIT:
      return false;
    case GpsText::Session::Step::ACKED:
      if (command.check && textCheckOutcome(text().check_ok, false, false)) {
        // The receiver does not run the plan: saving it would record its
        // defaults as the plan. Stop before the GNSS stop and the save. A
        // mismatch that distrusts the read-back saves on, as the session will.
        text().save_session.clear();
        text().save_aborted = true;
        text().stopped = false;
        return !textSaveHeld(now);
      }
      if ((command.op != GpsText::Op::SAVE) && (command.settle_ms != 0)) {
        text().save_wait_until = now + command.settle_ms;
        text().save_wait = true;
        if (reached(text().save_wait_until + GpsText::Session::ACK_TIMEOUT_MS, m_RailOffDeadline)) {
          m_RailOffDeadline = text().save_wait_until + GpsText::Session::ACK_TIMEOUT_MS;
        }
      }
      text().save_session.clear();
      // the next command starts on the next pass, which gives the receiver a
      // moment between a save and the frame that follows it
      return (text().save_next >= text().save_queue.size()) && !textSaveHeld(now);
    case GpsText::Session::Step::FAILED:
    case GpsText::Session::Step::TIMEOUT:
      if (command.check) {
        // no read-back, no save; not a refusal of the save itself, unless the
        // read-back is distrusted from this answer on
        const bool act =
            textCheckOutcome(false, GpsText::settled(text().save_session.verdict()), false);
        text().save_session.clear();
        if (!act) {
          return false;
        }
        text().save_aborted = true;
        text().stopped = false;
        return !textSaveHeld(now);
      }
      text().save_refused = true;
      return !textSaveHeld(now);
    case GpsText::Session::Step::IDLE:
      return !textSaveHeld(now);
  }
  return true;
}

void GPS::textReleaseHold(void) {
  if ((m_TextState != nullptr) && text().save_hold) {
    Platform::releaseGpsRail(text().save_hold_until);
    text().save_hold = false;
  }
}

void GPS::textSaveFinished(void) {
  textReleaseHold();
  if (text().save_aborted) {
    // The receiver does not run the plan, or a power off began: nothing was
    // saved, nothing was refused, and the plan goes out again on the next wake.
    ESP_LOGW(LOG_TAG, "GPS configuration save skipped, the receiver did not confirm the plan");
    text().ledger.reset();
    return;
  }
  if (!text().save_refused) {
    // the flash now holds what the receiver runs, so the next duty wake can
    // skip the plan after one read-back and skip the save; that read also
    // tells whether the save kept what it checks
    text().ledger.saveDone();
    text().save_unverified = true;
  }
  const std::lock_guard<std::mutex> lock(m_TextMutex);
  text().status.save = text().save_refused ? 2 : 1;
}

void GPS::textSaveBlocking(void) {
  if (!textSave(Platform::getInstance().tick())) {
    // textSave() refuses when there is nothing to do, and it has recorded why
    // in the status the console prints.
    return;
  }
  // The same sequence the duty path steps, with this loop as the UART reader:
  // disable() parks the GPS task first. textSave() set the budget, and the
  // sequence stretches it for a read's settle window and a save's hold.
  std::array<uint8_t, 64> buffer;
  std::string pending;
  bool done = false;
  while (!done) {
    const int read = uart_read_bytes(m_UART, buffer.data(), buffer.size(), pdMS_TO_TICKS(20));
    for (int i = 0; i < read; i++) {
      const char c = static_cast<char>(buffer[i]);
      if ((c != '\r') && (c != '\n')) {
        pending.push_back(c);
        if (pending.size() > GpsText::MAX_LINE) {
          pending.clear();
        }
        continue;
      }
      if (pending.empty()) {
        continue;
      }
      GpsText::Line line;
      if (GpsText::parse(pending.data(), pending.size(), line) && line.checksum_ok
          && text().save_session.active()) {
        textSaveLine(line);
      }
      pending.clear();
    }
    const uint32_t now = Platform::getInstance().tick();
    done = textSaveService(now);
    if (!done && reached(now, m_RailOffDeadline)) {
      break;
    }
    if (read <= 0) {
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
  if (!done && !text().save_aborted) {
    text().save_refused = true;
  }
  // The caller cuts the rail next, so a save frame's hold is waited out here
  // (UC 3.3 Table 3-24 page 47). disable() blocks for it with the GPS task
  // parked, as it does for the save itself.
  while (textSaveHeld(Platform::getInstance().tick())) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  // the verdict before the session is cleared, so a refusal the receiver stated
  // is reported as that refusal rather than as an unanswered frame
  const GpsText::Verdict result = text().save_session.verdict();
  text().save_session.clear();
  text().save_queue.clear();
  m_RailOffPending = false;
  textSaveFinished();
  if (text().save_aborted) {
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    text().status.last_op = opByte(GpsText::Op::SAVE);
    text().status.last_verdict =
        verdictByte(text().save_refused
                        ? ((result != GpsText::Verdict::NONE) ? result : GpsText::Verdict::TIMEOUT)
                        : GpsText::Verdict::ACKED);
  }
}

void GPS::textPowerBackOn(void) {
  if ((m_TextState == nullptr) || !text().stopped) {
    return;
  }
  // The save powered the GNSS engine off and the cut that was supposed to
  // follow did not happen, so the receiver is powered with no GNSS. On a
  // Quectel part that is PAIR002 (Q76 2.3.2 page 34) or, where that command
  // does not exist, a hot start (Q76 2.3.4 page 34).
  text().stopped = false;
  if (getBackend() != backend_t::QUECTEL) {
    return;
  }
  const GpsText::Command command = Quectel::powerBackOn(getTextStatus().model);
  ESP_LOGW(LOG_TAG, "GPS rail stayed on after PAIR003, sending %s to restart the GNSS engine",
           command.body.c_str());
  if (!sendText(command)) {
    ESP_LOGE(LOG_TAG, "GPS %s write failed, the GNSS engine stays off", command.body.c_str());
  }
}

bool GPS::textRestart(uint8_t mode) {
  const backend_t backend = getBackend();
  bool sent = false;
  if (backend == backend_t::QUECTEL) {
    // thermal: PAIR004 hot, PAIR005 warm, PAIR006 cold (Q76 2.3.4 to 2.3.6)
    sent = sendText(Quectel::restart(mode));
  } else if (backend == backend_t::UNICORE) {
    // $RESET,0,h00 hot, h01 warm, hff cold (UC 3.2 Table 3-5 pages 29 and 30)
    sent = sendText(Unicore::restart(mode));
  }
  if (sent) {
    // A Unicore $RESET drops a configuration that was not saved (UC 3.3 Table
    // 3-24 page 47), and the Quectel documents do not say what a restart keeps.
    // This runs off the GPS task, after the frame went out, so the task
    // forgets and reapplies on its next pass. The state is read under the
    // mutex disable() frees it under.
    const std::lock_guard<std::mutex> lock(m_TextMutex);
    if (m_TextState != nullptr) {
      m_TextState->restarted.store(true);
    }
  }
  return sent;
}

}  // namespace Furble

#endif  // FURBLE_GPS_TEXT
