#ifndef FURBLE_GPS_H
#define FURBLE_GPS_H

#include <array>
#include <atomic>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <driver/uart.h>

#if defined(FURBLE_NO_DISPLAY)
struct _lv_obj_t;
using lv_obj_t = _lv_obj_t;
#else
#include <lvgl.h>
#endif

#include <Camera.h>
#include <TinyGPS++.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "FurbleBoardCaps.h"
#include "FurbleGPSHold.h"
#include "FurbleGPSPowerCycle.h"
#include "FurbleIMU.h"
#include "FurblePower.h"
#include "protocol/GpsCasic.h"
#include "protocol/GpsDemux.h"
#include "protocol/GpsNavx.h"
#include "protocol/GpsUbx.h"
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
#include "protocol/GpsQuectel.h"
#include "protocol/GpsText.h"
#include "protocol/GpsUnicore.h"
#endif

namespace Furble {
class GPS {
 public:
  enum source_t {
    SOURCE_NONE,
    SOURCE_UART,
    SOURCE_COMPANION,
  };

  enum config_state_t {
    CONFIG_QUEUED,
    CONFIG_SENT,
    CONFIG_ACKED,
    CONFIG_NACKED,
    CONFIG_TIMEOUT,
    CONFIG_FALLBACK,
  };

  /** Receiver detection state, surfaced on the diagnostics pages. */
  enum class receiver_state_t : uint8_t {
    UNKNOWN,   /**< detection has not run this session */
    DETECTING, /**< the autobaud ladder is probing */
    PRESENT,   /**< a receiver answered, or a fixed baud is configured */
    ABSENT,    /**< the ladder found nothing */
  };

  /**
   * The configuration protocol the receiver was identified as.
   *
   * Detection sends three probes in one window once the receiver talks:
   * UBX-MON-VER, $PQTMVERNO and $PDTINFO. A u-blox receiver answers the first,
   * a Quectel part answers the second and a Unicore part the third; each answer
   * decides the backend at once, so a vendor that answers is not made to wait
   * out another vendor's window. A receiver that answers none of them keeps the
   * NMEA backend, which is the path furble always had: NMEA parsing plus the
   * CASIC configuration with its $PCAS fallback for the AT6668 and L76K.
   */
  enum class backend_t : uint8_t {
    UNKNOWN,   /**< not identified this session */
    DETECTING, /**< the identification probes are outstanding */
    NMEA,      /**< no vendor answered: NMEA with CASIC configuration */
    UBX,       /**< a u-blox receiver answered MON-VER */
    QUECTEL,   /**< a Quectel receiver answered $PQTMVERNO */
    UNICORE,   /**< a Unicore receiver answered $PDTINFO */
  };

  /** UBX receiver state for the console and the simulator. */
  struct ubx_status_t {
    bool have_version;
    std::string software; /**< MON-VER swVersion */
    std::string hardware; /**< MON-VER hwVersion */
    std::string firmware; /**< FWVER= extension */
    std::string protocol; /**< PROTVER= extension */
    std::string module;   /**< MOD= extension */
    bool have_pvt;
    uint32_t pvt_age_ms;
    Ubx::NavPvt pvt;
    /** UPD-SOS restore result, Ubx::SOS_RESTORE_*, or 0xff before an answer. */
    uint8_t sos_restore;
    /** UPD-SOS backup: 0 never tried, 1 saved, 2 refused or unsupported. */
    uint8_t sos_backup;
    /** VALGET read back: 0 not yet, 1 matches what was set, 2 differs. */
    uint8_t config_verified;
    uint32_t naks;
    /**
     * Signal bands the receiver implements, Ubx::BAND_*.
     *
     * L1 only until the receiver answers the capability probe with the L5
     * keys, so an unidentified or L1-only part reports BAND_L1 and never
     * receives an L5 key.
     */
#if FURBLE_GPS_L5
    uint8_t bands;
    /** The band capability came from the probe rather than from MON-VER alone. */
    bool bands_probed;
    /** MON-VER named the firmware family, Ubx::FAMILY_*. */
    uint8_t family;
    /** The receiver has power save modes, so the CFG-PM keys are safe to write. */
    bool psm_supported;
#endif
    /** What the last configuration sent, see Ubx::Plan. */
    bool configured;
    uint8_t gnss;
    uint8_t psm;
    uint16_t rate_ms;
    bool ana;
    bool gnss_refused;
    bool psm_refused;
    /** Power save was asked for on a receiver that has no power save mode. */
    bool psm_unsupported;
    bool rate_clamped;
    /** The plan wrote both bands of each enabled constellation. */
#if FURBLE_GPS_L5
    bool l5_written;
    /** BeiDou B1I was asked for on a dual-band receiver, which has no B1I. */
    bool b1i_refused;
    /** The receiver refused an L5 key in a signal batch after the probe passed. */
    bool l5_refused;
#endif
    /** The board keeps the receiver's V_BCKP supplied, Platform::hasGpsBackupSupply(). */
    bool backup_supply;
    /** The last NAV-SAT, signals in view and used per gnssId 0 to 6. */
    bool have_sat;
    std::array<uint8_t, 7> sat_view;
    std::array<uint8_t, 7> sat_used;
  };

  /**
   * Vendor text receiver state: Quectel $PAIR/$PQTM and Unicore $CFG.
   *
   * The console reads this through getTextStatus(), which is the same surface
   * getUbxStatus() gives a u-blox receiver. It reports the identity the startup
   * detection found, what the last configuration actually sent, and how every
   * command ended, so a receiver that refused a setting is told apart from one
   * that never answered.
   */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  struct text_status_t {
    bool have_version;
    std::string model;     /**< PQTMVERNO version string, or PDTINFO pdtName */
    std::string firmware;  /**< PQTMVERNO build date and time, or PDTINFO fwVer */
    bool configured;       /**< a configuration queue was built this session */
    uint16_t rate_ms;      /**< fix interval the plan sent, 0 when left alone */
    uint8_t gnss;          /**< effective constellation mask */
    bool gnss_refused;     /**< the mask broke a documented combination rule */
    bool sbas;             /**< SBAS enable that was sent, if the mask decided it */
    bool sbas_refused;     /**< SBAS asked for in a mode that forbids it */
    bool platform_refused; /**< the part has no mode for the platform setting */
    bool rate_refused;     /**< the rate is outside the part's documented range */
    bool psm_refused;      /**< standby is unsupported or out of range */
    /** GPS_PLATFORM value a command carried: 1 Portable, 2 Stationary and so
        on, 0 when the plan sent nothing for the setting. */
    uint8_t platform;
    bool sentences_set; /**< the sentence set was decided */
    uint8_t sentences;  /**< the GpsText::SentenceSet that was sent */
    uint32_t acks;      /**< acknowledged commands this session */
    uint32_t naks;      /**< refused commands this session */
    uint32_t timeouts;  /**< unanswered commands this session */
    /** Configuration save: 0 not tried, 1 saved, 2 refused or unanswered. */
    uint8_t save;
    /** Standby: 0 never asked, 1 sent, 2 refused by the part or the driver. */
    uint8_t standby;
    /** GpsText::Op of the last finished command. */
    uint8_t last_op;
    /** GpsText::Verdict of the last finished command. */
    uint8_t last_verdict;
    /** The read-back is not trusted this session: plans are skipped and saved
        without it, as before it existed. */
    bool readback_off;
    /** Saves did not survive this session's rail cuts: no more are written. */
    bool flash_off;
  };
#endif

