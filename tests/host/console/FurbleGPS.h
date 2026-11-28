// Host GPS shim for the console command suite.
//
// The real receiver service owns a UART, TinyGPSPlus and a power cycle state
// machine. The console reads a snapshot and sends frames, so the double serves
// an injectable snapshot and records every transmit. That keeps the whole 'gps'
// command tree, including its parsing and error paths, running production code.
#ifndef FURBLE_GPS_H
#define FURBLE_GPS_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "protocol/GpsCasic.h"
#include "protocol/GpsText.h"
#include "protocol/GpsUbx.h"

namespace Furble {

class GPS {
 public:
  enum config_state_t {
    CONFIG_QUEUED,
    CONFIG_SENT,
    CONFIG_ACKED,
    CONFIG_NACKED,
    CONFIG_TIMEOUT,
    CONFIG_FALLBACK,
  };

  typedef struct {
    uint8_t class_id;
    uint8_t message_id;
    config_state_t state;
    uint8_t attempts;
  } config_status_t;

  typedef struct {
    bool fix;
    uint32_t satellites;
    double latitude;
    double longitude;
    double altitude;
    uint32_t location_age;
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint32_t chars_processed;
    uint32_t sentences_passed;
  } status_t;

  struct cycle_status_t {
    bool degraded;
    uint32_t retries;
  };

  enum source_t {
    SOURCE_NONE,
    SOURCE_UART,
    SOURCE_COMPANION,
  };

  enum class Fix : uint8_t {
    NONE,
    HELD,
    LIVE,
  };

  /** Receiver backend, mirroring the firmware enum. */
  enum class backend_t : uint8_t {
    UNKNOWN,
    DETECTING,
    NMEA,
    UBX,
    QUECTEL,
    UNICORE,
  };

  /** Vendor text receiver state, mirroring the firmware struct. */
  struct text_status_t {
    bool have_version;
    std::string model;
    std::string firmware;
    bool configured;
    uint16_t rate_ms;
    uint8_t gnss;
    bool gnss_refused;
    bool sbas;
    bool sbas_refused;
    bool platform_refused;
    bool rate_refused;
    bool psm_refused;
    uint8_t platform;
    bool sentences_set;
    uint8_t sentences;
    uint32_t acks;
    uint32_t naks;
    uint32_t timeouts;
    uint8_t save;
    uint8_t standby;
    uint8_t last_op;
    uint8_t last_verdict;
    bool readback_off;
    bool flash_off;
  };

  /** UBX receiver state, mirroring the firmware struct. */
  struct ubx_status_t {
    bool have_version;
    std::string software;
    std::string hardware;
    std::string firmware;
    std::string protocol;
    std::string module;
    bool have_pvt;
    uint32_t pvt_age_ms;
    Ubx::NavPvt pvt;
    uint8_t sos_restore;
    uint8_t sos_backup;
    uint8_t config_verified;
    uint32_t naks;
    bool configured;
    uint8_t gnss;
    uint8_t psm;
    uint16_t rate_ms;
    bool ana;
    bool gnss_refused;
    bool psm_refused;
    bool rate_clamped;
    // Signal band capability, mirroring the firmware snapshot.
    uint8_t bands;
    bool bands_probed;
    uint8_t family;
    bool psm_supported;
    bool psm_unsupported;
    bool l5_written;
    bool b1i_refused;
    bool l5_refused;
    bool backup_supply;
    bool have_sat;
    std::array<uint8_t, 7> sat_view;
    std::array<uint8_t, 7> sat_used;
  };

  /** Receiver detection state, mirroring the firmware enum. */
  enum class receiver_state_t : uint8_t {
    UNKNOWN,
    DETECTING,
    PRESENT,
    ABSENT,
  };

  /** Per satellite diagnostics parsed from GSV and GSA. */
  typedef struct {
    std::vector<Casic::Satellite> satellites;
    Casic::DopInfo dop;
    size_t in_view;
    size_t used;
  } satellite_report_t;

  /** MON-HW interference snapshot. */
  typedef struct {
    Casic::MonHw hw;
    bool have;
    std::array<uint8_t, 60> raw;
    size_t raw_length;
  } monhw_report_t;

  struct receiver_status_t {
    const char *cycle_state;
    uint8_t power_policy;
    uint8_t duty_seconds;
    uint16_t rate_ms;
    uint32_t last_sentence_age_ms;
    bool have_sentence;
    uint8_t aid_mode;
    bool aid_cache_valid;
    bool degraded;
    uint32_t retries;
  };

  /** Receiver power policies. */
  static constexpr const uint8_t POWER_ALWAYS_ON = 0;
  static constexpr const uint8_t POWER_STANDBY = 1;
  static constexpr const uint8_t POWER_RAIL_CYCLE = 2;

  /** Supported standby intervals, in seconds. */
  static constexpr const std::array<uint8_t, 4> DUTY_SECONDS = {0, 5, 10, 15};

  /** Highest valid fix hold setting. */
  static constexpr const uint8_t HOLD_MAX = 4;

  static GPS &getInstance(void);

  backend_t getBackend(void) const;
  static const char *backendName(backend_t backend);
  ubx_status_t getUbxStatus(void) const;
  text_status_t getTextStatus(void) const;
  void pollUbxSatellites(void);

  bool isEnabled(void) const;
  void reloadSetting(void);
  void reloadMotionSetting(void);
  void reloadLogSettings(void);

  status_t getStatusSnapshot(void) const;
  cycle_status_t getCycleStatusSnapshot(void) const;
  receiver_status_t getReceiverStatus(void) const;
  source_t getSource(void) const;
  Fix getFix(void) const;
  uint32_t getHoldLimitMs(void) const;
  uint32_t getHoldRemainingMs(void) const;
  receiver_state_t getReceiverState(void) const;
  uint32_t getDetectedBaud(void) const;

  void setSatelliteCapture(bool capture);
  bool satelliteCaptureEnabled(void) const;
  satellite_report_t getSatelliteReport(void);

  void pollMonHw(void);
  monhw_report_t getMonHw(void);

  bool sendBinary(uint8_t class_id, uint8_t message_id, const std::vector<uint8_t> &payload);
  bool sendRaw(const uint8_t *data, size_t length);
  bool sendAidIni(void);
  std::vector<config_status_t> getConfigStatus(void) const;

  static const char *configStateName(config_state_t state);
  static const char *sourceName(source_t source);
  static const char *receiverStateName(receiver_state_t state);

 private:
  GPS() = default;
};

}  // namespace Furble

#endif