  /** Per satellite diagnostics parsed from GSV and GSA. */
  typedef struct {
    std::vector<Casic::Satellite> satellites;
    Casic::DopInfo dop;
    size_t in_view;
    size_t used;
  } satellite_report_t;

  /** MON-HW interference snapshot, hardware-tuning-pending. */
  typedef struct {
    Casic::MonHw hw;
    bool have;
    std::array<uint8_t, 60> raw;
    size_t raw_length;
  } monhw_report_t;

  typedef struct {
    uint8_t class_id;
    uint8_t message_id;
    config_state_t state;
    uint8_t attempts;
  } config_status_t;

  /** Quality of the fix currently sent to the camera. */
  enum class Fix : uint8_t {
    NONE,
    HELD,
    LIVE,
  };

  typedef struct {
    Camera::gps_t gps;
    Camera::timesync_t timesync;
    uint32_t age_ms;
    bool position_valid;
    bool time_valid;
    bool altitude_valid;
    float accuracy_m;
    bool accuracy_valid;
  } external_fix_t;

  /**
   * Coherent, thread-safe copy of the TinyGPSPlus fields used by the UI and
   * console. TinyGPSPlus accessors clear update flags, so callers must not
   * retain a reference to the parser or read fields outside this snapshot.
   */
  typedef struct {
    bool position_valid;
    bool date_valid;
    bool time_valid;
    bool altitude_valid;
    bool fix;
    uint32_t satellites;
    double latitude;
    double longitude;
    double altitude;
    double speed_kmph;
    double course_deg;
    double speed_mps;
    bool course_valid;
    bool speed_valid;
    uint32_t course_age;
    uint32_t speed_age;
    double hdop;
    uint32_t location_age;
    uint32_t date_age;
    uint32_t time_age;
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t centisecond;
    uint32_t chars_processed;
    uint32_t sentences_passed;
    uint32_t sentences_failed;
    // Sequence of the latest valid TinyGPS location update, captured under
    // m_GPSMutex so the UI can pair it with the rest of this snapshot.
    uint32_t fix_sequence;
    // UBX-NAV-PVT estimates. Only a u-blox receiver reports them, so
    // accuracy_valid is false on the NMEA backend.
    bool accuracy_valid;
    float h_acc_m;
    float v_acc_m;
    uint32_t t_acc_ns;
    // The position, date and time fields above came from a fresh NAV-PVT
    // rather than from the NMEA parser.
    bool from_pvt;
    // The UTC time is fully resolved, so it may set the clock. NMEA carries
    // no resolution flag and is always true; a NAV-PVT reports fullyResolved.
    bool time_resolved;
  } status_t;

  static GPS &getInstance();

  GPS(GPS const &) = delete;
  GPS(GPS &&) = delete;
  GPS &operator=(GPS const &) = delete;
  GPS &operator=(GPS &&) = delete;

  static void init(void);

  /**
   * Take or drop this driver's hold on the rail that powers the GPS unit.
   *
   * The receiver's named hold on the board's EXT_5V rail
   * (`RailHolder::GPS`), which on the StickS3 also feeds the Grove 5 V output
   * and the infrared circuit; see include/FurbleRail.h. The platform switches
   * the rail on with the first holder and off with the last, so `enable=false`
   * is a release and not a guaranteed cut: it is refused while another holder
   * needs the rail. On the Core2 and Tough the same output is one BUS_5V net
   * shared by Grove Port A and the M-Bus, so a GPS power cycle also drops every
   * other 5 V consumer there.
   *
   * The request is advisory: the PMIC can refuse an enable, and an enable the
   * output-mode interlock refuses writes nothing. Returns the read-back, so the
   * caller can tell a cut that took from one that did not.
   */
  static bool setRailPower(bool enable);

  void setIcon(lv_obj_t *icon);
  bool isEnabled(void) const;
  /** True when the motion detector is running. */
  bool isMotionEnabled(void) const;
  /** True when the enabled software motion detector reports stationary. */
  bool isStationary(void) const;
  void reloadSetting(void);

  /**
   * Refresh only the motion detector gate.
   *
   * Every GPS_MOTION write uses this instead of reloadSetting(). The detector
   * is advisory and owns no receiver state, so flipping it must not cost a
   * re-acquisition.
   */
  void reloadMotionSetting(void);

  /** Refresh the cached GPX logging settings from NVS. */
  void reloadLogSettings(void);
  void startService(void);

  /**
   * Run one service pass: refresh the fix and push geotag data to the camera.
   *
   * The display build calls this from an LVGL timer. The headless main loop
   * calls it directly on the same cadence, since it has no LVGL.
   */
  void update(void);

  bool setExternalFix(const external_fix_t &fix);
  void clearExternalFix(void);
  bool getCurrentFix(external_fix_t &fix) const;

  status_t getStatusSnapshot(void) const;
  source_t getSource(void) const;
  uint8_t getSatellites(void) const;
#if defined(FURBLE_SIM)
  /** Number of fresh UART fixes accepted by the parser in this session. */
  uint32_t simFreshFixesParsed(void) const { return m_SimFreshFixesParsed.load(); }
  /**
   * Number of fresh UART fixes accepted during a duty-cycle wake burst.
   *
   * `gps.fresh_fixes_parsed` is session-cumulative and includes the acquisition
   * fix that armed standby, so it cannot distinguish a wake fix from that
   * baseline. This counter increments only while `m_DutyWake` marks the burst
   * that follows STANDBY/RAIL_OFF.
   */
  uint32_t simDutyWakeFixesParsed(void) const { return m_SimDutyWakeFixesParsed.load(); }
  /**
   * Has the duty cycle acted on every fix it already has?
   *
   * PCAS12 is sent only after the UI pushes a fix and the GPS task consumes
   * the request that raised. This is true when the fake UART holds no bytes,
   * the GPS task holds none it has not parsed, the latest fix is pushed, the
   * request is consumed and the task is not inside the request handling, so
   * any command for those fixes has been written. It does not depend on
   * the cycle state: a wake that gets no burst goes degraded, and a request
   * can be consumed in the same pass that starts a burst, before the new
   * state is published. The profiler's `gps.state` label cannot answer this,
   * because a duty wake moves the cycle from STANDBY to BURST without
   * relabelling it.
   */
  bool simDutySettled(void) const;
  /**
   * Do the cycle status readers return while m_CycleMutex is held?
   *
   * Holds the mutex on the calling thread and runs isDegraded(),
   * getCycleStatusSnapshot() and getReceiverStatus() on a helper thread. A
   * reader that took the lock again would let a pass block behind it, which
   * the timing of the gps-reader-hold scenario cannot reach for the page
   * readers. The helper is detached, so a blocked reader finishes once the
   * lock is released instead of hanging the run.
   */
  bool simReadersLockFree(void) const;
#endif
  /** Get the quality of the fix currently sent to the camera. */
  Fix getFix(void) const;
  /** Get the remaining duration of a bounded held fix. */
  uint32_t getHoldRemainingMs(void) const;
  /** Get the configured fix hold bound, zero when fix hold is off. */
  uint32_t getHoldLimitMs(void) const;

  /** GPS power and lock state. */
  enum class cycle_state_t : uint8_t {
    DISABLED,
    ACQUIRING,
    MEASURING,
    BURST,
    WAITING,
    STANDBY,
    RAIL_OFF,
    RESYNC,
    DEGRADED,
  };

  struct cycle_status_t {
    bool degraded;
    uint32_t retries;
  };

  /**
   * Receiver state the fix snapshot does not carry.
   *
   * status_t reports the navigation solution. This reports the receiver around
   * it: which power cycle state it is in, whether that state is the degraded
   * retry and how many retries deep, how it is being duty cycled, the fix
   * interval it was configured for, how long ago it last spoke, and whether
   * assisted start data is loaded. The GPS Data page and the console `gps
   * status` command read this, so a receiver that is alive but not fixing can
   * be told apart from one that has gone quiet.
   *
   * The degraded fields duplicate cycle_status_t on purpose. A caller that
   * needs the cycle state and the retry count together must not read the
   * snapshot twice, or it can render a torn composite: a fresh state beside a
   * stale retry count.
   */
  struct receiver_status_t {
    /** Power cycle state name, from cycleStateName(). Never null. */
    const char *cycle_state;
    /** Applied power policy, one of POWER_ALWAYS_ON, STANDBY, RAIL_CYCLE. */
    uint8_t power_policy;
    /** Applied duty cycle interval in seconds, 0 when duty cycling is off. */
    uint8_t duty_seconds;
    /** Configured fix interval in milliseconds, 0 for the receiver default. */
    uint16_t rate_ms;
    /** Milliseconds since the last received sentence, 0 when never seen. */
    uint32_t last_sentence_age_ms;
    /** Has any sentence been received since the receiver was enabled? */
    bool have_sentence;
    /** Assisted start mode setting, 0 when assisted start is off. */
    uint8_t aid_mode;
    /** Is a usable position and time cache loaded for assisted start? */
    bool aid_cache_valid;
    /** Is the cycle in the degraded retry state? */
    bool degraded;
    /** Consecutive degraded retry attempts since the last healthy recovery. */
    uint32_t retries;
  };

  /** Lock free: reads the status the GPS task published after its last pass. */
  cycle_status_t getCycleStatusSnapshot(void) const;

  /**
   * Is the power cycle in the degraded retry state?
   *
   * The burst windowed power management enters this state when it cannot
   * predict the receiver burst timing. It no longer pins the lock, it releases
   * it and retries on a bounded backoff, so this only reports that reception is
   * poor, not that furble is stuck.
   */
  bool isDegraded(void) const { return getCycleStatusSnapshot().degraded; }

  /** Consecutive degraded retry attempts since the last healthy recovery. */
  uint32_t degradedRetries(void) const { return getCycleStatusSnapshot().retries; }

  void reset(void);
  void task(void);

  /** Fix interval in milliseconds for each rate setting. */
  static constexpr const std::array<uint16_t, 5> RATE_MS = {0, 1000, 500, 200, 100};

  /** Highest valid constellation setting. */
  static constexpr const uint8_t CONSTELLATION_MAX = 7;

  /** Receiver power policies. */
  static constexpr const uint8_t POWER_ALWAYS_ON = 0;
  static constexpr const uint8_t POWER_STANDBY = 1;
  static constexpr const uint8_t POWER_RAIL_CYCLE = 2;

  /** Supported standby intervals, in seconds. */
  static constexpr const std::array<uint8_t, 4> DUTY_SECONDS = {0, 5, 10, 15};

  /** Highest valid fix hold setting. */
  static constexpr const uint8_t HOLD_MAX = GPS_HOLD_MAX;

  /** Restart the receiver, 0 hot, 1 warm, 2 cold. */
  void restart(uint8_t mode);

  /** Capture raw NMEA sentences for the debug page. */
  void setCapture(bool capture);

  /** Get the captured NMEA sentences, oldest first. */
  std::vector<std::string> getSentences(void);

  /** Send a raw CASIC binary frame. */
  bool sendBinary(uint8_t class_id, uint8_t message_id, const std::vector<uint8_t> &payload);
  /** Write exact bytes to the receiver UART, without sentence or CASIC framing. */
  bool sendRaw(const uint8_t *data, size_t length);

  /** Inject the cached position and time as AID-INI. */
  bool sendAidIni(void);

  /** Get the most recent binary configuration status list. */
  std::vector<config_status_t> getConfigStatus(void) const;

  /** Get the printable name of a binary configuration state. */
  static const char *configStateName(config_state_t state);

  /** Get the printable name of a power cycle state. */
  static const char *cycleStateName(cycle_state_t state);

  /** Get the printable name of a fix source. */
  static const char *sourceName(source_t source);

  /**
   * Get the four character name of a fix source.
   *
   * The GPS Data page rows are budgeted to fourteen characters, so "companion"
   * does not fit. This is the only abbreviation of a source name in furble;
   * everything else prints sourceName().
   */
  static const char *sourceShortName(source_t source);

  /** Get a coherent copy of the receiver power, rate and assist state. */
  receiver_status_t getReceiverStatus(void) const;

  /** Current receiver detection state. */
  receiver_state_t getReceiverState(void) const;

  /** Which configuration backend the receiver was identified as. */
  backend_t getBackend(void) const;

  /** Printable name of a backend. */
  static const char *backendName(backend_t backend);

  /** A coherent copy of the UBX receiver state. Empty fields off the UBX backend. */
  ubx_status_t getUbxStatus(void) const;

  /** A coherent copy of the vendor text receiver state. */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  text_status_t getTextStatus(void) const;
#endif

  /** Poll one NAV-SAT on a UBX receiver; the answer lands in getUbxStatus(). */
  void pollUbxSatellites(void);

#if defined(FURBLE_SIM)
  /** Disabled-path loop iterations, used by the power scenarios. */
  uint32_t simIdleWakes(void) const { return m_SimIdleWakes.load(); }
  /** Queue-timeout iterations while the GPS service is running. */
  uint32_t simTimeouts(void) const { return m_SimTimeouts.load(); }
#endif

  /** Baud the autobaud ladder locked, or the configured fixed baud, 0 if none. */
  uint32_t getDetectedBaud(void) const;

  /** Printable name of a receiver detection state. */
  static const char *receiverStateName(receiver_state_t state);

  /** Start or stop GSV and GSA parsing for the satellite detail page. */
  void setSatelliteCapture(bool capture);
  bool satelliteCaptureEnabled(void) const { return m_SatCapture.load(); }

  /** Snapshot the parsed satellite table. */
  satellite_report_t getSatelliteReport(void);

  /** Queue a MON-HW poll. The response lands in the snapshot below. */
  void pollMonHw(void);

  /** Snapshot the most recent MON-HW frame. */
  monhw_report_t getMonHw(void);

  /**
   * Freshness rule for a wired fix.
   *
   * Location, date, and time each have to be younger than this. Kept public so
   * non-GPS consumers such as the automatic time zone use the same rule.
   */
  static constexpr uint32_t FRESH_FIX_MS = 30 * 1000;

 private:
  /** The vendor text backend's heap state; defined with the members below. */
  struct text_state_t;
  GPS() {};

  static constexpr const size_t BUFFER_SIZE = 256;
  static constexpr const int QUEUE_SIZE = 32;
  static constexpr const uint16_t SERVICE_MS = 1000;
  static constexpr const uint32_t MAX_AGE_MS = FRESH_FIX_MS;
  static constexpr const char *POWER_LOCK_OWNER = "gps";

  static constexpr uint8_t CFG_CLASS = 0x06;
  static constexpr uint8_t CFG_MSG_ID = 0x01;
  static constexpr uint8_t CFG_NAVX_ID = 0x07;
  static constexpr uint8_t ACK_CLASS = 0x05;
  static constexpr uint8_t ACK_NACK_ID = 0x00;
  static constexpr uint8_t ACK_ACK_ID = 0x01;
  static constexpr uint8_t AID_CLASS = 0x0B;
  static constexpr uint8_t AID_INI_ID = 0x01;
  static constexpr uint16_t MAX_BINARY_PAYLOAD = 2048;
  static constexpr uint32_t BINARY_ACK_TIMEOUT_MS = 300;
  // UBX: CFG input is acknowledged "at least within one second" (IFD 3.9.1, 3.9.2).
  static constexpr uint32_t UBX_ACK_TIMEOUT_MS = 1000;
  // The whole vendor save sequence, in one budget on the shutdown path. A rail
  // cut waits this long whether or not the receiver answered, and longer only
  // for a save frame's own hold (Unicore CFGSAVE, one second after each send).
  static constexpr uint32_t TEXT_SAVE_BUDGET_MS = 1500;
  // Admission gate for the text state: its size plus this, in one internal
  // block, or the backend stays off (CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS).
  static constexpr size_t TEXT_STATE_HEADROOM = 1024;
  // A text plan whose commands went unanswered is sent again after this, then
  // twice and four times as long, up to TEXT_RETRY_MAX times; a duty wake
  // resends it anyway. furble's own values.
  static constexpr uint32_t TEXT_RETRY_MS = 30 * 1000;
  static constexpr uint8_t TEXT_RETRY_MAX = 3;
  // Read-back failures in a row, refusals aside, after which the read-back is
  // not trusted for the session (plan 388, fourth follow-up): one failure is a
  // reboot or a swap and the resend repairs it, so the next read matches; a
  // second in a row after a clean resend says the read cannot confirm the
  // plan, and each further try would cost a PAIR066 or CFGSYS reboot.
  static constexpr uint8_t TEXT_CHECK_MISS_MAX = 2;
  // Saves in a row whose next wake read-back did not match, after which no save
  // is written for the session: the save does not keep what the read checks,
  // so each one would rewrite the receiver's flash on every wake.
  static constexpr uint8_t TEXT_SAVE_MISS_MAX = 2;
  static constexpr uint8_t BINARY_ATTEMPTS = 3;
  static constexpr size_t MAX_CONFIG_COMMANDS = 16;
  static constexpr size_t NAVX_PAYLOAD_SIZE = 44;
  static constexpr uint32_t AID_CACHE_MAGIC = 0x46524149;
  static constexpr uint8_t AID_CACHE_VERSION = 1;
  static constexpr uint32_t AID_CACHE_WRITE_MS = 10 * 60 * 1000;
  static constexpr uint32_t AID_CACHE_MAX_AGE_MS = 24 * 60 * 60 * 1000;
  static constexpr int64_t GPS_EPOCH_UNIX = 315964800;
  static constexpr int GPS_LEAP_SECONDS = 18;

  static constexpr uint32_t GPS_BAUD_AUTO = 0;
  static constexpr uint32_t NO_RECEIVER_RETRY_MS = 60 * 1000;
  // Bound the initial ACQUIRING state. A silent fixed-baud receiver used to
  // hold NO_LIGHT_SLEEP and the 5 V rail forever because only a valid sentence
  // could leave ACQUIRING.
  static constexpr uint32_t ACQUIRE_TIMEOUT_MS = 30 * 1000;

  static constexpr uint8_t MON_CLASS = 0x0A;
  static constexpr uint8_t MON_HW_ID = 0x09;
  static constexpr uint16_t CFG_MSG_POLL_RATE = 0xFFFF;
  static constexpr uint32_t NAVX_MASK_DY_MODEL = 1 << 0;
  // CASIC CFG-NAVX payload offsets. The 44-byte layout is mask at 0,
  // dyModel at 4, fixMode at 5, minSVs at 6, maxSVs at 7, minCNO at 8,
  // iniFix3D at 10, minElev at 11, drLimit at 12, navSystem at 13.
  static constexpr size_t NAVX_DY_MODEL_OFFSET = GpsNavx::OFFSET_DY_MODEL;
  static constexpr size_t NAVX_NAV_SYSTEM_OFFSET = GpsNavx::OFFSET_NAV_SYSTEM;

  static constexpr uint32_t EPH_CACHE_MAGIC = 0x48504547;  // "GEPH"
  static constexpr uint8_t EPH_CACHE_VERSION = 1;
  static constexpr uint32_t EPH_CACHE_WRITE_MS = 60 * 60 * 1000;
  static constexpr uint32_t EPH_CACHE_MAX_AGE_MS = 4 * 60 * 60 * 1000;
  static constexpr uint32_t EPH_POLL_MS = 1500;
  static constexpr uint32_t EPH_REPLAY_GAP_MS = 30;
  // A receiver reporting this many successive readings behind the capture is
  // not waking up, it is wrong. Give the cache up rather than retry forever.
  // Sixteen at roughly one fix a second is a generous wake: a unit that has not
  // corrected its coarse clock by then is not going to.
  static constexpr uint8_t EPH_IMPLAUSIBLE_MAX = 16;
  static constexpr size_t EPH_MAX_BYTES = Casic::EphemerisCollector::MAX_BYTES;

  /** How long to wait for the receiver before sending the configuration. */
  static constexpr const uint32_t SETTLE_MS = 3000;

  /** How long to wait for a command to leave the UART. */
  static constexpr const uint32_t TX_MS = 100;

  /** Number of raw NMEA sentences kept for the debug page. */
  static constexpr const size_t SENTENCES = 8;

  /** Longest raw NMEA sentence kept for the debug page. */
  static constexpr const size_t SENTENCE_LEN = 96;

  typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t reserved[3];
    double latitude;
    double longitude;
    double altitude;
    int64_t utc_seconds;
    uint32_t capture_tick_ms;
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t centisecond;
    uint8_t flags;
    uint8_t reserved_tail[3];
  } aid_cache_t;

  typedef struct {
    uint8_t class_id;
    uint8_t message_id;
    std::vector<uint8_t> payload;
    std::string fallback;
    bool navx_query;
    size_t status_index;
    // UBX frame instead of CASIC, and the pause the receiver needs after its
    // acknowledgement before the next command (a CFG-SIGNAL change restarts
    // the GNSS subsystem, IFD 4.9.21).
    bool ubx = false;
    uint16_t settle_ms = 0;
    // A vendor text command (GpsText) instead of a CASIC or UBX frame. The
    // body, acknowledgement name and settle time live in text_command, and
    // class_id and message_id are unused for it. Both fields follow the
    // capability: their std::string is most of this struct's copy and destroy
    // code, which a text-off build must not carry.
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
    bool text = false;
    GpsText::Command text_command;
#endif
  } binary_command_t;

  static_assert(sizeof(aid_cache_t) == 56, "AID cache layout changed");

  typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t reserved[3];
    int64_t capture_utc;
    uint32_t capture_tick_ms;
    uint16_t frame_count;
    uint16_t byte_count;
  } eph_cache_header_t;

  void enable(void);
  void disable(void);
  void serviceSerial(void);
  void serviceConfig(void);
  void serviceCycle(void);
  void serviceProbe(void);
  void servicePoll(void);
  void processSerial(const uint8_t *data, size_t length);
  void processNmea(uint8_t *data, size_t length);
  void noteEphemerisDate(const uint8_t *data, size_t length, bool dateUpdated);
  static bool hasValidRmcDate(const std::string &sentence);
  void serviceBinary(const uint8_t *frame, size_t length);
  void updateMotion(void);
  bool wiredFixIsFresh(const status_t &status) const;

  /** Re-initialise the burst-period acquisition state. Holds m_CycleMutex. */
  void resetAcquisition(uint32_t now);
  void onProbeLocked(uint32_t now);
  void onProbeFailed(uint32_t now);

  /** Feed one whole NMEA sentence to the satellite parser. */
  void feedSatellite(const std::string &sentence);

  /** Poll and replay the CASIC ephemeris for GPS_ASSIST tier 2. */
  void armEphemerisReplay(void);
  void serviceEphemerisArm(void);
  static int64_t receiverUtc(const status_t &status);
  static uint32_t receiverDate(const status_t &status);
  void storeEphemeris(void);
  void loadEphemerisCache(void);

  void acquirePowerLock(void);
  void releasePowerLock(void);
  void beginBurst(uint32_t now);
  void finishBurst(uint32_t now);
  void beginWindow(uint32_t now);
  void enterStandby(uint32_t now);
  void enterRailOff(uint32_t now);
  void beginResync(uint32_t now);
  void finishMeasurement(void);
  void enterDegraded(void);
  TickType_t cycleWait(uint32_t now) const;

  uint8_t powerPolicy(void) const;
  uint8_t dutySeconds(void) const;
  uint32_t gpsRateInterval(void) const;
  bool dutyCycleEnabled(void) const;

  /** XOR checksum of every character between '$' and '*'. */
  static uint8_t checksum(const std::string &payload);

  /** CASIC binary checksum. The checksum is the sum of little endian words. */
  static uint32_t casicChecksum(uint8_t class_id,
                                uint8_t message_id,
                                uint16_t length,
                                const uint8_t *payload);

  /** Frame the payload as NMEA and write it to the receiver. */
  void sendCommand(const std::string &payload);

  /** Frame and write one CASIC binary message. */
  bool sendBinaryFrame(uint8_t class_id, uint8_t message_id, const std::vector<uint8_t> &payload);

  /** Send the $PCAS configuration commands for the current settings. */
  void configure(void);

  /** Run the configuration of the identified backend. */
  void applyConfiguration(void);

  struct counters_t {
    uint32_t chars;
    uint32_t passed;
    uint32_t failed;
  };
  /**
   * The parser counters alone. The GPS task polls them on every read pass, and
   * a full status_t snapshot there costs its frame and the NAV-PVT overlay on
   * the task's deepest path.
   */
  counters_t getCounters(void) const;

  /* Vendor text backend, src/FurbleGPSText.cpp. */
  /**
   * Send the three identification probes: UBX-MON-VER, $PQTMVERNO and
   * $PDTINFO. A receiver answers at most one of them.
   */
  void sendIdentifyProbes(void);
  /** Build the GpsText::Request the settings describe. */
  GpsText::Request textRequest(bool sentences) const;
  /** Queue a vendor text command as an acknowledged command, at the front when asked. */
  void enqueueTextConfig(const GpsText::Command &command, bool front = false);
  /** Write one framed vendor sentence. Empty frames are refused. */
  bool sendText(const GpsText::Command &command);
  /** Route one VENDOR piece from the demultiplexer. */
  void serviceText(const uint8_t *data, size_t length);
  /** Turn a plan into the configuration queue. */
  void configureQuectel(void);
  void configureUnicore(void);
  /** Report what the text plan decided; called once per configuration. */
  void publishTextPlan(const GpsText::Request &request,
                       uint16_t rate_ms,
                       uint8_t gnss,
                       bool gnss_refused,
                       bool sbas,
                       bool sbas_refused,
                       uint8_t platform,
                       bool platform_refused,
                       bool rate_refused,
                       bool psm_refused);
  /** Enter the vendor standby the backend documents, or report the refusal. */
  bool textStandby(uint32_t now);
  /**
   * Save the receiver's configuration before a planned power cut. Returns true
   * while the rail cut must wait for the answers.
   */
  bool textSave(uint32_t now);
  /** The blocking form for disable(), which runs with the GPS task parked. */
  void textSaveBlocking(void);
  /** Advance the save sequence. True once it finished, saved or refused. */
  bool textSaveService(uint32_t now);
  /** Send the save frame in flight and start its rail hold. */
  bool sendSaveFrame(uint32_t now);
  /** True while a save frame's rail hold has not run out. */
  bool textSaveHeld(uint32_t now) const;
  /** Record a finished save sequence in the status and the fingerprints. */
  void textSaveFinished(void);
  /** Offer one reply line to the save sequence, the check read included. */
  void textSaveLine(const GpsText::Line &line);
  /** Give back a save frame's rail hold once it is over. */
  void textReleaseHold(void);
  /** The receiver does not run the plan the ledger says: forget it and apply again. */
  void textCheckFailed(void);
  /** Apply the configuration again once the receiver talks. */
  void textReconfigure(void);
  /** Queue the dialect's identification read first when a wake asked for one. */
  void textQueueIdentify(const GpsText::Command &identify);
  /**
   * Note how a text configuration command ended. A command without a definite
   * answer leaves the receiver's state unknown, so nothing may be skipped or
   * saved on the strength of it.
   */
  void textConfigFinished(bool sysRead, bool check, GpsText::Op op, GpsText::Verdict verdict);
  /**
   * Count one read-back answer: matched, refused by the receiver, or neither
   * (a mismatch or no answer). skip says it was the read a SKIP sent rather
   * than the save's. True when a failure should be acted on, false for a match
   * and once the read-back is distrusted for the session.
   */
  bool textCheckOutcome(bool matched, bool refused, bool skip);
  /** Stop trusting the read-back for the session, and say why once. */
  void textDistrustCheck(const char *why);
  /** Forget the read-back bounds, for a new session or a different receiver. */
  void textResetBounds(void);
  /** Forget what the receiver runs; the next configuration pass sends it all. */
  void textForget(void);
  /**
   * Start a configuration plan. SEND: queue it. SKIP: the receiver is believed
   * to run it, and the check read is queued to confirm that. KEEP: it is
   * already going out.
   */
  GpsText::Ledger::Begin textBeginPlan(uint32_t fingerprint, const GpsText::Check &check);
  /** Queue the save commands the backend documents. */
  void textSaveQueueBuild(void);
  /** Restart the receiver with the backend's own command. */
  bool textRestart(uint8_t mode);
  /**
   * Bring the GNSS engine back after a rail cut the board refused.
   *
   * Only acts when this driver powered the GNSS off for a save that no cut
   * followed, which is the state a refused PMIC request leaves behind.
   */
  void textPowerBackOn(void);
  /** Drop the text identity, plan and counters. */
  void resetText(void);
  /** Allocate the text backend's fixed state. enable() calls this once. */
  bool ensureTextState(void);
  /** Free it, after the save path has run. disable() calls this once. */
  void freeTextState(void);
  /** The allocated state. Only call while it is known to be up. */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  text_state_t &text(void) { return *m_TextState; }
#endif
  /** Which vendor answered the identification probes, if any. */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  GpsText::Dialect textIdentity(void) const;
#endif

  /* UBX backend, src/FurbleGPSUbx.cpp. */
  void startDetect(uint32_t now);
  /** Advance detection. True once the backend is decided. */
  bool serviceDetect(uint32_t now);
  /**
   * Ask the receiver which signal bands its firmware implements.
   *
   * Sends one CFG-VALGET for the four L5 keys at the default layer and returns
   * false while the answer is outstanding. The caller retries the poll on the
   * probe's deadline, and a receiver that never answers stays at L1.
   */
  bool serviceCaps(uint32_t now);
  void configureUbx(void);
  /** Queue the payload of a codec-built CFG frame as an acknowledged command. */
  void enqueueUbxConfig(uint8_t message_id,
                        const std::vector<uint8_t> &frame,
                        uint16_t settle_ms = 0);
  bool sendUbx(const std::vector<uint8_t> &frame);
  void serviceUbx(const uint8_t *frame, size_t length);
  /** Overlay a fresh NAV-PVT on the parser snapshot. Holds m_GPSMutex. */
  void applyPvt(status_t &status) const;
  void resetUbx(void);
  /**
   * Save the receiver's BBR through UPD-SOS before a planned power cut, when
   * the board has no V_BCKP to keep it. Starts a non-blocking save on the GPS
   * task and returns true while the rail cut must wait for the answer.
   */
  bool beginSaveOnShutdown(uint32_t now);
  /** The blocking form for disable(), which runs with the GPS task parked. */
  void saveOnShutdownBlocking(void);
  /**
   * Cut the rail. When the board refused and a save-on-shutdown stopped the
   * GNSS, start it again: a stopped receiver on a live rail never resumes.
   */
  void railOffOrRestart(void);
  bool sendConfigFrame(const binary_command_t &command);
  uint32_t configAckTimeout(void) const;

  void enqueueConfig(uint8_t class_id,
                     uint8_t message_id,
                     const std::vector<uint8_t> &payload,
                     const std::string &fallback,
                     bool navx_query = false,
                     bool front = false,
                     bool ubx = false,
                     uint16_t settle_ms = 0);
  void startConfigCommand(void);
  void finishConfigCommand(config_state_t state);
  void handleNavxResponse(const uint8_t *payload, size_t length);
  void completeNavxQuery(void);

  void loadAidCache(void);
  void updateAidCache(const Camera::gps_t &gps, const Camera::timesync_t &timesync);
  static int64_t toUnixSeconds(const Camera::timesync_t &timesync);

  /** Store raw NMEA sentences while the debug page is open. */
  void captureSentences(const char *data, size_t length);

  typedef struct {
    Camera::gps_t gps;
    Camera::timesync_t timesync;
    uint32_t tick;
    double course_deg;
    double speed_mps;
    source_t source;
    bool course_valid;
    bool speed_valid;
    bool valid;
  } fix_cache_t;

  uart_port_t m_UART = UART_NUM_2;

#if !defined(FURBLE_NO_DISPLAY)
  lv_obj_t *m_Icon = NULL;
  const lv_image_dsc_t *m_IconSymbol = NULL;
  // last applied degraded tint state, so the periodic poll only re-tints the
  // status icon on a change and never re-invalidates it every update
  bool m_IconDegraded = false;
  lv_timer_t *m_Timer = NULL;
#endif

  TaskHandle_t m_Task = NULL;
  QueueHandle_t m_Queue = NULL;
  // Set once when uart_driver_install() fails. There is no queue and no task
  // after it, so every later getInstance() would only repeat the failed
  // install, enable() would hold a power lock for a receiver that cannot
  // answer, and any xQueueReceive() or xQueueReset() would reach a null queue.
  std::atomic<bool> m_UartInstallFailed = false;

  // Parks the GPS task while enable() or disable() resets task-owned UART,
  // parser, configuration, and cycle state. The task rechecks m_Enabled only
  // after acquiring this mutex so a stale pre-lock observation cannot enter a
  // service pass during a settings reload.
  std::mutex m_ServiceMutex;

  std::atomic<bool> m_Enabled = false;
  std::atomic<uint8_t> m_Fix {static_cast<uint8_t>(Fix::NONE)};
  std::atomic<bool> m_MotionEnabled {false};
  // Last state logged by updateMotion(), so a transition is logged once. The
  // stationary verdict itself lives in IMU::MotionSource, not here.
  std::atomic<bool> m_MotionStationary {false};
  std::atomic<uint8_t> m_Source {SOURCE_NONE};
  std::atomic<uint8_t> m_Satellites {0};
  std::atomic<uint32_t> m_HoldRemainingMs {0};
  std::atomic<uint32_t> m_HoldLimitMs {0};
  std::atomic<bool> m_Extrapolate {false};
  std::atomic<bool> m_ExternalDropped {false};
  bool m_HoldActive = false;
  uint32_t m_HoldStartTick = 0;
  fix_cache_t m_FixCache = {};
  external_fix_t m_ExternalFix = {};
  uint64_t m_ExternalFixReceivedMs = 0;
  bool m_HasExternalFix = false;
  mutable std::mutex m_ExternalMutex;
  external_fix_t m_CurrentFix = {};
  mutable std::mutex m_FixMutex;

  // cached GPX logging settings, no NVS reads on the periodic update path
  std::atomic<bool> m_LogEnabled = false;
  std::atomic<uint32_t> m_LogPeriodMs = 5000;
  uint32_t m_LastLoggedFix = 0;
  uint64_t m_LastLoggedStamp = 0;
  bool m_LogDropWarned = false;
  mutable TinyGPSPlus m_GPS;
  mutable std::mutex m_GPSMutex;

  uint8_t m_PowerPolicy = POWER_ALWAYS_ON;
  uint8_t m_DutySeconds = 0;
  // applied fix interval, cached from the rate setting at enable() so status
  // readers never perform an NVS read on a periodic path
  uint16_t m_RateMs = 0;
  cycle_state_t m_CycleState = cycle_state_t::DISABLED;
  bool m_BurstActive = false;
  bool m_DutyWake = false;
  bool m_HavePrediction = false;
  uint32_t m_BurstStart = 0;
  uint32_t m_LastSentence = 0;
  uint32_t m_NextBurst = 0;
  uint32_t m_WakeDeadline = 0;
  uint32_t m_ExpectedInterval = 0;
  uint32_t m_Window = 50;
  uint32_t m_BurstFailed = 0;
  uint32_t m_MeasureDeadline = 0;
  uint32_t m_ResyncDeadline = 0;
  // bounds a degraded retry probe, a stale prediction must not latch ACQUIRING
  uint32_t m_ProbeDeadline = 0;
  // bounds the initial acquisition after enable() or an autobaud lock
  uint32_t m_AcquireDeadline = 0;
  uint32_t m_AcquireSentences = 0;
  GpsDegradedRetry m_Degraded;
  uint32_t m_LastBurstStart = 0;
  std::array<uint32_t, 5> m_PeriodSamples = {};
  size_t m_PeriodCount = 0;
  uint8_t m_ConsecutiveBadBursts = 0;
  uint8_t m_CleanBursts = 0;
  std::atomic<uint32_t> m_BurstSequence = 0;
  std::atomic<uint32_t> m_FixSequence = 0;
  std::atomic<uint32_t> m_PushedSequence = 0;
#if defined(FURBLE_SIM)
  std::atomic<uint32_t> m_SimFreshFixesParsed = 0;
  std::atomic<uint32_t> m_SimDutyWakeFixesParsed = 0;
  /**
   * Set while serviceSerial() holds bytes it has not parsed and while
   * serviceCycle() may act on a duty request.
   */
  std::atomic<bool> m_SimDutyBusy = false;
#endif
  std::atomic<bool> m_CycleRequest = false;

  // serialises the cycle state between the GPS task and enable() or disable(),
  // never held across PMIC, UART or other blocking hardware setup. Readers never
  // take it, they read m_CycleStatus. The service passes take it blocking.
  mutable std::mutex m_CycleMutex;

  // What the status readers see: the cycle state, retry count, power policy,
  // duty and rate packed into one word, plus the last sentence tick. The GPS
  // task publishes both at the end of each service pass, and enable() and
  // disable() publish after a reset. The word is one coherent pass; the tick is
  // a separate load and may be one pass newer. No reader takes a lock, so none
  // can make the GPS task skip a pass. A reader that took m_CycleMutex once made
  // serviceSerial() drop a consumed UART event.
  std::atomic<uint64_t> m_CycleStatus {0};
  std::atomic<uint32_t> m_PublishedLastSentence {0};

  void publishCycleStatus(void);

#if FURBLE_HAS_GPS_BURST_LOCK
  // held only during a receive burst or the burst acquisition window
  std::mutex m_PowerLockMutex;
  std::optional<Power::Lock> m_PowerLock;
#endif

  std::atomic<bool> m_ConfigPending = false;
  uint32_t m_ConfigStart = 0;
  uint32_t m_ConfigChars = 0;
  std::deque<binary_command_t> m_ConfigQueue;
  std::optional<binary_command_t> m_ConfigInFlight;
  std::array<config_status_t, MAX_CONFIG_COMMANDS> m_ConfigStatus = {};
  size_t m_ConfigStatusCount = 0;
  size_t m_ConfigInFlightStatus = 0;
  uint8_t m_ConfigAttempts = 0;
  uint32_t m_ConfigSent = 0;
  bool m_ConfigFallbackUsed = false;
  bool m_ConfigNavxAcked = false;
  std::array<uint8_t, NAVX_PAYLOAD_SIZE> m_NavxPayload = {};
  bool m_NavxPayloadValid = false;
  mutable std::mutex m_ConfigMutex;
  std::mutex m_TxMutex;
  std::mutex m_UartMutex;

  std::vector<uint8_t> m_RxBuffer;
  std::vector<GpsDemux::Piece> m_DemuxPieces;

  std::atomic<uint8_t> m_AidMode = 0;
  aid_cache_t m_AidCache = {};
  bool m_AidCacheLoaded = false;
  bool m_AidCacheValid = false;
  bool m_AidCacheTickValid = false;
  bool m_AidCacheWriteValid = false;
  uint32_t m_AidCacheTick = 0;
  uint32_t m_AidCacheLastWrite = 0;
  mutable std::mutex m_AidMutex;

  std::atomic<bool> m_Capture = false;
  std::mutex m_CaptureMutex;
  std::array<std::string, SENTENCES> m_Sentences;
  size_t m_SentenceNext = 0;
  std::string m_Partial;

  // receiver detection and autobaud, touched only on the GPS task
  std::atomic<uint8_t> m_ReceiverState {static_cast<uint8_t>(receiver_state_t::UNKNOWN)};
  /** The one-shot "no GPS UART on this board" log guard. */
  bool m_NoUartLogged = false;
  std::atomic<uint32_t> m_DetectedBaud {0};
  Casic::Autobaud m_Autobaud;
  std::atomic<bool> m_ProbePending = false;
#if defined(FURBLE_SIM)
  std::atomic<uint32_t> m_SimIdleWakes {0};
  std::atomic<uint32_t> m_SimTimeouts {0};
#endif
  uint32_t m_NoReceiverRetryAt = 0;
  bool m_NoReceiverRetried = false;

  // satellite detail parsing, armed while the diagnostics page is open
  std::atomic<bool> m_SatCapture = false;
  std::mutex m_SatMutex;
  Casic::NmeaSatellites m_SatTable;

  // tier 2 ephemeris cache: poll while a fix is held, replay on the next enable
  std::atomic<bool> m_EphCapture = false;
  Casic::EphemerisCollector m_EphCollector;
  std::mutex m_EphMutex;
  std::vector<uint8_t> m_EphReplay;
  std::vector<std::pair<size_t, size_t>> m_EphReplaySpans;
  size_t m_EphReplayIndex = 0;
  uint32_t m_EphReplayNext = 0;
  int64_t m_EphCaptureUtc = 0;
  // Replay waits for the receiver's own clock before it commits, so arming and
  // sending are two steps.
  bool m_EphReplayArmed = false;
  // Sequence of complete, checksum-valid TinyGPS++ RMC dates with nonempty date
  // fields. The empty pre-fix RMC retains the previous date and adds no entry.
  uint32_t m_EphDateSequence = 0;
  // Sequence snapshot taken when replay was armed. A receiver can correct its
  // clock by minutes while staying on the same UTC day.
  uint32_t m_EphArmDateSequence = 0;
  // NMEA bytes carried across UART reads while looking for a complete RMC. The
  // buffer is bounded to SENTENCE_LEN; overlong or unterminated noise is dropped.
  std::string m_EphNmeaPartial;
  // Carry parser commit evidence until the corresponding CR/LF sentence
  // terminator arrives, including when those bytes cross UART reads.
  bool m_EphNmeaCommitPending = false;
  // The UTC of the last reading that came back implausible. Once a date has
  // committed after the arm the receiver is proven to be sending real dates, so
  // re-entry keys on the reported UTC from then on. Keying on the date again
  // would never re-trigger for a cold clock behind the capture by minutes on
  // the same UTC day, which is the dominant case: the cache is four hours old
  // at most, and a waking receiver corrects itself in a couple of sentences,
  // which cannot change the date.
  int64_t m_EphImplausibleUtc = 0;
  // Consecutive implausible readings before the cache is given up on.
  uint8_t m_EphImplausible = 0;
  bool m_EphPolled = false;
  bool m_EphPollActive = false;
  uint32_t m_EphPollDeadline = 0;
  uint32_t m_EphLastPoll = 0;

  // pending CFG-NAVX masked writes, applied in one query-modify-write
  bool m_NavxConstelSet = false;
  uint8_t m_NavxConstelVal = 0;
  bool m_NavxDyModelSet = false;
  uint8_t m_NavxDyModelVal = 0;

  // UBX backend. m_Backend is written only on the GPS task and by enable() or
  // disable() with the task parked.
  std::atomic<uint8_t> m_Backend {static_cast<uint8_t>(backend_t::UNKNOWN)};
  Ubx::Detect m_Detect;
#if FURBLE_GPS_L5
  // which signal bands the receiver implements, and how furble learned it
  Ubx::CapsProbe m_CapsProbe;
  // an answer is waiting for the next serviceConfig() pass, GPS task only
  bool m_CapsAnswered = false;
  bool m_CapsAnswerL5 = false;
#endif
  // the next configuration command waits for this tick
  Ubx::Settle m_ConfigSettle;
  // the values the closing VALGET must read back
  std::vector<Ubx::KeyValue> m_UbxExpected;
  // NAV-PVT, guarded by m_GPSMutex like the NMEA parser it overlays
  Ubx::NavPvt m_UbxPvt = {};
  uint32_t m_UbxPvtTick = 0;
  bool m_UbxPvtValid = false;
  std::atomic<uint32_t> m_UbxPvtCount {0};
  // receiver identity and protocol results, guarded by m_UbxMutex
  mutable std::mutex m_UbxMutex;
  Ubx::MonVer m_UbxVersion;
  bool m_UbxHaveVersion = false;
  /** What the receiver can do, confirmed by the capability probe. */
  Ubx::Caps m_UbxCaps = Ubx::CAPS_UNKNOWN;
  /** Was the band set confirmed by the probe, or only hinted by MON-VER? */
  bool m_UbxCapsProbed = false;
  uint8_t m_UbxSosRestore = 0xff;
  uint8_t m_UbxSosBackup = 0;
  uint8_t m_UbxVerified = 0;
  uint32_t m_UbxNaks = 0;
  Ubx::PlanSummary m_UbxPlan = {};
  bool m_UbxConfigured = false;
  bool m_UbxAna = false;
  bool m_UbxHaveSat = false;
  std::array<uint8_t, 7> m_UbxSatView = {};
  std::array<uint8_t, 7> m_UbxSatUsed = {};
  // a rail cut waiting for the UPD-SOS answer, GPS task only
  bool m_RailOffPending = false;
  // CFG-RST GNSS stop sent for a save-on-shutdown, not yet followed by a cut
  bool m_UbxStopped = false;
  uint32_t m_RailOffDeadline = 0;

  // Vendor text backend. m_TextIdentity is written on the GPS task and by
  // enable() and disable() with the task parked; everything under m_TextMutex
  // is read by the console through getTextStatus().
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  std::atomic<uint8_t> m_TextIdentity {static_cast<uint8_t>(GpsText::Dialect::NONE)};
  mutable std::mutex m_TextMutex;
#endif
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  /**
   * The vendor text backend's fixed state, allocated on the heap.
   *
   * It is about 300 bytes of two sessions, a status snapshot, a command queue
   * and one session's command, which on the classic ESP32 boards comes out of a
   * DRAM budget with 512 bytes of headroom by design (tools/size_budget.json).
   * enable() allocates it before the UART task configures anything, and
   * disable() frees it after the save path has run, so a GPS-off board does not
   * carry it. Null means the text backend is not up: every entry point checks,
   * and getTextStatus() answers an empty record.
   */
  struct text_state_t {
    GpsText::Session session;      /**< the configuration command in flight */
    GpsText::Session save_session; /**< the shutdown save sequence */
    std::vector<GpsText::Command> save_queue;
    text_status_t status = {};
    size_t save_next = 0;
    bool save_refused = false;
    /** PAIR003 powered the GNSS off and no rail cut followed. */
    bool stopped = false;
    /**
     * Rail stays on until this tick: a save frame's settle_ms after it was
     * sent (UC 3.3 Table 3-24 page 47). Valid while save_hold is set.
     */
    uint32_t save_hold_until = 0;
    bool save_hold = false;
    /**
     * What the receiver runs and what its flash holds, by plan fingerprint
     * (GpsText::Ledger). GPS-task state: a plan it says the receiver runs is
     * not sent again, and only a running plan the flash lacks is saved.
     */
    GpsText::Ledger ledger;
    /**
     * A restart was sent from another task. The GPS task forgets the ledger
     * and applies the plan again on its next pass, because a Unicore $RESET
     * drops an unsaved configuration (UC 3.3 Table 3-24 page 47).
     */
    std::atomic<bool> restarted {false};
    /** The plan's read-back, sent on a SKIP and before every save. */
    GpsText::Check check;
    /** The check read in the save sequence matched. */
    bool check_ok = false;
    /** The save sequence stopped without saving and without a refusal. */
    bool save_aborted = false;
    /** The next save frame waits for a read's settle window. */
    uint32_t save_wait_until = 0;
    bool save_wait = false;
    /** A rail wake or a retry asks for the identification read again. */
    bool wake_identify = false;
    /** A spoiled plan is sent again at retry_at, at most TEXT_RETRY_MAX times. */
    uint32_t retry_at = 0;
    bool retry_armed = false;
    uint8_t retries = 0;
    /** The constellation mask the Unicore CFGSYS write is built for. */
    uint8_t sys_gnss = 0;
    /** Read-back failures in a row that no refusal explains. */
    uint8_t check_misses = 0;
    /** The read-back is distrusted for the session (TEXT_CHECK_MISS_MAX). */
    bool check_distrusted = false;
    /** A save finished and the read on the next SKIP is still to come. */
    bool save_unverified = false;
    /** Saves in a row the next SKIP read did not confirm. */
    uint8_t save_misses = 0;
    /** No save is written for the session (TEXT_SAVE_MISS_MAX). */
    bool save_distrusted = false;
  };
#endif
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  text_state_t *m_TextState = nullptr;
#endif

  // MON-HW interference snapshot, hardware-tuning-pending
  std::atomic<bool> m_MonHwPending = false;
  std::mutex m_MonHwMutex;
  Casic::MonHw m_MonHw = {};
  bool m_MonHwHave = false;
  std::array<uint8_t, 60> m_MonHwRaw = {};
  size_t m_MonHwRawLen = 0;
};
}  // namespace Furble

extern "C" {
void gps_task(void *param);
}

#endif
