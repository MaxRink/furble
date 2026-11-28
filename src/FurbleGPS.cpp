#include <algorithm>
#include <limits>

#include <TinyGPS++.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <utility>

#if !defined(FURBLE_NO_DISPLAY)
#include <lvgl.h>

#include "icons.h"
#endif

#include "FurbleBoard.h"
#include "FurbleBoardCaps.h"
#include "FurbleConsole.h"
#include "FurbleControl.h"
#include "FurbleGPS.h"
#include "FurbleGPSFreshness.h"
#include "FurbleGPSHold.h"
#include "FurbleGPX.h"
#include "FurblePlatform.h"
#include "FurblePower.h"
#include "FurbleSD.h"
#include "FurbleSettings.h"
#include "FurbleTimeKeeper.h"
#include "FurbleTypes.h"
#include "FurbleUI.h"
#include "FurbleWiFi.h"
#include "Preferences.h"
#include "protocol/GpsNavx.h"

namespace {

constexpr size_t BINARY_HEADER_SIZE = 6;
constexpr size_t BINARY_CHECKSUM_SIZE = 4;
constexpr size_t BINARY_FRAME_OVERHEAD = BINARY_HEADER_SIZE + BINARY_CHECKSUM_SIZE;
constexpr uint8_t BINARY_SYNC_0 = 0xBA;
constexpr uint8_t BINARY_SYNC_1 = 0xCE;

uint16_t readU16(const uint8_t *data) {
  return static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8);
}

void writeU16(uint8_t *data, uint16_t value) {
  data[0] = static_cast<uint8_t>(value & 0xff);
  data[1] = static_cast<uint8_t>((value >> 8) & 0xff);
}

void writeU32(uint8_t *data, uint32_t value) {
  data[0] = static_cast<uint8_t>(value & 0xff);
  data[1] = static_cast<uint8_t>((value >> 8) & 0xff);
  data[2] = static_cast<uint8_t>((value >> 16) & 0xff);
  data[3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

template <typename T>
void writeValue(std::vector<uint8_t> &data, size_t offset, const T &value) {
  std::memcpy(data.data() + offset, &value, sizeof(value));
}

bool validCoordinate(double value, double min, double max) {
  return std::isfinite(value) && (value >= min) && (value <= max);
}

}  // namespace

#if defined(FURBLE_SIM)
#include <chrono>
#include <memory>
#include <thread>

#include "driver.h"
#include "heap_count.h"
#include "power_profiler.h"
#define FURBLE_SIM_GPS_STATE(state) Furble::Sim::profilerSetGpsState(state)
#define FURBLE_SIM_TIMER_FIRE(name) Furble::Sim::profilerTimerFire(name)
#define FURBLE_SIM_GPS_READER_HOLD() Furble::Sim::gpsReaderHold()
namespace {
// Marks the GPS task while it holds bytes it has not parsed or may act on a
// duty request, for gps.duty_settled.
struct SimDutyScope {
  std::atomic<bool> &busy;
  explicit SimDutyScope(std::atomic<bool> &flag) : busy(flag) { busy.store(true); }
  ~SimDutyScope() { busy.store(false); }
  SimDutyScope(const SimDutyScope &) = delete;
  SimDutyScope &operator=(const SimDutyScope &) = delete;
};
}  // namespace
#define FURBLE_SIM_DUTY_SCOPE() const SimDutyScope simDutyScope(m_SimDutyBusy)
#else
#define FURBLE_SIM_GPS_STATE(state) ((void)0)
#define FURBLE_SIM_TIMER_FIRE(name) ((void)0)
#define FURBLE_SIM_GPS_READER_HOLD() ((void)0)
#define FURBLE_SIM_DUTY_SCOPE() ((void)0)
#endif

void gps_task(void *param) {
  Furble::GPS *gps = static_cast<Furble::GPS *>(param);
  gps->task();
}

namespace Furble {

namespace {
constexpr uint32_t GPS_TASK_STACK_RELEASE = 4096;
// A debug build's stack protector and -Os frames reach 4,256 bytes on the
// Waveshare debug build (plan 314 PR 4c). tools/stack_budget.json reads both.
#if defined(FURBLE_DEBUG_BUILD)
constexpr uint32_t GPS_TASK_STACK_DEBUG_EXTRA = 256;
#else
constexpr uint32_t GPS_TASK_STACK_DEBUG_EXTRA = 0;
#endif
constexpr uint32_t GPS_TASK_STACK = GPS_TASK_STACK_RELEASE + GPS_TASK_STACK_DEBUG_EXTRA;
constexpr uint32_t BURST_GAP_MS = 75;
constexpr uint32_t WINDOW_DEFAULT_MS = 50;
constexpr uint32_t WINDOW_MIN_MS = 20;
constexpr uint32_t WINDOW_WIDEN_MS = 25;
constexpr uint32_t WINDOW_SHRINK_MS = 10;
constexpr uint8_t CLEAN_BURSTS_TO_SHRINK = 10;
constexpr uint8_t BAD_BURSTS_TO_RESYNC = 3;
constexpr uint32_t UNKNOWN_MEASURE_MS = 5000;
constexpr uint32_t MIN_WAKE_WAIT_MS = 5000;
constexpr uint32_t MIN_CYCLE_WAIT_MS = 10;

// how long the GPS task sleeps once the autobaud ladder has given up for good
constexpr uint32_t ABSENT_IDLE_WAIT_MS = 60 * 1000;
// how long a degraded retry keeps the lock and looks for a burst before it
// gives up again, a couple of 1 Hz frames plus slack
constexpr uint32_t DEGRADED_PROBE_MS = 6000;

bool tickReached(uint32_t now, uint32_t target) {
  return static_cast<int32_t>(now - target) >= 0;
}

uint32_t tickUntil(uint32_t now, uint32_t target) {
  return tickReached(now, target) ? 0 : target - now;
}

uint32_t tickDistance(uint32_t first, uint32_t second) {
  const int32_t delta = static_cast<int32_t>(first - second);
  return delta < 0 ? static_cast<uint32_t>(-delta) : static_cast<uint32_t>(delta);
}

void wakeGPSService(QueueHandle_t queue) {
  if (queue == nullptr) {
    return;
  }
  // Settings transitions set m_Enabled false before sending this private
  // event. The task discards it under the service mutex, so it exists only to
  // cancel an idle UART receive without waiting for the next tick deadline.
  const uart_event_t wake = {.type = UART_DATA, .size = 0};
  xQueueSendToFront(queue, &wake, 0);
}

}  // namespace

GPS &GPS::getInstance() {
  static GPS instance;

  if ((instance.m_Task == NULL) && !instance.m_UartInstallFailed.load()) {
    // The board profile names where the GPS UART pins come from: the M5
    // boards ask M5Unified's pin table, a board M5Unified cannot describe
    // reads its own row, and a board whose Port A belongs to another
    // peripheral names no source at all.
    int8_t rx = -1;
    int8_t tx = -1;
    if (!Board::gpsPins(rx, tx)) {
      // No GPS UART on this board, so no pin may be claimed: uart_set_pin on
      // the Core's 22/21 would take the internal I2C bus from the IP5306 and
      // the MPU6886, and GPIO13 on the Waveshare ESP32-S3-ETH is the W5500 SPI
      // clock. Report the receiver absent and install nothing; every entry
      // point below returns early while the task is missing.
      if (!instance.m_NoUartLogged) {
        instance.m_NoUartLogged = true;
        ESP_LOGI(LOG_TAG, "No GPS UART on this board.");
      }
      instance.m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
      return instance;
    }

    const int baud = Settings::load<Settings::GPS_BAUD>();
    const uart_config_t uart_config = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
#if defined(FURBLE_M5STICKS3) || defined(CONFIG_IDF_TARGET_ESP32S3)
        // XTAL keeps the baud stable while DFS scales the APB clock. It is also
        // the only valid choice on the ESP32-S3, which has no REF_TICK source,
        // so the headless S3 profile lands here too.
        .source_clk = UART_SCLK_XTAL,
#else
        .source_clk = UART_SCLK_REF_TICK,
#endif
        .flags = {},
    };
    const esp_err_t uartErr = uart_driver_install(instance.m_UART, BUFFER_SIZE, 0, QUEUE_SIZE,
                                                  &instance.m_Queue, ESP_INTR_FLAG_IRAM);
    if (uartErr != ESP_OK) {
      // Nothing below this line can run without the driver: no receive queue,
      // no port to configure, no task. Report the receiver absent through the
      // state the diagnostics page and the console read, so a boot with a
      // failed install reads the same everywhere instead of a task blocking on
      // a null queue. The flag stops the next getInstance() from retrying, and
      // nothing was allocated, so there is nothing to undo.
      // Name and code, because release boards build without the esp_err name
      // table and esp_err_to_name() then returns "UNKNOWN ERROR" (plan 106).
      ESP_LOGE(LOG_TAG, "Failed to install gps uart: %s (0x%x)", esp_err_to_name(uartErr),
               static_cast<unsigned>(uartErr));
      // Clear the handle before the flag publishes the failure. The driver
      // writes the event queue into *uart_queue and then deletes it when the
      // interrupt allocation fails, so a failed install can leave a dangling
      // handle. A task that saw the flag first could otherwise reach reset()
      // and xQueueReset() a queue that no longer exists.
      instance.m_Queue = NULL;
      instance.m_UartInstallFailed.store(true);
      instance.m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
      return instance;
    }

    uart_param_config(instance.m_UART, &uart_config);
    uart_set_pin(instance.m_UART, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    uart_enable_pattern_det_baud_intr(instance.m_UART, '\n', 1, 9, 0, 0);
    uart_pattern_queue_reset(instance.m_UART, QUEUE_SIZE);
    uart_flush(instance.m_UART);

    BaseType_t err = xTaskCreate(gps_task, LOG_TAG, GPS_TASK_STACK, &instance, 3, &instance.m_Task);
    if (err != pdTRUE) {
      ESP_LOGE(LOG_TAG, "Failed to create gps task.");
      abort();
    }
  }

  return instance;
}

void GPS::init(void) {
  getInstance().reloadSetting();
}

void GPS::setIcon(lv_obj_t *icon) {
#if !defined(FURBLE_NO_DISPLAY)
  m_Icon = icon;
#else
  (void)icon;
#endif
}

void GPS::reset(void) {
  // The parser buffer does not depend on the driver.
  m_RxBuffer.clear();

  // A failed uart_driver_install() leaves no queue to reset, and xQueueReset()
  // on a null handle is an assert on hardware.
  if (m_Queue == NULL) {
    return;
  }

  uart_flush(m_UART);
  xQueueReset(m_Queue);
}

void GPS::task(void) {
  while (true) {
    std::unique_lock<std::mutex> serviceLock(m_ServiceMutex);
    if (!m_Enabled) {
      serviceLock.unlock();
      releasePowerLock();
      // Sleep until enable() or disable() wakes the service. The old 100 ms
      // delay woke the task ten times a second for no work while GPS is off.
#if defined(FURBLE_SIM)
      m_SimIdleWakes++;
#endif
      uart_event_t idleEvent;
      xQueueReceive(m_Queue, &idleEvent, portMAX_DELAY);
      continue;
    }

    // Autobaud detection and the no-receiver retry run ahead of the power
    // cycle. While the ladder probes, feed the serial parser so the sentence
    // counter can climb, but hold the cycle and configuration paths until a
    // receiver is found. When nothing answers, idle without spinning.
    serviceProbe();
    auto rstate = static_cast<receiver_state_t>(m_ReceiverState.load());
    bool absent = (rstate == receiver_state_t::ABSENT);
    const bool detecting = (rstate == receiver_state_t::DETECTING);

    if (!absent && !detecting) {
      serviceCycle();
      // onProbeFailed() can publish ABSENT inside serviceCycle(). Refresh the
      // state before configuration, polling, or a queued UART event can touch
      // the receiver after the rail and lock have been dropped.
      rstate = static_cast<receiver_state_t>(m_ReceiverState.load());
      absent = (rstate == receiver_state_t::ABSENT);
      if (!absent && (rstate != receiver_state_t::DETECTING)) {
        serviceConfig();
        servicePoll();
      }
    }

    // publish before blocking, so readers see this pass while the task waits
    publishCycleStatus();
    uart_event_t event;
    const bool gotEvent =
        xQueueReceive(m_Queue, &event, cycleWait(Platform::getInstance().tick())) == pdTRUE;
    if (!gotEvent) {
#if defined(FURBLE_SIM)
      m_SimTimeouts++;
#endif
    }
    if (gotEvent) {
      if (!m_Enabled) {
        continue;
      }
      switch (event.type) {
        case UART_DATA:
          if (!absent) {
            serviceSerial();
          }
          break;
        case UART_FIFO_OVF:
          ESP_LOGW(LOG_TAG, "GPS HW FIFO overflow");
          reset();
          break;
        case UART_BUFFER_FULL:
          ESP_LOGW(LOG_TAG, "GPS ring buffer full");
          reset();
          break;
        case UART_BREAK:
          ESP_LOGW(LOG_TAG, "GPS rx break");
          break;
        case UART_PARITY_ERR:
          ESP_LOGE(LOG_TAG, "GPS parity error");
          break;
        case UART_FRAME_ERR:
          ESP_LOGE(LOG_TAG, "GPS frame error");
          break;
        case UART_PATTERN_DET:
          if (!absent) {
            serviceSerial();
          }
          break;
        default:
          ESP_LOGW(LOG_TAG, "unknown uart event type: %d", event.type);
          break;
      }
    }

    if (!absent && !detecting) {
      serviceConfig();
      servicePoll();
      serviceCycle();
    }
    publishCycleStatus();
  }
}

void GPS::resetAcquisition(uint32_t now) {
  m_CycleState = cycle_state_t::ACQUIRING;
  m_BurstActive = false;
  m_DutyWake = false;
  m_HavePrediction = false;
  m_BurstStart = 0;
  m_LastSentence = 0;
  m_NextBurst = 0;
  m_WakeDeadline = 0;
  m_ExpectedInterval = m_RateMs;
  m_Window = WINDOW_DEFAULT_MS;
  m_BurstFailed = 0;
  m_MeasureDeadline = 0;
  m_ResyncDeadline = 0;
  m_ProbeDeadline = 0;
  m_AcquireDeadline = 0;
  m_AcquireSentences = 0;
  m_Degraded.reset();
  m_LastBurstStart = 0;
  m_PeriodSamples.fill(0);
  m_PeriodCount = 0;
  m_ConsecutiveBadBursts = 0;
  m_CleanBursts = 0;
  m_BurstSequence = 0;
  m_FixSequence = 0;
  m_PushedSequence = 0;
#if defined(FURBLE_SIM)
  m_SimFreshFixesParsed = 0;
  m_SimDutyWakeFixesParsed = 0;
#endif
  m_CycleRequest = false;
  (void)now;
}

void GPS::enable(void) {
  // No task means nothing to configure or park, for either cause: the board
  // names no GPS UART (GpsPinSource::NONE), or uart_driver_install() failed.
  // Both leave the receiver absent and arm nothing: no cycle, no configuration,
  // no power lock, no allocation.
  if (m_Task == NULL) {
    if (m_UartInstallFailed.load()) {
      // The install failed on a board that does have a port, so the stored
      // setting still owns m_Enabled and only the receiver is absent (#509).
      m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
      return;
    }
    // The board has no port at all, so no stored enable state may claim one.
    m_Enabled = false;
    m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
    return;
  }

  const uint32_t baud = Settings::load<Settings::GPS_BAUD>();
  const uint8_t policy = powerPolicy();
  const uint8_t duty = dutySeconds();
  const uint32_t rate = gpsRateInterval();
  const bool autobaud = (baud == GPS_BAUD_AUTO);

  // park the GPS task first, m_Enabled gates every cycle entry point
  m_Enabled = false;
  wakeGPSService(m_Queue);
  const std::lock_guard<std::mutex> serviceLock(m_ServiceMutex);

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  // The vendor text backend's fixed state lives on the heap, not in .bss: about
  // 300 bytes that the classic ESP32 DRAM budget cannot spare. It is allocated
  // here, before the UART task is woken and before any gate measures free bytes,
  // and released at the end of disable(). A failed allocation leaves the text
  // backends off and the NMEA and UBX paths untouched.
  (void)ensureTextState();
#endif

  m_AidMode.store(Settings::load<Settings::GPS_ASSIST>());
  loadAidCache();
  loadEphemerisCache();
  m_ConfigQueue.clear();
  m_ConfigInFlight.reset();
  m_ConfigFallbackUsed = false;
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;
  m_EphPolled = false;
  m_EphPollActive = false;
  m_EphCapture = false;
  m_EphNmeaPartial.clear();
  m_EphNmeaCommitPending = false;
  m_EphReplayArmed = false;
  m_MonHwPending = false;
  resetUbx();
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  resetText();
#endif
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    m_ConfigStatusCount = 0;
  }

  // The M5Stack Unit GPS v1.1 ships at 115200, so a fresh Auto boot probes the
  // fast rate first. A stored fixed baud skips the ladder entirely.
  const uint32_t initialBaud = autobaud ? Casic::Autobaud::LADDER[0] : baud;
  uart_set_baudrate(m_UART, initialBaud);
  reset();

  // Ensure the rail is on; no mutex may be held across the PMIC access. On the
  // StickC and StickC Plus it already is: M5Unified calls
  // Power.setExtOutput(cfg.output_power) with the default output_power = true
  // during M5.begin(), which reaches AXP192 EXTEN, and M5GFX also writes
  // 0x12 = 0x4D (bit 6 is EXTEN) in the same boot. So the receiver has been
  // powered since boot and this call normally changes nothing. It is not a
  // power-on edge, so nothing below may depend on the receiver having
  // restarted; the acquisition deadline is anchored to this call instead
  // (plan 350).
  setRailPower(true);

  {
    // serialise against a cycle pass still running on the GPS task
    std::lock_guard<std::mutex> guard(m_CycleMutex);

    m_PowerPolicy = policy;
    m_DutySeconds = duty;
    // cached so the status readers never reach NVS on a periodic path
    m_RateMs = static_cast<uint16_t>(rate);
    const uint32_t now = Platform::getInstance().tick();
    resetAcquisition(now);
    m_AcquireDeadline = now + ACQUIRE_TIMEOUT_MS;
    m_AcquireSentences = getCounters().passed;

    m_NoReceiverRetried = false;
    m_NoReceiverRetryAt = 0;

    if (autobaud) {
      // the ladder runs on the GPS task, arm it and hold configuration until a
      // receiver is found
      m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::DETECTING));
      m_DetectedBaud.store(0);
      m_ProbePending.store(true);
      m_ConfigPending = false;
    } else {
      m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::PRESENT));
      m_DetectedBaud.store(baud);
      m_ProbePending.store(false);

      // the receiver is not ready for commands yet, ask the GPS task to
      // configure it once sentences arrive
      m_ConfigChars = getCounters().chars;
      m_ConfigStart = Platform::getInstance().tick();
      m_ConfigPending = true;

      // A stored fixed baud is only a claim that a receiver is attached. The
      // acquisition deadline armed above bounds the wait for the first valid
      // sentence on this path too.
    }
  }
  publishCycleStatus();

  m_Enabled = true;
  // reset() cleared the queue, so the cancellation wake sent before it is gone.
  // Publish a fresh wake after m_Enabled becomes true: otherwise a silent
  // receiver leaves the task blocked in an indefinite receive, the acquisition
  // deadline never runs, and the wake lock stays held.
  wakeGPSService(m_Queue);
  FURBLE_SIM_GPS_STATE("acquiring");
  acquirePowerLock();
}

void GPS::serviceProbe(void) {
  if (!m_Enabled) {
    return;
  }

  const uint32_t now = Platform::getInstance().tick();

  if (m_ProbePending.exchange(false)) {
    const Casic::Autobaud::Action action = m_Autobaud.begin(now, getCounters().passed);
    if (action.change) {
      uart_set_baudrate(m_UART, action.baud);
      reset();
    }
    m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::DETECTING));
    return;
  }

  if (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::DETECTING) {
    const Casic::Autobaud::Action action = m_Autobaud.service(now, getCounters().passed);
    if (action.change) {
      uart_set_baudrate(m_UART, action.baud);
      reset();
    }
    switch (m_Autobaud.state()) {
      case Casic::Autobaud::State::LOCKED:
        onProbeLocked(now);
        break;
      case Casic::Autobaud::State::NO_RECEIVER:
        onProbeFailed(now);
        break;
      default:
        break;
    }
    return;
  }

  // one retry after 60 s, then leave an absent unit alone
  if ((static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT)
      && !m_NoReceiverRetried && tickReached(now, m_NoReceiverRetryAt)) {
    // Already on the GPS task, so start the ladder here rather than deferring
    // through m_ProbePending. Deferring would idle for a whole retry interval
    // before the first step ran, because an absent receiver has nothing else
    // to wake the task for.
    m_NoReceiverRetried = true;
    setRailPower(true);
    const Casic::Autobaud::Action action = m_Autobaud.begin(now, getCounters().passed);
    uart_set_baudrate(m_UART, action.baud);
    reset();
    m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::DETECTING));
  }
}

void GPS::onProbeLocked(uint32_t now) {
  const uint32_t baud = m_Autobaud.baud();
  m_DetectedBaud.store(baud);
  ESP_LOGI(LOG_TAG, "GPS autobaud locked at %lu", static_cast<unsigned long>(baud));
  // a new lock can be a different receiver, identify it again
  m_Backend.store(static_cast<uint8_t>(backend_t::UNKNOWN));
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  // and nothing is known about what it runs or what its flash holds
  resetText();
#endif

  {
    std::lock_guard<std::mutex> guard(m_CycleMutex);
    resetAcquisition(now);
    m_AcquireDeadline = now + ACQUIRE_TIMEOUT_MS;
    m_AcquireSentences = getCounters().passed;
    m_ConfigChars = getCounters().chars;
    m_ConfigStart = now;
    m_ConfigPending = true;
  }

  // publish PRESENT last so the task resumes the cycle only once state is set
  m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::PRESENT));
  acquirePowerLock();
}

void GPS::onProbeFailed(uint32_t now) {
  ESP_LOGW(LOG_TAG, "GPS receiver not detected");
  m_DetectedBaud.store(0);
  m_ConfigPending = false;

  {
    std::lock_guard<std::mutex> guard(m_CycleMutex);
    m_CycleState = cycle_state_t::DISABLED;
    m_BurstActive = false;
    m_CycleRequest = false;
  }

  // drop the rail so an absent unit does not hold power on, then idle
  setRailPower(false);
  releasePowerLock();
  m_NoReceiverRetryAt = now + NO_RECEIVER_RETRY_MS;
  m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
}

void GPS::acquirePowerLock(void) {
#if FURBLE_HAS_GPS_BURST_LOCK
  if (!gpsPowerLockRequired(m_Enabled.load(), m_CycleState == cycle_state_t::DEGRADED)) {
    return;
  }

  std::lock_guard<std::mutex> guard(m_PowerLockMutex);
  if (!m_PowerLock.has_value()) {
    m_PowerLock.emplace(Power::LockType::NO_LIGHT_SLEEP, POWER_LOCK_OWNER);
  }
#endif
}

void GPS::releasePowerLock(void) {
#if FURBLE_HAS_GPS_BURST_LOCK
  std::lock_guard<std::mutex> guard(m_PowerLockMutex);
  m_PowerLock.reset();
#endif
}

uint8_t GPS::powerPolicy(void) const {
  const uint8_t policy = Settings::load<Settings::GPS_POWER>();
  return policy <= POWER_RAIL_CYCLE ? policy : POWER_ALWAYS_ON;
}

uint8_t GPS::dutySeconds(void) const {
  const uint8_t seconds = Settings::load<Settings::GPS_DUTY>();
  for (const uint8_t supported : DUTY_SECONDS) {
    if (supported == seconds) {
      return seconds;
    }
  }
  return 0;
}

uint32_t GPS::gpsRateInterval(void) const {
  const uint8_t rate = Settings::load<Settings::GPS_RATE>();
  return (rate < RATE_MS.size()) ? RATE_MS[rate] : 0;
}

bool GPS::dutyCycleEnabled(void) const {
  return ((m_PowerPolicy == POWER_STANDBY) || (m_PowerPolicy == POWER_RAIL_CYCLE))
         && (m_DutySeconds > 0);
}

TickType_t GPS::cycleWait(uint32_t now) const {
  // Fallback housekeeping tick. Every state that has a real deadline shrinks
  // this below, so a known 10 s window no longer wakes the task at 10 Hz.
  uint32_t wait = 1000;

  // Nothing answered the autobaud ladder. The rail is off and the power lock
  // is released, so the only thing left to wake for is the single retry. Ten
  // wakeups a second forever is exactly the drain plan 98b removed, so sleep
  // until the retry is due and then stay idle.
  if (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT) {
    const uint32_t idle =
        m_NoReceiverRetried ? ABSENT_IDLE_WAIT_MS : tickUntil(now, m_NoReceiverRetryAt);
    return pdMS_TO_TICKS(std::max(idle, MIN_CYCLE_WAIT_MS));
  }

  // Ephemeris replay and poll deadlines are owned by servicePoll(); without
  // them here a longer idle wait would stretch the 30 ms replay gap.
  if (!m_EphReplaySpans.empty()) {
    wait = std::min(wait, tickUntil(now, m_EphReplayNext));
  }
  if (m_EphPollActive) {
    wait = std::min(wait, tickUntil(now, m_EphPollDeadline));
  }
  // A binary configuration frame is waiting for its acknowledgement. Without
  // its deadline the 1 s fallback stretches the 300 ms retry and delays the
  // PCAS fallback.
  if (m_ConfigInFlight.has_value()) {
    wait = std::min(wait, tickUntil(now, m_ConfigSent + configAckTimeout()));
  } else if (!m_ConfigQueue.empty()) {
    // a UBX signal change holds the next command for its settle time
    if (m_ConfigSettle.armed()) {
      wait = std::min(wait, m_ConfigSettle.remaining(now));
    }
  }
  // a rail cut waits at most a second for the UPD-SOS answer
  if (m_RailOffPending) {
    wait = std::min(wait, tickUntil(now, m_RailOffDeadline));
  }
  // the MON-VER detection poll is bounded, wake when an attempt runs out
  if (static_cast<backend_t>(m_Backend.load()) == backend_t::DETECTING) {
    wait = std::min(wait, tickUntil(now, m_Detect.deadline()));
  }

  // While the autobaud ladder runs, wake at its step deadline. A silent UART
  // would otherwise be serviced by the 1 s fallback and stretch every 1200 ms
  // step, making the six-step probe take about twice as long as designed.
  if (m_ProbePending.load()
      || (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::DETECTING)) {
    const uint32_t deadline = m_Autobaud.deadline();
    if (deadline != 0) {
      wait = std::min(wait, tickUntil(now, deadline));
    }
  }

  // a burst can be active in any state, wake in time for the idle gap check
  if (m_BurstActive) {
    wait = std::min(wait, tickUntil(now, m_LastSentence + BURST_GAP_MS));
  }

  switch (m_CycleState) {
    case cycle_state_t::WAITING:
    case cycle_state_t::STANDBY:
    case cycle_state_t::RAIL_OFF:
      if (m_HavePrediction) {
        wait = std::min(wait, tickUntil(now, m_NextBurst - m_Window));
      }
      break;

    case cycle_state_t::BURST:
      if (!m_BurstActive && (m_WakeDeadline != 0)) {
        wait = std::min(wait, tickUntil(now, m_WakeDeadline));
      }
      break;

    case cycle_state_t::MEASURING:
      if (!m_BurstActive && (m_MeasureDeadline != 0)) {
        wait = std::min(wait, tickUntil(now, m_MeasureDeadline));
      }
      break;

    case cycle_state_t::RESYNC:
      if (!m_BurstActive) {
        wait = std::min(wait, tickUntil(now, m_ResyncDeadline));
      }
      break;

    case cycle_state_t::ACQUIRING:
      // a degraded retry probe is time bounded, sleep until it expires
      if (!m_BurstActive && (m_ProbeDeadline != 0)) {
        wait = std::min(wait, tickUntil(now, m_ProbeDeadline));
      }
      // the initial acquisition is bounded too, so a silent fixed-baud
      // receiver cannot pin the lock and the rail forever
      if (!m_BurstActive && (m_AcquireDeadline != 0)) {
        wait = std::min(wait, tickUntil(now, m_AcquireDeadline));
      }
      break;

    case cycle_state_t::DEGRADED:
      // the lock is released here, sleep until the next retry is due
      wait = std::min(wait, tickUntil(now, m_Degraded.retryDeadline()));
      break;

    case cycle_state_t::DISABLED:
      break;
  }

  // a stale deadline must never turn the task loop into a busy spin
  return pdMS_TO_TICKS(std::max(wait, MIN_CYCLE_WAIT_MS));
}

void GPS::serviceCycle(void) {
  // Block, never skip. enable() and disable() reset the cycle under
  // m_ServiceMutex, which this task holds for its whole pass, and readers use
  // the published snapshot, so this never waits. It used to try_lock and skip
  // the pass, which let a status reader drop a burst edge.
  std::unique_lock<std::mutex> lock(m_CycleMutex);

  if (!m_Enabled) {
    releasePowerLock();
    return;
  }

  const uint32_t now = Platform::getInstance().tick();

  if (m_RailOffPending) {
    bool answered = false;
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
    // A text state is only absent while GPS is off or after a failed
    // allocation, so the queue is empty then and the UBX branch answers.
    const bool textSave =
        (m_TextState != nullptr) && (text().save_session.active() || !text().save_queue.empty());
    if (textSave) {
      // A vendor text save in flight steps its own sequence.
      answered = textSaveService(now);
      if (answered) {
        textSaveFinished();
      }
    } else {
      const std::lock_guard<std::mutex> ubx(m_UbxMutex);
      answered = m_UbxSosBackup != 0;
    }
#else
    {
      const std::lock_guard<std::mutex> ubx(m_UbxMutex);
      answered = m_UbxSosBackup != 0;
    }
#endif
    if (answered || tickReached(now, m_RailOffDeadline)) {
      if (!answered) {
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
        if ((m_TextState == nullptr) || text().save_queue.empty()) {
          const std::lock_guard<std::mutex> ubx(m_UbxMutex);
          m_UbxSosBackup = 2;
        } else if (text().save_session.active() && text().save_session.command().check) {
          // The read-back went unanswered: nothing is known, so nothing is
          // saved and nothing is latched as refused; the next wake resends.
          text().save_aborted = true;
          text().stopped = false;
          textSaveFinished();
        } else {
          text().save_refused = true;
          const std::lock_guard<std::mutex> save(m_TextMutex);
          text().status.save = 2;
        }
#else
        const std::lock_guard<std::mutex> ubx(m_UbxMutex);
        m_UbxSosBackup = 2;
#endif
      }
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
      if (m_TextState != nullptr) {
        text().save_session.clear();
        text().save_queue.clear();
        // the deadline covers the hold, so it is over by now
        textReleaseHold();
      }
#endif
      m_RailOffPending = false;
      enterRailOff(now);
    }
    return;
  }

  // a burst can go idle in any state, the per state early returns in
  // finishBurst() decide what happens next
  if (m_BurstActive && tickReached(now, m_LastSentence + BURST_GAP_MS)) {
    finishBurst(now);
  }

  // The application update sets this only after it has accepted a valid fix.
  FURBLE_SIM_DUTY_SCOPE();
  // A duty cycle waits until the receiver is identified and its configuration
  // has gone out, so standby never collides with a command in flight, and the
  // standby command matches the backend: RXM-PMREQ for u-blox, $PCAS12 only for
  // the NMEA (CASIC) backend, PAIR650 for Quectel, and a reported refusal for a
  // Unicore part, which documents no standby command.
  const backend_t backend = getBackend();
  const bool identified = (backend == backend_t::NMEA) || (backend == backend_t::UBX)
                          || (backend == backend_t::QUECTEL) || (backend == backend_t::UNICORE);
  const bool configIdle =
      !m_ConfigPending && !m_ConfigInFlight.has_value() && m_ConfigQueue.empty();
  // The UI can push a fix after the cycle has already parked the receiver for
  // it, so a request seen in STANDBY or RAIL_OFF is stale. Drop it. Acting on
  // it would resend RXM-PMREQ, whose first byte wakes a u-blox receiver with
  // UART RX wake (IFD 3.16.6), or would push the rail-off wake out a cycle.
  const bool parked =
      (m_CycleState == cycle_state_t::STANDBY) || (m_CycleState == cycle_state_t::RAIL_OFF);
  if (identified && configIdle && m_CycleRequest.exchange(false) && !parked) {
    // A valid fix received during a degraded retry is recovery, even when the
    // duty-cycle request immediately transitions into standby or rail-off.
    // Do not carry the old backoff into the next failure episode.
    m_Degraded.reset();
    acquirePowerLock();

    if ((m_PowerPolicy == POWER_STANDBY) && (m_DutySeconds > 0)) {
      switch (backend) {
        case backend_t::UBX:
          // RXM-PMREQ software standby for the duty interval (IFD 3.16.6). The
          // force flag is required (MAX-M10S integration manual 3.6.3.2), and
          // V_IO stays up, so BBR and the RTC survive and the wake is a hot
          // start.
          sendUbx(
              Ubx::pmReq({static_cast<uint32_t>(m_DutySeconds) * 1000,
                          Ubx::PMREQ_FLAG_BACKUP | Ubx::PMREQ_FLAG_FORCE, Ubx::PMREQ_WAKE_UARTRX}));
          break;
        case backend_t::QUECTEL:
        case backend_t::UNICORE:
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
          // The vendor layer decides whether this part and this interval can do
          // standby at all, and it reports the refusal rather than pretending.
          textStandby(now);
#endif
          break;
        case backend_t::NMEA:
          sendCommand("PCAS12," + std::to_string(m_DutySeconds));
          break;
        case backend_t::UNKNOWN:
        case backend_t::DETECTING:
          break;
      }
      enterStandby(now);
      return;
    }

    if ((m_PowerPolicy == POWER_RAIL_CYCLE) && (m_DutySeconds > 0)) {
      // A u-blox receiver without V_BCKP saves its BBR first; the rail goes
      // off when it answers or after a second.
      if (!beginSaveOnShutdown(now)) {
        enterRailOff(now);
      }
      return;
    }
  }

  switch (m_CycleState) {
    case cycle_state_t::WAITING:
    case cycle_state_t::STANDBY:
    case cycle_state_t::RAIL_OFF:
      if (m_HavePrediction && tickReached(now, m_NextBurst - m_Window)) {
        beginWindow(now);
      }
      break;

    case cycle_state_t::BURST:
      if (!m_BurstActive && (m_WakeDeadline != 0) && tickReached(now, m_WakeDeadline)) {
        enterDegraded();
      }
      break;

    case cycle_state_t::ACQUIRING:
      // re-assert the lock, a release raced by enable() must not leave the
      // receiver deaf under light sleep
      acquirePowerLock();
      // A receiver that never emits a valid sentence after enable() or an
      // autobaud lock used to latch here forever. If no valid sentence arrived
      // by the deadline, drop the rail and enter the normal absent state with
      // its one retry.
      if (!m_BurstActive && (m_AcquireDeadline != 0) && tickReached(now, m_AcquireDeadline)) {
        if (getCounters().passed == m_AcquireSentences) {
          lock.unlock();
          onProbeFailed(now);
          return;
        }
        m_AcquireDeadline = 0;
      }
      // a degraded retry probe must not latch here when no burst arrives, give
      // up again on the bounded backoff instead of holding the lock forever
      if (!m_BurstActive && (m_ProbeDeadline != 0) && tickReached(now, m_ProbeDeadline)) {
        enterDegraded();
      }
      break;

    case cycle_state_t::MEASURING:
      if (!m_BurstActive && (m_MeasureDeadline != 0) && tickReached(now, m_MeasureDeadline)) {
        finishMeasurement();
      }
      break;

    case cycle_state_t::RESYNC:
      if (!m_BurstActive && tickReached(now, m_ResyncDeadline)) {
        if (m_ExpectedInterval == 0) {
          enterDegraded();
        } else {
          m_NextBurst = m_LastBurstStart + m_ExpectedInterval;
          if (tickReached(now, m_NextBurst)) {
            m_NextBurst = now + m_ExpectedInterval;
          }
          m_HavePrediction = true;
          m_CycleState = cycle_state_t::WAITING;
          // a healthy resync recovered the prediction, clear the degraded state
          m_Degraded.reset();
          releasePowerLock();
        }
      }
      break;

    case cycle_state_t::DEGRADED:
      // the backoff elapsed, wake the receiver and probe for a fresh burst. A
      // clean run recovers the duty cycle and drops the lock, a failure re-enters
      // enterDegraded() with a longer backoff, so the lock is never pinned.
      if (m_Degraded.retryDue(now)) {
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
        // A receiver that went silent may have browned out or been reseated:
        // what it runs is unknown, so the configuration below is sent in full,
        // and its identity is read again.
        textForget();
        if (m_TextState != nullptr) {
          text().wake_identify = true;
        }
#endif
        reset();
        m_ConfigChars = getCounters().chars;
        m_ConfigStart = now;
        m_ConfigPending = true;
        m_BurstActive = false;
        m_DutyWake = false;
        m_HavePrediction = false;
        m_ExpectedInterval = m_RateMs;
        m_ProbeDeadline = now + DEGRADED_PROBE_MS;
        m_CycleState = cycle_state_t::ACQUIRING;
        acquirePowerLock();
        FURBLE_SIM_GPS_STATE("acquiring");
      }
      break;

    case cycle_state_t::DISABLED:
      break;
  }
}

void GPS::beginBurst(uint32_t now) {
  if (m_BurstActive) {
    m_LastSentence = now;
    return;
  }

  // A queued UART event can be serviced after the acquisition deadline has
  // already published ABSENT. Do not re-acquire the lock or revive a burst in
  // that state; serviceCycle() skips an absent receiver, so nothing would
  // release it again until GPS is toggled.
  if ((m_CycleState == cycle_state_t::DISABLED)
      || (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT)) {
    m_BurstActive = false;
    m_AcquireDeadline = 0;
    return;
  }

  // A late UART burst can arrive during the degraded backoff. Do not let that
  // event pin NO_LIGHT_SLEEP until the next scheduled retry. The retry path
  // changes to ACQUIRING before acquiring the lock.
  if (m_CycleState != cycle_state_t::DEGRADED) {
    acquirePowerLock();
  }

  const cycle_state_t previous = m_CycleState;
  if (m_HavePrediction && (previous != cycle_state_t::RESYNC)
      && (tickDistance(now, m_NextBurst) > m_Window)) {
    beginResync(now);
  }

  m_BurstActive = true;
  FURBLE_SIM_GPS_STATE("tracking");
  m_BurstStart = now;
  m_LastSentence = now;
  m_BurstFailed = getCounters().failed;
  m_BurstSequence++;

  if (m_LastBurstStart != 0) {
    if (m_PeriodCount < m_PeriodSamples.size()) {
      m_PeriodSamples[m_PeriodCount++] = now - m_LastBurstStart;
    }
  }
  m_LastBurstStart = now;

  if (m_CycleState == cycle_state_t::ACQUIRING) {
    // a burst arrived, the acquisition or degraded retry probe succeeded
    m_ProbeDeadline = 0;
    m_AcquireDeadline = 0;
    if (m_ExpectedInterval == 0) {
      m_CycleState = cycle_state_t::MEASURING;
      m_MeasureDeadline = now + UNKNOWN_MEASURE_MS;
    } else {
      m_CycleState = cycle_state_t::BURST;
    }
  } else if ((m_CycleState == cycle_state_t::WAITING) || (m_CycleState == cycle_state_t::STANDBY)
             || (m_CycleState == cycle_state_t::RAIL_OFF)) {
    m_CycleState = cycle_state_t::BURST;
  }
}

void GPS::finishBurst(uint32_t now) {
  if (!m_BurstActive) {
    return;
  }

  m_BurstActive = false;

  const uint32_t failed = getCounters().failed - m_BurstFailed;
  if (failed > 0) {
    m_Window += WINDOW_WIDEN_MS;
    const uint32_t interval = (m_ExpectedInterval > 0) ? m_ExpectedInterval : 1000;
    const uint32_t cap = std::max(WINDOW_MIN_MS, interval / 2);
    m_Window = std::min(m_Window, cap);
    m_ConsecutiveBadBursts++;
    m_CleanBursts = 0;
  } else {
    m_ConsecutiveBadBursts = 0;
    if (++m_CleanBursts >= CLEAN_BURSTS_TO_SHRINK) {
      m_Window = std::max(WINDOW_MIN_MS, m_Window - WINDOW_SHRINK_MS);
      m_CleanBursts = 0;
    }
  }

  if (m_CycleState == cycle_state_t::RESYNC) {
    return;
  }

  if (m_CycleState == cycle_state_t::MEASURING) {
    return;
  }

  if (m_CycleState == cycle_state_t::DEGRADED) {
    return;
  }

  if (m_DutyWake) {
    m_DutyWake = false;

    if ((m_PowerPolicy == POWER_RAIL_CYCLE)
        && (m_PushedSequence.load() != m_BurstSequence.load())) {
      enterDegraded();
      return;
    }

    if (m_PowerPolicy == POWER_STANDBY) {
      m_ExpectedInterval = m_RateMs;
      if (m_ExpectedInterval == 0) {
        enterDegraded();
        return;
      }
    }
  }

  if (m_ConsecutiveBadBursts >= BAD_BURSTS_TO_RESYNC) {
    beginResync(now);
    return;
  }

  if (m_ExpectedInterval == 0) {
    enterDegraded();
    return;
  }

  m_NextBurst = m_BurstStart + m_ExpectedInterval;
  m_HavePrediction = true;
  m_CycleState = cycle_state_t::WAITING;
  m_WakeDeadline = 0;
  // a clean predicted burst means reception recovered, clear any degraded state
  m_Degraded.reset();
  releasePowerLock();
}

void GPS::beginWindow(uint32_t now) {
  const cycle_state_t previous = m_CycleState;
  acquirePowerLock();

  if (previous == cycle_state_t::RAIL_OFF) {
    // A real off-to-on edge: this driver cut the rail itself, so the receiver
    // does restart and its UART output restarts with it.
    setRailPower(true);
    reset();
    m_ConfigChars = getCounters().chars;
    m_ConfigStart = now;
    m_ConfigPending = true;
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
    if (m_TextState != nullptr) {
      // a unit swapped while the rail was off answers with another identity
      text().wake_identify = true;
    }
#endif
  }

  m_BurstActive = false;
  m_DutyWake = (previous == cycle_state_t::STANDBY) || (previous == cycle_state_t::RAIL_OFF);
  m_WakeDeadline = now + std::max(MIN_WAKE_WAIT_MS, m_ExpectedInterval / 2);
  m_CycleState = cycle_state_t::BURST;
}

void GPS::enterStandby(uint32_t now) {
  m_BurstActive = false;
  m_DutyWake = false;
  m_ExpectedInterval = static_cast<uint32_t>(m_DutySeconds) * 1000;
  m_NextBurst = now + m_ExpectedInterval;
  m_HavePrediction = true;
  m_WakeDeadline = 0;
  m_CycleState = cycle_state_t::STANDBY;
  FURBLE_SIM_GPS_STATE("standby");
  releasePowerLock();
}

void GPS::enterRailOff(uint32_t now) {
  m_ConfigPending = false;
  m_BurstActive = false;
  m_DutyWake = false;
  m_ExpectedInterval = static_cast<uint32_t>(m_DutySeconds) * 1000;
  m_NextBurst = now + m_ExpectedInterval;
  m_HavePrediction = true;
  m_WakeDeadline = 0;
  m_CycleState = cycle_state_t::RAIL_OFF;
  FURBLE_SIM_GPS_STATE("off");
  railOffOrRestart();
  releasePowerLock();
}

void GPS::railOffOrRestart(void) {
  const bool cut = setRailPower(false);
  if (!cut && m_UbxStopped) {
    // The board kept the rail on (a refused PMIC request), so the receiver is
    // still powered with its GNSS stopped. Start it again (IFD 3.10.2).
    ESP_LOGW(LOG_TAG, "GPS rail stayed on, restarting the stopped receiver");
    sendUbx(Ubx::cfgRst(Ubx::RST_HOT, Ubx::RST_MODE_GNSS_START));
  }
  m_UbxStopped = false;
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (!cut) {
    // The same for a vendor text part: the save sent PAIR003, so a refused cut
    // leaves a powered receiver with its GNSS engine off and nothing else
    // turns it back on.
    textPowerBackOn();
  }
  if (m_TextState != nullptr) {
    // disable() reaches here with the state already gone when GPS was never
    // enabled, which is the common boot path on a board with GPS switched off.
    text().stopped = false;
    if (cut && Platform::canCutGpsRail()) {
      // Power is gone, so the receiver boots from its flash next time: what it
      // will run is what was saved, and nothing when nothing was. A Quectel
      // part with a backup supply keeps the RTC RAM its configuration lives in
      // (Q76 2.3.45 page 68 and note 1), so it still runs what it ran. Unicore
      // documents no such domain, so it is treated as booting from flash; with
      // a backup supply nothing is saved there, and its plan is resent on every
      // wake.
      text().ledger.cut(Platform::hasGpsBackupSupply() && (getBackend() == backend_t::QUECTEL));
    }
  }
#endif
}

void GPS::beginResync(uint32_t now) {
  m_ExpectedInterval = (m_ExpectedInterval > 0) ? m_ExpectedInterval : 1000;
  m_ResyncDeadline = now + m_ExpectedInterval;
  m_HavePrediction = false;
  m_DutyWake = false;
  m_CycleState = cycle_state_t::RESYNC;
  FURBLE_SIM_GPS_STATE("acquiring");
  acquirePowerLock();
}

void GPS::finishMeasurement(void) {
  if (m_PeriodCount < 2) {
    enterDegraded();
    return;
  }

  const size_t count = std::min(m_PeriodCount, m_PeriodSamples.size());
  decltype(m_PeriodSamples) periods = {};
  std::copy_n(m_PeriodSamples.begin(), count, periods.begin());
  std::sort(periods.begin(), periods.begin() + count);

  const uint32_t median = periods[count / 2];
  const uint32_t tolerance = std::max<uint32_t>(50, median / 10);
  if ((periods[count - 1] - periods[0]) > tolerance) {
    enterDegraded();
    return;
  }

  m_ExpectedInterval = median;
  m_Window = std::min(m_Window, std::max(WINDOW_MIN_MS, median / 2));
  m_NextBurst = m_LastBurstStart + m_ExpectedInterval;
  m_HavePrediction = true;
  m_MeasureDeadline = 0;
  m_CycleState = cycle_state_t::WAITING;
  // a consistent measurement recovered the prediction, clear the degraded state
  m_Degraded.reset();
  releasePowerLock();
}

/**
 * Enter the degraded retry state.
 *
 * The burst windowed power management could not predict the receiver burst
 * timing, for example after a run of bad checksum bursts or a failed interval
 * measurement. This used to latch forever and pin the NO_LIGHT_SLEEP lock. It
 * now releases the lock and schedules a bounded retry, so a spell of poor
 * reception no longer costs the full lock current with no recovery. The GPS
 * task sleeps until the retry is due, then serviceCycle() re-acquires and probes
 * for a fresh burst. The backoff grows on repeated failures but is capped.
 */
void GPS::enterDegraded(void) {
  const uint32_t now = Platform::getInstance().tick();
  if (m_Degraded.enter(now)) {
    ESP_LOGW(LOG_TAG, "GPS burst prediction lost, degraded retry in %lu ms",
             static_cast<unsigned long>(m_Degraded.scheduledBackoff()));
  }
  m_HavePrediction = false;
  m_WakeDeadline = 0;
  m_ProbeDeadline = 0;
  m_CycleState = cycle_state_t::DEGRADED;
  FURBLE_SIM_GPS_STATE("degraded");
  releasePowerLock();
}

/** XOR of every character between '$' and '*', both excluded. */
uint8_t GPS::checksum(const std::string &payload) {
  uint8_t sum = 0;

  for (const char c : payload) {
    sum ^= static_cast<uint8_t>(c);
  }

  return sum;
}

bool GPS::hasValidRmcDate(const std::string &sentence) {
  if ((sentence.rfind("$GPRMC,", 0) != 0) && (sentence.rfind("$GNRMC,", 0) != 0)) {
    return false;
  }
  const size_t star = sentence.find('*');
  if ((star == std::string::npos) || (star + 3 != sentence.size())) {
    return false;
  }
  const auto hex = [](char c) {
    if ((c >= '0') && (c <= '9')) {
      return c - '0';
    }
    if ((c >= 'A') && (c <= 'F')) {
      return c - 'A' + 10;
    }
    if ((c >= 'a') && (c <= 'f')) {
      return c - 'a' + 10;
    }
    return -1;
  };
  const int high = hex(sentence[star + 1]);
  const int low = hex(sentence[star + 2]);
  if ((high < 0) || (low < 0) || (checksum(sentence.substr(1, star - 1)) != ((high << 4) | low))) {
    return false;
  }

  size_t comma = sentence.find(',');
  for (int field = 0; (field < 8) && (comma != std::string::npos); ++field) {
    comma = sentence.find(',', comma + 1);
  }
  const size_t dateEnd = (comma == std::string::npos) ? comma : sentence.find(',', comma + 1);
  if ((comma == std::string::npos) || (dateEnd == std::string::npos) || (dateEnd == comma + 1)
      || (dateEnd - comma - 1 != 6)) {
    return false;
  }
  return std::all_of(sentence.begin() + comma + 1, sentence.begin() + dateEnd,
                     [](char c) { return (c >= '0') && (c <= '9'); });
}

/** Frame the payload as an NMEA sentence and send it to the receiver. */
void GPS::sendCommand(const std::string &payload) {
  std::array<char, 4> suffix;

  snprintf(suffix.data(), suffix.size(), "*%02X", checksum(payload));
  const std::string command = "$" + payload + suffix.data() + "\r\n";

  ESP_LOGD(LOG_TAG, "GPS command: %s", payload.c_str());

  const std::lock_guard<std::mutex> lock(m_TxMutex);
  uart_write_bytes(m_UART, command.data(), command.size());
  uart_wait_tx_done(m_UART, pdMS_TO_TICKS(TX_MS));
}

/**
 * Build the CASIC checksum from little endian four byte words.
 *
 * The CASIC specification puts the class before the message id in its formula.
 * The L76K formula and all recorded frames use the message id first.
 */
uint32_t GPS::casicChecksum(uint8_t class_id,
                            uint8_t message_id,
                            uint16_t length,
                            const uint8_t *payload) {
  uint32_t sum =
      (static_cast<uint32_t>(message_id) << 24) | (static_cast<uint32_t>(class_id) << 16) | length;

  for (uint16_t offset = 0; offset < length; offset += 4) {
    uint32_t word = 0;
    for (uint16_t byte = 0; (byte < 4) && ((offset + byte) < length); byte++) {
      word |= static_cast<uint32_t>(payload[offset + byte]) << (byte * 8);
    }
    sum += word;
  }

  return sum;
}

/** Frame and send one CASIC binary message. */
bool GPS::sendBinaryFrame(uint8_t class_id,
                          uint8_t message_id,
                          const std::vector<uint8_t> &payload) {
  if ((payload.size() > MAX_BINARY_PAYLOAD) || ((payload.size() % 4) != 0)) {
    ESP_LOGE(LOG_TAG, "GPS binary payload has invalid length: %u",
             static_cast<unsigned>(payload.size()));
    return false;
  }

  const uint16_t length = static_cast<uint16_t>(payload.size());
  std::vector<uint8_t> frame;
  frame.reserve(BINARY_FRAME_OVERHEAD + length);
  frame.push_back(BINARY_SYNC_0);
  frame.push_back(BINARY_SYNC_1);
  frame.push_back(static_cast<uint8_t>(length & 0xff));
  frame.push_back(static_cast<uint8_t>((length >> 8) & 0xff));
  frame.push_back(class_id);
  frame.push_back(message_id);
  frame.insert(frame.end(), payload.begin(), payload.end());

  const uint32_t sum = casicChecksum(class_id, message_id, length, payload.data());
  frame.push_back(static_cast<uint8_t>(sum & 0xff));
  frame.push_back(static_cast<uint8_t>((sum >> 8) & 0xff));
  frame.push_back(static_cast<uint8_t>((sum >> 16) & 0xff));
  frame.push_back(static_cast<uint8_t>((sum >> 24) & 0xff));

  const std::lock_guard<std::mutex> lock(m_TxMutex);
  const int written = uart_write_bytes(m_UART, frame.data(), frame.size());
  uart_wait_tx_done(m_UART, pdMS_TO_TICKS(TX_MS));
  if (written != static_cast<int>(frame.size())) {
    ESP_LOGE(LOG_TAG, "GPS binary write failed: %d of %u", written,
             static_cast<unsigned>(frame.size()));
    return false;
  }

  ESP_LOGD(LOG_TAG, "GPS binary: %02X %02X payload %u", class_id, message_id, length);
  return true;
}

bool GPS::sendBinary(uint8_t class_id, uint8_t message_id, const std::vector<uint8_t> &payload) {
  return sendBinaryFrame(class_id, message_id, payload);
}

bool GPS::sendRaw(const uint8_t *data, size_t length) {
  if (!m_Enabled || (data == nullptr) || (length == 0)) {
    return false;
  }

  const std::lock_guard<std::mutex> lock(m_TxMutex);
  const int written = uart_write_bytes(m_UART, data, length);
  uart_wait_tx_done(m_UART, pdMS_TO_TICKS(TX_MS));
  if (written != static_cast<int>(length)) {
    ESP_LOGE(LOG_TAG, "GPS raw write failed: %d of %u", written, static_cast<unsigned>(length));
    return false;
  }
  return true;
}

/** Restart the receiver, 0 hot, 1 warm, 2 cold. */
void GPS::restart(uint8_t mode) {
  if (!m_Enabled || (mode > 2)) {
    return;
  }

  if (getBackend() == backend_t::UBX) {
    // CFG-RST, GNSS-only controlled software reset (IFD 3.10.2)
    static constexpr uint16_t MASKS[] = {Ubx::RST_HOT, Ubx::RST_WARM, Ubx::RST_COLD};
    sendUbx(Ubx::cfgRst(MASKS[mode], Ubx::RST_MODE_GNSS_ONLY));
    return;
  }

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if ((getBackend() == backend_t::QUECTEL) || (getBackend() == backend_t::UNICORE)) {
    // PAIR004/005/006, or $RESET with a hot, warm or cold clear mask.
    textRestart(mode);
    return;
  }
#endif

  sendCommand("PCAS10," + std::to_string(mode));
}

const char *GPS::configStateName(config_state_t state) {
  switch (state) {
    case CONFIG_QUEUED:
      return "QUEUED";
    case CONFIG_SENT:
      return "SENT";
    case CONFIG_ACKED:
      return "ACKED";
    case CONFIG_NACKED:
      return "NACKED";
    case CONFIG_TIMEOUT:
      return "TIMEOUT";
    case CONFIG_FALLBACK:
      return "FALLBACK";
  }
  return "UNKNOWN";
}

const char *GPS::sourceName(source_t source) {
  switch (source) {
    case SOURCE_NONE:
      return "none";
    case SOURCE_UART:
      return "uart";
    case SOURCE_COMPANION:
      return "companion";
  }
  return "unknown";
}

const char *GPS::sourceShortName(source_t source) {
  switch (source) {
    case SOURCE_NONE:
      return "none";
    case SOURCE_UART:
      return "uart";
    case SOURCE_COMPANION:
      return "comp";
  }
  return "unkn";
}

const char *GPS::cycleStateName(cycle_state_t state) {
  switch (state) {
    case cycle_state_t::DISABLED:
      return "disabled";
    case cycle_state_t::ACQUIRING:
      return "acquiring";
    case cycle_state_t::MEASURING:
      return "measuring";
    case cycle_state_t::BURST:
      return "burst";
    case cycle_state_t::WAITING:
      return "waiting";
    case cycle_state_t::STANDBY:
      return "standby";
    case cycle_state_t::RAIL_OFF:
      return "rail_off";
    case cycle_state_t::RESYNC:
      return "resync";
    case cycle_state_t::DEGRADED:
      return "degraded";
  }
  return "unknown";
}

namespace {
// m_CycleStatus layout. The retry count saturates; GpsDegradedRetry caps it at
// 16 anyway.
constexpr unsigned CYCLE_STATE_SHIFT = 0;
constexpr unsigned CYCLE_RETRIES_SHIFT = 8;
constexpr unsigned CYCLE_POLICY_SHIFT = 16;
constexpr unsigned CYCLE_DUTY_SHIFT = 24;
constexpr unsigned CYCLE_RATE_SHIFT = 32;

uint8_t cycleByte(uint64_t word, unsigned shift) {
  return static_cast<uint8_t>((word >> shift) & 0xffU);
}
}  // namespace

/**
 * Publish the cycle status for the lock free readers.
 *
 * Called by the GPS task at the end of each service pass, and by enable() and
 * disable() after a reset. Every writer of these fields runs under
 * m_ServiceMutex, so the publishers never race each other.
 */
void GPS::publishCycleStatus(void) {
  const uint32_t failures = m_Degraded.failures();
  const uint64_t word =
      (static_cast<uint64_t>(m_CycleState) << CYCLE_STATE_SHIFT)
      | (static_cast<uint64_t>(std::min<uint32_t>(failures, 0xffU)) << CYCLE_RETRIES_SHIFT)
      | (static_cast<uint64_t>(m_PowerPolicy) << CYCLE_POLICY_SHIFT)
      | (static_cast<uint64_t>(m_DutySeconds) << CYCLE_DUTY_SHIFT)
      | (static_cast<uint64_t>(m_RateMs) << CYCLE_RATE_SHIFT);
  m_PublishedLastSentence.store(m_LastSentence, std::memory_order_relaxed);
  m_CycleStatus.store(word, std::memory_order_release);
}

#if defined(FURBLE_SIM)
bool GPS::simReadersLockFree(void) const {
  const Sim::HostAllocScope host;
  auto done = std::make_shared<std::atomic<bool>>(false);
  const std::lock_guard<std::mutex> held(m_CycleMutex);
  std::thread([this, done] {
    const Sim::HostAllocScope helperHost;
    (void)isDegraded();
    (void)getCycleStatusSnapshot();
    (void)getReceiverStatus();
    done->store(true);
  }).detach();
  for (int waited = 0; (waited < 2000) && !done->load(); waited += 5) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return done->load();
}

bool GPS::simDutySettled(void) const {
  // Read in this order. The task marks itself busy before it takes bytes from
  // the UART and stays busy until it has parsed them, so once the UART is
  // empty and the flag is clear every fix those bytes held is in
  // m_FixSequence. update() raises the request before it publishes the pushed
  // sequence, and the task is busy again from before it consumes the request
  // until the command is written.
  if (furble_sim_uart_rx_pending() || m_SimDutyBusy.load()) {
    return false;
  }
  const uint32_t fix = m_FixSequence.load();
  const uint32_t pushed = m_PushedSequence.load();
  const bool request = m_CycleRequest.load();
  const bool busy = m_SimDutyBusy.load();
  return (fix == pushed) && !request && !busy;
}
#endif

GPS::cycle_status_t GPS::getCycleStatusSnapshot(void) const {
  // Models a slow reader. Readers used to hold m_CycleMutex here, and one that
  // overlapped a UART event made the GPS task drop it (plans/18-gps-motion.md).
  FURBLE_SIM_GPS_READER_HOLD();
  const uint64_t word = m_CycleStatus.load(std::memory_order_acquire);
  return {static_cast<cycle_state_t>(cycleByte(word, CYCLE_STATE_SHIFT)) == cycle_state_t::DEGRADED,
          cycleByte(word, CYCLE_RETRIES_SHIFT)};
}

/**
 * Report the receiver power, rate and assist state.
 *
 * The cycle fields come from one load of the word getCycleStatusSnapshot()
 * reads, so they are a coherent set from one service pass. The assist fields
 * are read afterwards, under the AID mutex.
 */
GPS::receiver_status_t GPS::getReceiverStatus(void) const {
  // The same slow-reader seam as getCycleStatusSnapshot(): the GPS Data page
  // calls this once a second, and a lock taken here would reach the GPS task.
  FURBLE_SIM_GPS_READER_HOLD();
  receiver_status_t status = {};

  const uint64_t word = m_CycleStatus.load(std::memory_order_acquire);
  const uint32_t lastSentence = m_PublishedLastSentence.load(std::memory_order_relaxed);
  const auto state = static_cast<cycle_state_t>(cycleByte(word, CYCLE_STATE_SHIFT));
  status.cycle_state = cycleStateName(state);
  status.power_policy = cycleByte(word, CYCLE_POLICY_SHIFT);
  status.duty_seconds = cycleByte(word, CYCLE_DUTY_SHIFT);
  status.rate_ms = static_cast<uint16_t>((word >> CYCLE_RATE_SHIFT) & 0xffffU);
  status.have_sentence = lastSentence != 0;
  // unsigned subtraction, so this stays correct across a tick wrap
  status.last_sentence_age_ms =
      status.have_sentence ? (Platform::getInstance().tick() - lastSentence) : 0;
  // from the same word as the state, a second load could pair a fresh state
  // with a stale retry count
  status.degraded = state == cycle_state_t::DEGRADED;
  status.retries = cycleByte(word, CYCLE_RETRIES_SHIFT);

  status.aid_mode = m_AidMode.load();
  {
    const std::lock_guard<std::mutex> lock(m_AidMutex);
    status.aid_cache_valid = m_AidCacheValid;
  }

  return status;
}

std::vector<GPS::config_status_t> GPS::getConfigStatus(void) const {
  std::vector<config_status_t> status;
  const std::lock_guard<std::mutex> lock(m_ConfigMutex);
  status.reserve(m_ConfigStatusCount);
  for (size_t i = 0; i < m_ConfigStatusCount; i++) {
    status.push_back(m_ConfigStatus[i]);
  }
  return status;
}

void GPS::enqueueConfig(uint8_t class_id,
                        uint8_t message_id,
                        const std::vector<uint8_t> &payload,
                        const std::string &fallback,
                        bool navx_query,
                        bool front,
                        bool ubx,
                        uint16_t settle_ms) {
  size_t status_index;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    if (m_ConfigStatusCount >= MAX_CONFIG_COMMANDS) {
      ESP_LOGE(LOG_TAG, "GPS configuration queue is full");
      return;
    }
    status_index = m_ConfigStatusCount++;
    m_ConfigStatus[status_index] = {
        class_id,
        message_id,
        CONFIG_QUEUED,
        0,
    };
  }

  binary_command_t command = {
      class_id, message_id, payload, fallback, navx_query, status_index, ubx, settle_ms,
  };
  if (front) {
    m_ConfigQueue.push_front(std::move(command));
  } else {
    m_ConfigQueue.push_back(std::move(command));
  }
}

void GPS::startConfigCommand(void) {
  if (m_ConfigInFlight.has_value() || m_ConfigQueue.empty()
      || !m_ConfigSettle.open(Platform::getInstance().tick())) {
    return;
  }

  m_ConfigInFlight = std::move(m_ConfigQueue.front());
  // The guard and the one accessor, with no call between them: the reference
  // then outlives every call below, so nothing else touches the optional.
  if (!m_ConfigInFlight.has_value()) {
    return;
  }
  binary_command_t &config = m_ConfigInFlight.value();
  m_ConfigQueue.pop_front();
  m_ConfigAttempts = 1;
  m_ConfigSent = Platform::getInstance().tick();
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;

  const uint8_t status_index = config.status_index;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    auto &status = m_ConfigStatus[status_index];
    status.state = CONFIG_SENT;
    status.attempts = m_ConfigAttempts;
    m_ConfigInFlightStatus = status_index;
  }

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (config.text) {
    // The vendor text layer owns the acknowledgement timeout and the retry, so
    // it starts with the first send rather than after it.
    text().session.begin(config.text_command, m_ConfigSent);
  }
#endif

  if (!sendConfigFrame(config)) {
    ESP_LOGW(LOG_TAG, "GPS binary command write failed");
  }
}

void GPS::finishConfigCommand(config_state_t state) {
  if (!m_ConfigInFlight.has_value()) {
    return;
  }

  binary_command_t command = std::move(m_ConfigInFlight.value());
  m_ConfigInFlight.reset();
  m_ConfigAttempts = 0;
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (command.text) {
    text().session.clear();
  }
#endif

  bool sendFallback = false;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    auto &status = m_ConfigStatus[command.status_index];
    status.state = state;
    status.attempts =
        (state == CONFIG_ACKED || state == CONFIG_NACKED) ? status.attempts : BINARY_ATTEMPTS;
    sendFallback = (state != CONFIG_ACKED) && !command.fallback.empty() && !m_ConfigFallbackUsed;
  }

  if (sendFallback) {
    m_ConfigFallbackUsed = true;
    // a NAVX fallback can carry two sentences, one per masked field
    size_t start = 0;
    while (start <= command.fallback.size()) {
      const size_t nl = command.fallback.find('\n', start);
      const size_t count = (nl == std::string::npos) ? std::string::npos : (nl - start);
      const std::string sentence = command.fallback.substr(start, count);
      if (!sentence.empty()) {
        sendCommand(sentence);
      }
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }
    if (state == CONFIG_TIMEOUT) {
      const std::lock_guard<std::mutex> lock(m_ConfigMutex);
      m_ConfigStatus[command.status_index].state = CONFIG_FALLBACK;
    }
  }
}

/**
 * Build the acknowledged configuration queue.
 *
 * A fresh install has all PR14 settings disabled, so this queue stays empty.
 */
void GPS::configure(void) {
  const uint8_t rate = Settings::load<Settings::GPS_RATE>();
  const bool prune = Settings::load<Settings::GPS_NMEA>();
  const uint8_t constellation = Settings::load<Settings::GPS_CONSTEL>();
  const uint8_t platform = Settings::load<Settings::GPS_PLATFORM>();

  m_ConfigQueue.clear();
  m_ConfigInFlight.reset();
  m_ConfigFallbackUsed = false;
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;
  m_NavxConstelSet = false;
  m_NavxDyModelSet = false;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    m_ConfigStatusCount = 0;
  }

  if (prune) {
    const std::array<uint8_t, 8> messages = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x08, 0x11};
    const std::array<uint8_t, 8> rates = {1, 0, 0, 0, 1, 0, 0, 0};
    for (size_t i = 0; i < messages.size(); i++) {
      const std::vector<uint8_t> payload = {0x4E, messages[i], rates[i], 0};
      enqueueConfig(CFG_CLASS, CFG_MSG_ID, payload,
                    Casic::sentenceCommand(Casic::SentenceSet::PRUNE));
    }
  }

  if ((rate > 0) && (rate < RATE_MS.size())) {
    std::vector<uint8_t> payload(4, 0);
    writeU16(payload.data(), RATE_MS[rate]);
    enqueueConfig(CFG_CLASS, 0x04, payload, "PCAS02," + std::to_string(RATE_MS[rate]));
  }

  // CFG-NAVX carries both the constellation mask and the dynamic platform
  // model. Apply them in one query-modify-write so the 44 byte struct is only
  // rewritten once and never built from zeros.
  if ((constellation > 0) && (constellation <= CONSTELLATION_MAX)) {
    m_NavxConstelSet = true;
    m_NavxConstelVal = constellation;
  }
  // roller index 1 Portable, 2 Stationary, 3 Pedestrian, 4 Vehicle maps to the
  // dyModel wire values 0 Portable, 1 Static, 2 Walking, 3 Car.
  if ((platform >= 1) && (platform <= 4)) {
    m_NavxDyModelSet = true;
    m_NavxDyModelVal = static_cast<uint8_t>(platform - 1);
  }
  if (m_NavxConstelSet || m_NavxDyModelSet) {
    std::string fallback;
    if (m_NavxConstelSet) {
      fallback = "PCAS04," + std::to_string(m_NavxConstelVal);
    }
    if (m_NavxDyModelSet) {
      // $PCAS11 dy: 0 portable (default), 1 static, 2 walking, 3 vehicle,
      // 4 marine, 5 and 6 flight below 1g, 7 flight below 4g (CASIC R6
      // section 2.7.10 page 43). No PCAS11 appears in V4.2.0.3, and what a
      // receiver does with the 4 to 7 values is untested here.
      if (!fallback.empty()) {
        fallback += '\n';
      }
      fallback += "PCAS11," + std::to_string(m_NavxDyModelVal);
    }
    const std::vector<uint8_t> query;
    enqueueConfig(CFG_CLASS, CFG_NAVX_ID, query, fallback, true);
  }
}

/** Configure the receiver once it is awake, then service one binary command. */
void GPS::serviceConfig(void) {
  if (!m_Enabled
      || (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT)) {
    return;
  }

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if ((m_TextState != nullptr) && text().restarted.exchange(false)) {
    // A restart went out from another task. Whatever the receiver ran may be
    // gone, so forget it and apply the plan again once it talks.
    text().ledger.forget();
    m_ConfigChars = getCounters().chars;
    m_ConfigStart = Platform::getInstance().tick();
    m_ConfigPending = true;
  }
  if ((m_TextState != nullptr) && text().retry_armed && !m_ConfigPending
      && !m_ConfigInFlight.has_value() && m_ConfigQueue.empty()
      && (m_CycleState != cycle_state_t::STANDBY) && (m_CycleState != cycle_state_t::RAIL_OFF)
      && tickReached(Platform::getInstance().tick(), text().retry_at)) {
    // A plan whose commands went unanswered is sent again, a bounded number
    // of times; continuous mode has no wake that would do it.
    text().retry_armed = false;
    text().retries++;
    text().wake_identify = true;
    m_ConfigChars = getCounters().chars;
    m_ConfigStart = Platform::getInstance().tick();
    m_ConfigPending = true;
  }
#endif
  if (m_ConfigPending) {
    const bool awake = getCounters().chars > m_ConfigChars;
    const bool expired = (Platform::getInstance().tick() - m_ConfigStart) > SETTLE_MS;
    if (!awake && !expired) {
      return;
    }

    m_ConfigPending = false;
    // Identify the receiver once per session, then configure whichever
    // backend answered. A rail wake or degraded retry reuses the answer.
    const backend_t backend = getBackend();
    if (backend == backend_t::UNKNOWN) {
      startDetect(Platform::getInstance().tick());
    } else if (backend != backend_t::DETECTING) {
      applyConfiguration();
    }
  }

  if (getBackend() == backend_t::DETECTING) {
    if (!serviceDetect(Platform::getInstance().tick())) {
      return;
    }
    applyConfiguration();
  }

#if FURBLE_GPS_L5
  if ((getBackend() == backend_t::UBX)
      && (m_CapsProbe.result() == Ubx::CapsProbe::Result::WAITING)) {
    // Which signal bands the receiver implements is a question, not a guess.
    // The configuration is built only once the answer is in, and a receiver
    // that never answers stays on L1.
    if (serviceCaps(Platform::getInstance().tick())) {
      applyConfiguration();
    }
    return;
  }
#endif
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (m_ConfigInFlight.has_value()) {
    // The one accessor, immediately after the guard and before any call.
    binary_command_t &config = m_ConfigInFlight.value();
    if (config.text) {
      // As in startConfigCommand: read the four fields the branches need before
      // the session call, whose opaque body is enough to make the checker
      // distrust the optional.
      const GpsText::Op text_op = config.text_command.op;
      const GpsText::Dialect text_dialect = config.text_command.dialect;
      const uint16_t text_settle = config.text_command.settle_ms;
      const bool text_sysread = config.text_command.query && !config.text_command.check
                                && (config.text_command.ack == "CFGSYS");
      const bool text_check = config.text_command.check;
      const uint32_t now = Platform::getInstance().tick();
      switch (text().session.service(now)) {
        case GpsText::Session::Step::SEND:
          m_ConfigSent = now;
          {
            const std::lock_guard<std::mutex> lock(m_ConfigMutex);
            m_ConfigStatus[m_ConfigInFlightStatus].attempts = text().session.attempts();
          }
          if (!sendConfigFrame(config)) {
            ESP_LOGW(LOG_TAG, "GPS text retry write failed");
          }
          return;
        case GpsText::Session::Step::ACKED:
        {
          finishConfigCommand(CONFIG_ACKED);
          textConfigFinished(text_sysread, text_check, text_op, GpsText::Verdict::ACKED);
          if (text_settle != 0) {
            m_ConfigSettle.arm(Platform::getInstance().tick(), text_settle);
          }
          return;
        }
        case GpsText::Session::Step::FAILED:
        {
          const GpsText::Verdict verdict = text().session.verdict();
          const GpsText::Op op = text_op;
          const GpsText::Dialect dialect = text_dialect;
          ESP_LOGW(LOG_TAG, "GPS %s refused: %s", GpsText::opName(op),
                   GpsText::verdictName(verdict));
          textConfigFinished(text_sysread, text_check, text_op, verdict);
          {
            const std::lock_guard<std::mutex> lock(m_TextMutex);
            text().status.last_op = static_cast<uint8_t>(op);
            text().status.last_verdict = static_cast<uint8_t>(verdict);
            text().status.naks++;
          }
          finishConfigCommand(CONFIG_NACKED);
          // A Unicore $OK names no command (UC 3.2 page 30), so the failure
          // closes the seam for one second: an acknowledgement of this command
          // must not be credited to the next one.
          if (dialect == GpsText::Dialect::UNICORE) {
            m_ConfigSettle.arm(Platform::getInstance().tick(), GpsText::Session::ACK_TIMEOUT_MS);
          }
          return;
        }
        case GpsText::Session::Step::TIMEOUT:
        {
          const GpsText::Op op = text_op;
          const GpsText::Dialect dialect = text_dialect;
          const GpsText::Verdict verdict = text().session.verdict();
          if (verdict == GpsText::Verdict::STALLED) {
            ESP_LOGW(LOG_TAG, "GPS %s stayed in processing, giving up", GpsText::opName(op));
          } else {
            ESP_LOGW(LOG_TAG, "GPS %s went unanswered", GpsText::opName(op));
          }
          textConfigFinished(text_sysread, text_check, text_op, verdict);
          {
            const std::lock_guard<std::mutex> lock(m_TextMutex);
            text().status.last_op = static_cast<uint8_t>(op);
            text().status.last_verdict = static_cast<uint8_t>(verdict);
            text().status.timeouts++;
          }
          finishConfigCommand(CONFIG_TIMEOUT);
          if (dialect == GpsText::Dialect::UNICORE) {
            m_ConfigSettle.arm(Platform::getInstance().tick(), GpsText::Session::ACK_TIMEOUT_MS);
          }
          return;
        }
        case GpsText::Session::Step::IDLE:
        case GpsText::Session::Step::WAIT:
          return;
      }
    }
  }

#endif  // FURBLE_GPS_TEXT
  if (m_ConfigInFlight.has_value()) {
    const uint32_t now = Platform::getInstance().tick();
    if ((now - m_ConfigSent) < configAckTimeout()) {
      return;
    }

    if (m_ConfigAttempts < BINARY_ATTEMPTS) {
      m_ConfigAttempts++;
      m_ConfigSent = now;
      m_ConfigNavxAcked = false;
      m_NavxPayloadValid = false;
      {
        const std::lock_guard<std::mutex> lock(m_ConfigMutex);
        auto &status = m_ConfigStatus[m_ConfigInFlightStatus];
        status.state = CONFIG_SENT;
        status.attempts = m_ConfigAttempts;
      }
      if (!sendConfigFrame(*m_ConfigInFlight)) {
        ESP_LOGW(LOG_TAG, "GPS binary retry write failed");
      }
    } else {
      finishConfigCommand(CONFIG_TIMEOUT);
    }
    return;
  }

  startConfigCommand();
}

void GPS::applyConfiguration(void) {
  const backend_t backend = getBackend();
  if (backend == backend_t::UBX) {
#if FURBLE_GPS_L5
    if ((m_CapsProbe.result() == Ubx::CapsProbe::Result::IDLE)
        || (m_CapsProbe.result() == Ubx::CapsProbe::Result::WAITING)) {
      // Ask before writing. serviceConfig() calls back here once the answer is
      // in, and a receiver that ignores the poll stays on L1.
      serviceCaps(Platform::getInstance().tick());
      return;
    }
#endif
    configureUbx();
    return;
  }
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (backend == backend_t::QUECTEL) {
    configureQuectel();
    return;
  }
  if (backend == backend_t::UNICORE) {
    configureUnicore();
    return;
  }
#endif
  if (m_AidMode.load() != 0) {
    // Assistance goes out before configuration, because a sentence prune
    // could remove messages the assistance path relies on.
    sendAidIni();
    armEphemerisReplay();
  }
  configure();
}

bool GPS::sendConfigFrame(const binary_command_t &command) {
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  if (command.text) {
    return sendText(command.text_command);
  }
#endif
  if (command.ubx) {
    return sendUbx(Ubx::frame(command.class_id, command.message_id, command.payload));
  }
  return sendBinaryFrame(command.class_id, command.message_id, command.payload);
}

uint32_t GPS::configAckTimeout(void) const {
  return (m_ConfigInFlight.has_value() && m_ConfigInFlight->ubx) ? UBX_ACK_TIMEOUT_MS
                                                                 : BINARY_ACK_TIMEOUT_MS;
}

int64_t GPS::toUnixSeconds(const Camera::timesync_t &timesync) {
  if ((timesync.year < 1970) || (timesync.month < 1) || (timesync.month > 12) || (timesync.day < 1)
      || (timesync.hour > 23) || (timesync.minute > 59) || (timesync.second > 59)) {
    return -1;
  }

  static constexpr std::array<uint8_t, 12> DAYS = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const uint8_t monthDays = DAYS[timesync.month - 1]
                            + ((timesync.month == 2) && ((timesync.year % 4) == 0)
                               && (((timesync.year % 100) != 0) || ((timesync.year % 400) == 0)));
  if (timesync.day > monthDays) {
    return -1;
  }
  int64_t days = 0;
  for (uint32_t year = 1970; year < timesync.year; year++) {
    const bool leap = ((year % 4) == 0) && (((year % 100) != 0) || ((year % 400) == 0));
    days += leap ? 366 : 365;
  }
  for (unsigned int month = 1; month < timesync.month; month++) {
    days += DAYS[month - 1];
    if ((month == 2) && ((timesync.year % 4) == 0)
        && (((timesync.year % 100) != 0) || ((timesync.year % 400) == 0))) {
      days++;
    }
  }
  days += timesync.day - 1;

  return (days * 24 * 60 * 60) + (timesync.hour * 60 * 60) + (timesync.minute * 60)
         + timesync.second;
}

void GPS::loadAidCache(void) {
  std::lock_guard<std::mutex> lock(m_AidMutex);
  if (m_AidCacheLoaded) {
    return;
  }

  aid_cache_t cache = {};
  Preferences prefs;
  bool valid = false;
  if (prefs.begin(FURBLE_STR, true)) {
    if (prefs.isKey("gps_fix") && (prefs.get("gps_fix", &cache, sizeof(cache)) == sizeof(cache))) {
      const Camera::timesync_t timesync = {
          cache.year,   cache.month,  cache.day,         cache.hour,
          cache.minute, cache.second, cache.centisecond,
      };
      valid = (cache.magic == AID_CACHE_MAGIC) && (cache.version == AID_CACHE_VERSION)
              && validCoordinate(cache.latitude, -90.0, 90.0)
              && validCoordinate(cache.longitude, -180.0, 180.0)
              && (toUnixSeconds(timesync) == cache.utc_seconds);
    }
    prefs.end();
  }

  m_AidCacheLoaded = true;
  m_AidCacheValid = valid;
  m_AidCacheTickValid = false;
  m_AidCacheWriteValid = false;
  if (valid) {
    m_AidCache = cache;
  }
}

void GPS::updateAidCache(const Camera::gps_t &gps, const Camera::timesync_t &timesync) {
  if (m_AidMode.load() == 0) {
    return;
  }

  const int64_t utc_seconds = toUnixSeconds(timesync);
  if ((utc_seconds < GPS_EPOCH_UNIX) || !validCoordinate(gps.latitude, -90.0, 90.0)
      || !validCoordinate(gps.longitude, -180.0, 180.0)) {
    return;
  }

  const uint32_t now = Platform::getInstance().tick();
  aid_cache_t cache = {
      AID_CACHE_MAGIC,
      AID_CACHE_VERSION,
      {0, 0, 0},
      gps.latitude,
      gps.longitude,
      std::isfinite(gps.altitude) ? gps.altitude : 0.0,
      utc_seconds,
      now,
      static_cast<uint16_t>(timesync.year),
      static_cast<uint8_t>(timesync.month),
      static_cast<uint8_t>(timesync.day),
      static_cast<uint8_t>(timesync.hour),
      static_cast<uint8_t>(timesync.minute),
      static_cast<uint8_t>(timesync.second),
      static_cast<uint8_t>(timesync.centisecond),
      static_cast<uint8_t>(std::isfinite(gps.altitude) ? 1 : 0),
      {0, 0, 0},
  };

  bool write = false;
  {
    const std::lock_guard<std::mutex> lock(m_AidMutex);
    write = !m_AidCacheWriteValid || ((now - m_AidCacheLastWrite) >= AID_CACHE_WRITE_MS);
    m_AidCache = cache;
    m_AidCacheValid = true;
    m_AidCacheTickValid = true;
    m_AidCacheWriteValid = m_AidCacheWriteValid || write;
    m_AidCacheTick = now;
    if (write) {
      m_AidCacheLastWrite = now;
    }
  }

  if (write) {
    Preferences prefs;
    bool saved = false;
    if (prefs.begin(FURBLE_STR, false)) {
      saved = prefs.put("gps_fix", &cache, sizeof(cache)) == sizeof(cache);
      prefs.end();
    }
    if (!saved) {
      const std::lock_guard<std::mutex> lock(m_AidMutex);
      m_AidCacheWriteValid = false;
    }
  }
}

bool GPS::sendAidIni(void) {
  if (m_AidMode.load() == 0) {
    return false;
  }

  loadAidCache();

  aid_cache_t cache;
  bool tickValid;
  uint32_t captureTick;
  {
    const std::lock_guard<std::mutex> lock(m_AidMutex);
    if (!m_AidCacheValid) {
      return false;
    }
    cache = m_AidCache;
    tickValid = m_AidCacheTickValid;
    captureTick = m_AidCacheTick;
  }

  const uint32_t nowTick = Platform::getInstance().tick();
  uint32_t age = 0;
  int64_t utc_seconds = cache.utc_seconds;
  float pAcc = 50000.0f;
  float tAcc = 3600.0f;
  bool timeValid = true;
  if (tickValid) {
    age = nowTick - captureTick;
    if (age > AID_CACHE_MAX_AGE_MS) {
      return false;
    }
    utc_seconds += age / 1000;
    pAcc = std::max(10.0f, std::min(50000.0f, (age / 1000.0f) * 13.8889f));
    tAcc = 2.0f;
  } else {
    const int64_t wall = static_cast<int64_t>(time(nullptr));
    if (wall >= cache.utc_seconds) {
      const int64_t wall_age = wall - cache.utc_seconds;
      if (wall_age > (AID_CACHE_MAX_AGE_MS / 1000)) {
        return false;
      }
      age = static_cast<uint32_t>(wall_age) * 1000;
      utc_seconds = wall;
      pAcc = std::max(10.0f, std::min(50000.0f, (age / 1000.0f) * 13.8889f));
      tAcc = 3600.0f;
    } else {
      // A no-backup-rail cold reboot leaves the ESP32 clock unset (~1970), so
      // wall time trails the cached fix and the cache age is unknown. Do not
      // assert a valid time of unknown age: that would feed the receiver an
      // over-confident wrong time and hurt TTFF. Send position-only assist
      // instead. The cached location still narrows the search safely.
      timeValid = false;
      pAcc = 50000.0f;
      tAcc = 3600.0f;
    }
  }

  if (utc_seconds < GPS_EPOCH_UNIX) {
    return false;
  }

  const int64_t gps_seconds = utc_seconds - GPS_EPOCH_UNIX + GPS_LEAP_SECONDS;
  const uint16_t week = static_cast<uint16_t>(gps_seconds / (7 * 24 * 60 * 60));
  const double tow = static_cast<double>(gps_seconds % (7 * 24 * 60 * 60));
  const bool altitudeValid = (cache.flags & 1) != 0;
  uint8_t flags = static_cast<uint8_t>(0x23 | (altitudeValid ? 0 : 0x40));
  if (!timeValid) {
    // Clear B1 time valid so the receiver ignores tow and wn. The cached time
    // is of unknown age after a rail-cut reboot, so we send position-only
    // aiding rather than an over-confident wrong time.
    flags &= static_cast<uint8_t>(~0x02);
  }

  std::vector<uint8_t> payload(56, 0);
  writeValue(payload, 0, cache.latitude);
  writeValue(payload, 8, cache.longitude);
  writeValue(payload, 16, cache.altitude);
  writeValue(payload, 24, tow);
  const float zero = 0.0f;
  writeValue(payload, 32, zero);
  writeValue(payload, 36, pAcc);
  writeValue(payload, 40, tAcc);
  writeValue(payload, 44, zero);
  writeU32(payload.data() + 48, 0);
  writeU16(payload.data() + 52, week);
  payload[54] = 0;
  payload[55] = flags;

  const bool sent = sendBinaryFrame(AID_CLASS, AID_INI_ID, payload);
  if (sent) {
    ESP_LOGI(LOG_TAG, "GPS AID-INI sent, cache age %lu ms", static_cast<unsigned long>(age));
  }
  return sent;
}

void GPS::loadEphemerisCache(void) {
  m_EphReplay.clear();
  m_EphReplaySpans.clear();
  m_EphReplayIndex = 0;
  m_EphCaptureUtc = 0;

  if (Settings::load<Settings::GPS_ASSIST>() != 2) {
    return;
  }

  Preferences prefs;
  if (!prefs.begin(FURBLE_STR, true)) {
    return;
  }

  std::vector<uint8_t> blob;
  if (prefs.isKey("gps_eph")) {
    const size_t length = prefs.getBytesLength("gps_eph");
    if ((length > sizeof(eph_cache_header_t))
        && (length <= (sizeof(eph_cache_header_t) + EPH_MAX_BYTES))) {
      blob.resize(length);
      if (prefs.get("gps_eph", blob.data(), blob.size()) != blob.size()) {
        blob.clear();
      }
    }
  }
  prefs.end();

  if (blob.size() <= sizeof(eph_cache_header_t)) {
    return;
  }

  eph_cache_header_t header = {};
  std::memcpy(&header, blob.data(), sizeof(header));
  const size_t payloadBytes = blob.size() - sizeof(header);
  if ((header.magic != EPH_CACHE_MAGIC) || (header.version != EPH_CACHE_VERSION)
      || (header.byte_count != payloadBytes) || (header.frame_count == 0)) {
    return;
  }

  m_EphReplay.assign(blob.begin() + sizeof(header), blob.end());
  const std::vector<std::pair<size_t, size_t>> spans =
      Casic::splitFrames(m_EphReplay.data(), m_EphReplay.size());
  size_t framedBytes = 0;
  for (const auto &span : spans) {
    framedBytes += span.second;
  }
  if ((spans.size() != header.frame_count) || (framedBytes != m_EphReplay.size())) {
    m_EphReplay.clear();
    return;
  }
  m_EphCaptureUtc = header.capture_utc;
}

/** The receiver's calendar date packed as yyyymmdd, 0 when it has none. */
uint32_t GPS::receiverDate(const status_t &status) {
  if (!status.date_valid) {
    return 0;
  }
  return (static_cast<uint32_t>(status.year) * 10000u)
         + (static_cast<uint32_t>(status.month) * 100u) + status.day;
}

/** The UTC the receiver is reporting, or 0 when it is reporting none. */
int64_t GPS::receiverUtc(const status_t &status) {
  if (!status.date_valid || !status.time_valid) {
    return 0;
  }
  const Camera::timesync_t timesync = {
      status.year,   status.month,  status.day,         status.hour,
      status.minute, status.second, status.centisecond,
  };
  const int64_t utc = toUnixSeconds(timesync);
  return (utc < GPS_EPOCH_UNIX) ? 0 : utc;
}

void GPS::armEphemerisReplay(void) {
  m_EphReplayArmed = false;
  if ((m_AidMode.load() != 2) || m_EphReplay.empty()) {
    return;
  }

  // Do not decide yet. GPS ephemeris is valid for roughly four hours, and the
  // only clock that can bound that is the receiver's own: furble's kept clock
  // restores as the last persisted epoch plus the monotonic time since boot,
  // with no knowledge of how long the board was off, so a week unplugged reads
  // as a couple of minutes old. Arm here, and commit in servicePoll once the
  // receiver has reported a UTC of its own.
  m_EphReplayArmed = true;
  m_EphArmDateSequence = m_EphDateSequence;
  m_EphImplausible = 0;
  m_EphImplausibleUtc = 0;
  ESP_LOGI(LOG_TAG, "GPS ephemeris replay armed, waiting for receiver time");
}

/**
 * Commit or drop an armed ephemeris replay.
 *
 * Runs on the GPS task once a date has been committed after arming, so a date
 * left over from the previous session cannot answer for this one. A receiver
 * that never reports a time is a cold start with no clock at all: the cache age
 * cannot be established, so it is dropped rather than replayed blind.
 */
void GPS::serviceEphemerisArm(void) {
  if (!m_EphReplayArmed) {
    return;
  }

  // Only a date the receiver has actually sent since arming can bound the cache
  // age. A receiver with no clock, or one with RMC pruned, or one sending the
  // empty pre-fix RMC, leaves the parser holding the date the previous session
  // put there, and none of those may answer for this session.
  const status_t status = getStatusSnapshot();
  const uint32_t date = receiverDate(status);
  if (date == 0) {
    return;
  }
  const int64_t reported = receiverUtc(status);
  if (m_EphImplausible == 0) {
    // Nothing has committed since the arm. A date sequence change proves an
    // RMC arrived, even when the receiver corrected its clock on the same day.
    // The empty pre-fix RMC retains the previous date and does not advance the
    // sequence, so it cannot consume the arm.
    if (m_EphDateSequence == m_EphArmDateSequence) {
      // The arm stands until the next enable, which is the cold start case:
      // replaying a cache whose age cannot be established is the thing this is
      // here to prevent.
      return;
    }
  } else if (reported == m_EphImplausibleUtc) {
    // A real date has already committed, so the receiver is sending them and
    // the time is now trustworthy evidence. Re-enter on any newer reading.
    return;
  }
  if (reported <= 0) {
    // A committed but unusable date must not consume the arm: a real RMC date
    // still has to be able to answer.
    return;
  }

  const Casic::Eph::Freshness fresh =
      Casic::Eph::freshness(m_EphCaptureUtc, reported, EPH_CACHE_MAX_AGE_MS / 1000);

  if (fresh == Casic::Eph::Freshness::IMPLAUSIBLE) {
    // Not a verdict on its own. A cold-start AT6668 reports a coarse time
    // before it has decoded TOW, so a receiver clock behind the capture means
    // the receiver has not finished waking and it reports correctly seconds
    // later. That is the tier 2 case, so wait for the next valid RMC reading
    // rather than throwing the cache away on the first one. Bounded, though: a
    // receiver that keeps reporting behind the capture is wrong rather than waking.
    m_EphImplausibleUtc = reported;
    if (++m_EphImplausible < EPH_IMPLAUSIBLE_MAX) {
      return;
    }
    ESP_LOGI(LOG_TAG, "GPS receiver clock stayed behind the ephemeris cache, giving up");
    m_EphReplayArmed = false;
    m_EphReplay.clear();
    return;
  }

  m_EphReplayArmed = false;
  if (fresh != Casic::Eph::Freshness::REPLAY) {
    ESP_LOGI(LOG_TAG, "GPS ephemeris cache is older than the receiver clock allows");
    m_EphReplay.clear();
    return;
  }

  m_EphReplaySpans = Casic::splitFrames(m_EphReplay.data(), m_EphReplay.size());
  m_EphReplayIndex = 0;
  m_EphReplayNext = Platform::getInstance().tick();
  ESP_LOGI(LOG_TAG, "GPS ephemeris replay armed, %u frames",
           static_cast<unsigned>(m_EphReplaySpans.size()));
}

void GPS::storeEphemeris(void) {
  std::vector<uint8_t> data;
  size_t frameCount = 0;
  {
    const std::lock_guard<std::mutex> lock(m_EphMutex);
    data = m_EphCollector.data();
    frameCount = m_EphCollector.frameCount();
    m_EphCollector.clear();
  }
  if (data.empty() || (frameCount == 0)) {
    return;
  }

  // TinyGPSPlus accessors clear update flags, so they are read only through the
  // locked snapshot. Touching m_GPS here would race the UI task.
  const int64_t utc = receiverUtc(getStatusSnapshot());
  if (utc <= 0) {
    return;
  }

  eph_cache_header_t header = {
      EPH_CACHE_MAGIC,
      EPH_CACHE_VERSION,
      {0, 0, 0},
      utc,
      Platform::getInstance().tick(),
      static_cast<uint16_t>(frameCount),
      static_cast<uint16_t>(data.size()),
  };

  std::vector<uint8_t> blob(sizeof(header) + data.size());
  std::memcpy(blob.data(), &header, sizeof(header));
  std::memcpy(blob.data() + sizeof(header), data.data(), data.size());

  Preferences prefs;
  bool saved = false;
  if (prefs.begin(FURBLE_STR, false)) {
    saved = prefs.put("gps_eph", blob.data(), blob.size()) == blob.size();
    prefs.end();
  }
  if (saved) {
    ESP_LOGI(LOG_TAG, "GPS ephemeris cached, %u frames %u bytes", static_cast<unsigned>(frameCount),
             static_cast<unsigned>(data.size()));
  }
}

/**
 * Tier 2 ephemeris poll and paced replay.
 *
 * Replay drains one stored frame per pass, so a 2.6 kB cache does not choke the
 * receiver's navigation loop. Polling runs once per session on the first stable
 * fix and at most once an hour after that.
 */
void GPS::servicePoll(void) {
  if (!m_Enabled
      || (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT)) {
    return;
  }

  const uint32_t now = Platform::getInstance().tick();

  serviceEphemerisArm();

  // paced replay takes priority over polling
  if (!m_EphReplaySpans.empty() && (m_EphReplayIndex < m_EphReplaySpans.size())) {
    if (tickReached(now, m_EphReplayNext)) {
      const auto span = m_EphReplaySpans[m_EphReplayIndex];
      {
        const std::lock_guard<std::mutex> lock(m_TxMutex);
        uart_write_bytes(m_UART, m_EphReplay.data() + span.first, span.second);
        uart_wait_tx_done(m_UART, pdMS_TO_TICKS(TX_MS));
      }
      m_EphReplayIndex++;
      m_EphReplayNext = now + EPH_REPLAY_GAP_MS;
      if (m_EphReplayIndex >= m_EphReplaySpans.size()) {
        ESP_LOGI(LOG_TAG, "GPS ephemeris replay sent %u frames",
                 static_cast<unsigned>(m_EphReplaySpans.size()));
        m_EphReplaySpans.clear();
        m_EphReplay.clear();
        m_EphReplayIndex = 0;
      }
    }
    return;
  }

  // the ephemeris cache is CASIC MSG frames, which a u-blox receiver neither
  // sends nor accepts
  if ((m_AidMode.load() != 2) || (getBackend() != backend_t::NMEA)) {
    return;
  }

  // close the capture window and persist whatever came back
  if (m_EphPollActive) {
    if (tickReached(now, m_EphPollDeadline)) {
      m_EphCapture = false;
      m_EphPollActive = false;
      storeEphemeris();
      m_EphPolled = true;
      m_EphLastPoll = now;
    }
    return;
  }

  // Same ownership rule: FixQuality() writes, so it is read under the snapshot
  // lock rather than off the parser.
  const status_t fixStatus = getStatusSnapshot();
  const bool stableFix = fixStatus.fix && (fixStatus.location_age < MAX_AGE_MS);
  const bool due = !m_EphPolled || ((now - m_EphLastPoll) >= EPH_CACHE_WRITE_MS);
  if (!stableFix || !due) {
    return;
  }
  // do not interleave a poll with an outstanding configuration command
  if (m_ConfigPending || m_ConfigInFlight.has_value() || !m_ConfigQueue.empty()) {
    return;
  }

  {
    const std::lock_guard<std::mutex> lock(m_EphMutex);
    m_EphCollector.clear();
  }

  const std::array<uint8_t, 3> ids = {Casic::Eph::EPH_ID, Casic::Eph::ION_ID, Casic::Eph::UTC_ID};
  for (const uint8_t id : ids) {
    const std::vector<uint8_t> payload = {
        Casic::Eph::CLASS,
        id,
        static_cast<uint8_t>(CFG_MSG_POLL_RATE & 0xff),
        static_cast<uint8_t>((CFG_MSG_POLL_RATE >> 8) & 0xff),
    };
    sendBinaryFrame(CFG_CLASS, CFG_MSG_ID, payload);
  }

  m_EphCapture = true;
  m_EphPollActive = true;
  m_EphPollDeadline = now + EPH_POLL_MS;
  ESP_LOGI(LOG_TAG, "GPS ephemeris poll sent");
}

void GPS::disable(void) {
  m_Enabled = false;
  if (m_Task == NULL) {
    // No GPS UART on this board, so nothing to wind down and no pin to release.
    m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::ABSENT));
    return;
  }
  wakeGPSService(m_Queue);
  const std::lock_guard<std::mutex> serviceLock(m_ServiceMutex);
  // A planned power cut: let a receiver without a backup supply save its
  // configuration while the rail is still up. UBX uses UPD-SOS, Quectel saves
  // with PAIR513 and PQTMSAVEPAR, Unicore with CFGSAVE.
  saveOnShutdownBlocking();
  FURBLE_SIM_GPS_STATE("off");
  m_ConfigPending = false;
  m_ConfigQueue.clear();
  m_ConfigInFlight.reset();
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;
  m_RxBuffer.clear();
  m_LastLoggedFix = 0;
  m_LastLoggedStamp = 0;
  m_ProbePending.store(false);
  m_ReceiverState.store(static_cast<uint8_t>(receiver_state_t::UNKNOWN));
  m_DetectedBaud.store(0);
  resetUbx();
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  resetText();
#endif
  m_EphCapture = false;
  m_EphPollActive = false;
  m_EphReplayArmed = false;
  m_MonHwPending = false;

  // the SD writer task owns the track file, never touch it from here
  SD::getInstance().request(SD::request_t::CLOSE);

  {
    // serialise against a cycle pass still running on the GPS task
    std::lock_guard<std::mutex> guard(m_CycleMutex);
    m_ConfigPending = false;
    m_CycleRequest = false;
    m_BurstActive = false;
    m_ProbeDeadline = 0;
    m_Degraded.reset();
    m_CycleState = cycle_state_t::DISABLED;
  }
  publishCycleStatus();

  // power off, no mutex may be held across the PMIC access
  railOffOrRestart();

  releasePowerLock();

  m_FixCache = {};
  {
    const std::lock_guard<std::mutex> lock(m_FixMutex);
    m_CurrentFix = {};
  }
  m_HoldActive = false;
  m_HoldRemainingMs.store(0);
  m_Fix.store(static_cast<uint8_t>(Fix::NONE));
  m_Source.store(SOURCE_NONE);
  m_Satellites.store(0);

#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
  // Everything that reads the text state has finished: the save path above, the
  // rail restart, resetText() and the console, which sees an empty record from
  // here on. Give the bytes back while GPS is off.
  freeTextState();
#endif
}

bool GPS::setRailPower(bool enable) {
  // The receiver holds the EXT_5V rail through the platform's accounting, so a
  // cut is refused while the infrared circuit or a Grove device still needs it
  // (include/FurbleRail.h). The return is the PMIC read-back, never the
  // request: railOffOrRestart() restarts a receiver that was stopped for a cut
  // which did not take, and an enable that was refused leaves no hold behind.
  Platform &platform = Platform::getInstance();
  const bool reached = enable ? platform.railAcquire(PowerBackend::Rail::EXT_5V, RailHolder::GPS)
                              : platform.railRelease(PowerBackend::Rail::EXT_5V, RailHolder::GPS);
  if (!reached && Platform::canCutGpsRail()) {
    // A switched board that did not reach the request: the platform has
    // already logged why (interlock refusal, PMIC refusal or another holder).
    ESP_LOGD(LOG_TAG, "GPS rail %s not confirmed", enable ? "on" : "off");
  }
  return reached;
}

/** Refresh the setting from NVS. */
void GPS::reloadSetting(void) {
  m_AidMode.store(Settings::load<Settings::GPS_ASSIST>());
  reloadLogSettings();
  const uint8_t hold = Settings::load<Settings::GPS_HOLD>();
  m_HoldLimitMs.store(gpsHoldLimitMs(hold));
  m_Extrapolate.store(Settings::load<Settings::GPS_EXTRAP>());

  m_Enabled = Settings::load<Settings::GPS>();
  if (m_Enabled) {
    enable();
  } else {
    disable();
  }

  reloadMotionSetting();
}

/**
 * Refresh only the motion detector gate.
 *
 * reloadSetting() restarts the receiver: enable() parks the GPS task, re-sets
 * the UART baud, resets the parser, cycles the rail, re-enters ACQUIRING and
 * marks the $PCAS configuration pending. GPS_MOTION owns none of that, so
 * routing it through reloadSetting() would make an advisory detector toggle
 * cost a re-acquisition, and on the v1.1 unit a rail cut costs a ~108 s cold
 * start. Every GPS_MOTION write goes here instead. reloadSetting() still calls
 * it, because turning the receiver off has to take the detector with it.
 *
 * Only atomics and NVS reads, so the console and companion tasks call it
 * directly rather than through the UI request queue.
 */
void GPS::reloadMotionSetting(void) {
  // Cache only the persisted preference and receiver gate. The source is armed
  // later by the UI constructor, so caching isArmed() here would permanently
  // disable motion after an early startup reload.
  m_MotionEnabled.store(m_Enabled && Settings::load<Settings::GPS_MOTION>());
}

/** Refresh the cached GPX logging settings from NVS. */
void GPS::reloadLogSettings(void) {
  m_LogEnabled = SD::getInstance().isSupported() && Settings::load<Settings::SD_GPX>();
  m_LogPeriodMs =
      static_cast<uint32_t>(Settings::clampGPXPeriod(Settings::load<Settings::GPX_PERIOD>()))
      * 1000UL;
}

/** Is GPS enabled? */
bool GPS::isEnabled(void) const {
  return m_Enabled;
}

bool GPS::isMotionEnabled(void) const {
  return m_MotionEnabled.load() && IMU::MotionSource::getInstance().isArmed();
}

bool GPS::isStationary(void) const {
  return isMotionEnabled()
         && (IMU::MotionSource::getInstance().state() == IMU::MotionState::STATIONARY);
}

/** Start timer event to service/update GPS. */
void GPS::startService(void) {
#if !defined(FURBLE_NO_DISPLAY)
  if (m_Timer != NULL) {
    return;
  }

  m_Timer = lv_timer_create(
      [](lv_timer_t *timer) {
        FURBLE_SIM_TIMER_FIRE("gps_service_timer");
        auto *gps = static_cast<GPS *>(lv_timer_get_user_data(timer));
        gps->update();
      },
      SERVICE_MS, this);
#endif
}

/**
 * Log motion state transitions.
 *
 * IMU::MotionSource owns the detector: the same 60 s continuous-quiet hold and
 * immediate exit this PR used to implement itself, shared by all three
 * backends. Duplicating the hold here would stack two 60 s dwells and take 120 s
 * to report stationary, so the policy is consumed rather than reimplemented.
 *
 * This runs on the existing 1 Hz GPS service timer. The source is polled from
 * the UI housekeeping timer at the same 1 Hz, so a faster read could not see
 * anything sooner, and plans/20 forbids a consumer adding an lv_timer of its
 * own.
 *
 * ponytail: reading a 1 Hz source from a second unsynchronised 1 Hz timer adds
 * up to one second of skew to a transition. Nothing consumes isStationary() in
 * phase 1, so it costs nothing today. If PR15 needs the receiver to resume
 * sooner, subscribe to MotionSource::addCallback() instead of polling here; the
 * registry already reserves a slot for this consumer.
 */
void GPS::updateMotion(void) {
  const bool stationary = isStationary();
  if (m_MotionStationary.exchange(stationary) != stationary) {
    ESP_LOGI(LOG_TAG, "GPS motion: %s", stationary ? "stationary" : "moving");
  }
}

bool GPS::setExternalFix(const external_fix_t &fix) {
  if (fix.position_valid
      && ((!std::isfinite(fix.gps.latitude)) || (!std::isfinite(fix.gps.longitude))
          || (fix.gps.latitude < -90.0) || (fix.gps.latitude > 90.0) || (fix.gps.longitude < -180.0)
          || (fix.gps.longitude > 180.0))) {
    return false;
  }

  if (fix.accuracy_valid && ((!std::isfinite(fix.accuracy_m)) || (fix.accuracy_m < 0.0F))) {
    return false;
  }

  if (fix.time_valid) {
    // The public snapshot uses unsigned int fields, while the companion wire
    // representation narrows them. Reject values that cannot be represented
    // before converting so malformed direct callers cannot wrap into a valid
    // calendar tuple.
    if (fix.timesync.year > std::numeric_limits<uint16_t>::max()
        || fix.timesync.month > std::numeric_limits<uint8_t>::max()
        || fix.timesync.day > std::numeric_limits<uint8_t>::max()
        || fix.timesync.hour > std::numeric_limits<uint8_t>::max()
        || fix.timesync.minute > std::numeric_limits<uint8_t>::max()
        || fix.timesync.second > std::numeric_limits<uint8_t>::max()
        || fix.timesync.centisecond > std::numeric_limits<uint8_t>::max()) {
      return false;
    }
    uint64_t epoch_us = 0;
    if (!TimeKeeperPolicy::utcToEpochUs(
            static_cast<uint16_t>(fix.timesync.year), static_cast<uint8_t>(fix.timesync.month),
            static_cast<uint8_t>(fix.timesync.day), static_cast<uint8_t>(fix.timesync.hour),
            static_cast<uint8_t>(fix.timesync.minute), static_cast<uint8_t>(fix.timesync.second),
            static_cast<uint8_t>(fix.timesync.centisecond), epoch_us)) {
      return false;
    }
    (void)TimeKeeper::getInstance().updateUtc(
        TimeSource::COMPANION, static_cast<uint16_t>(fix.timesync.year),
        static_cast<uint8_t>(fix.timesync.month), static_cast<uint8_t>(fix.timesync.day),
        static_cast<uint8_t>(fix.timesync.hour), static_cast<uint8_t>(fix.timesync.minute),
        static_cast<uint8_t>(fix.timesync.second), static_cast<uint8_t>(fix.timesync.centisecond),
        5000);
  }

  const uint64_t now_ms = esp_timer_get_time() / 1000;
  const std::lock_guard<std::mutex> lock(m_ExternalMutex);
  m_ExternalFix = fix;
  m_ExternalFixReceivedMs = now_ms;
  m_HasExternalFix = true;
  return true;
}

bool GPS::getCurrentFix(external_fix_t &fix) const {
  const std::lock_guard<std::mutex> lock(m_FixMutex);
  fix = m_CurrentFix;
  return fix.position_valid;
}

void GPS::clearExternalFix(void) {
  const std::lock_guard<std::mutex> lock(m_ExternalMutex);
  m_ExternalFix = {};
  m_ExternalFixReceivedMs = 0;
  m_HasExternalFix = false;

  // Dropping the companion ends that fix source, so its cached position must
  // not keep being held. The cache belongs to the update() caller, so raise a
  // flag here and let update() clear it.
  m_ExternalDropped.store(true);
}

/** Send GPS data updates to the control task. */
void GPS::update(void) {
  updateMotion();

  const uint64_t now_ms = esp_timer_get_time() / 1000;
  const uint32_t now_tick = Platform::getInstance().tick();

  // A cached companion fix dies with its companion. A cached wired fix does not.
  if (m_ExternalDropped.exchange(false) && (m_FixCache.source == SOURCE_COMPANION)) {
    m_FixCache = {};
    m_HoldActive = false;
    m_HoldRemainingMs.store(0);
  }
  Camera::gps_t dgps = {};
  Camera::timesync_t timesync = {};
  source_t source = SOURCE_NONE;
  uint8_t satellites = 0;
  bool altitudeValid = false;
  float accuracyM = 0.0F;
  bool accuracyValid = false;
  const status_t status = getStatusSnapshot();
  // When the receiver produced this fix, not when update() got round to looking
  // at it. A fix is only declared stale after the freshness window, so anchoring
  // on now_tick would throw away up to that whole window: the held timestamp
  // would start a full window behind, and the projection would travel a full
  // window short.
  uint32_t fix_tick = now_tick;
  double course_deg = 0.0;
  double speed_mps = 0.0;
  bool course_valid = false;
  bool speed_valid = false;

  if (wiredFixIsFresh(status)) {
    source = SOURCE_UART;
    dgps = {
        status.latitude,
        status.longitude,
        status.altitude,
        status.satellites,
    };
    timesync = {
        status.year,   status.month,  status.day,         status.hour,
        status.minute, status.second, status.centisecond,
    };
    if (status.date_valid && status.time_valid && status.time_resolved) {
      // A u-blox receiver states its own time accuracy; NMEA keeps 1 s.
      const uint32_t uncertainty_ms =
          status.from_pvt ? std::max<uint32_t>(1000, status.t_acc_ns / 1000000) : 1000;
      (void)TimeKeeper::getInstance().updateUtc(
          TimeSource::GPS, static_cast<uint16_t>(timesync.year),
          static_cast<uint8_t>(timesync.month), static_cast<uint8_t>(timesync.day),
          static_cast<uint8_t>(timesync.hour), static_cast<uint8_t>(timesync.minute),
          static_cast<uint8_t>(timesync.second), static_cast<uint8_t>(timesync.centisecond),
          uncertainty_ms);
    }
    // NTP supplies time when synced. GPS still supplies the position.
    (void)WiFi::getNtpTimesync(timesync);
    updateAidCache(dgps, timesync);
    satellites = static_cast<uint8_t>(std::min<uint32_t>(status.satellites, 255u));
    altitudeValid = status.altitude_valid;
    // a u-blox receiver reports its own horizontal estimate in NAV-PVT
    accuracyM = status.h_acc_m;
    accuracyValid = status.accuracy_valid;
    fix_tick = now_tick - status.time_age;
    course_valid = status.course_valid && (status.course_age < MAX_AGE_MS);
    speed_valid = status.speed_valid && (status.speed_age < MAX_AGE_MS);
    if (course_valid) {
      course_deg = status.course_deg;
    }
    if (speed_valid) {
      speed_mps = status.speed_mps;
    }
  } else {
    external_fix_t external = {};
    uint64_t received_ms = 0;
    bool has_external = false;
    {
      const std::lock_guard<std::mutex> lock(m_ExternalMutex);
      external = m_ExternalFix;
      received_ms = m_ExternalFixReceivedMs;
      has_external = m_HasExternalFix;
    }

    const uint64_t elapsed_ms = now_ms - received_ms;
    if (has_external && external.position_valid && external.time_valid && (elapsed_ms < MAX_AGE_MS)
        && ((static_cast<uint64_t>(external.age_ms) + elapsed_ms) < MAX_AGE_MS)) {
      source = SOURCE_COMPANION;
      dgps = external.gps;
      if (!external.altitude_valid) {
        dgps.altitude = 0.0;
      }
      timesync = external.timesync;
      satellites = static_cast<uint8_t>(std::min<uint32_t>(external.gps.satellites, 255u));
      altitudeValid = external.altitude_valid;
      accuracyM = external.accuracy_m;
      accuracyValid = external.accuracy_valid;
      // The companion reports how old its fix already was when it sent it, on
      // top of how long ago it arrived here.
      fix_tick = now_tick - static_cast<uint32_t>(external.age_ms + elapsed_ms);
    }
  }

  Fix fix = Fix::NONE;
  if (source != SOURCE_NONE) {
    m_FixCache = {
        dgps,
        timesync,
        fix_tick,
        course_deg,
        speed_mps,
        source,
        course_valid && std::isfinite(course_deg),
        speed_valid && std::isfinite(speed_mps),
        true,
    };
    m_HoldActive = false;
    m_HoldRemainingMs.store(0);
    fix = Fix::LIVE;
  } else if (m_FixCache.valid) {
    if (!m_HoldActive) {
      m_HoldStartTick = now_tick;
      m_HoldActive = true;
    }

    const uint32_t hold_limit_ms = m_HoldLimitMs.load();
    const uint32_t hold_elapsed_ms = now_tick - m_HoldStartTick;
    Camera::timesync_t held_timesync = {};
    if (gpsHoldInBound(hold_elapsed_ms, hold_limit_ms)
        && gpsAdvanceUtc(m_FixCache.timesync, now_tick - m_FixCache.tick, held_timesync)) {
      dgps = m_FixCache.gps;
      timesync = held_timesync;
      source = m_FixCache.source;
      satellites =
          static_cast<uint8_t>(std::min<uint32_t>(static_cast<uint32_t>(dgps.satellites), 255u));

      // No motion source exists yet, so a stationary result is never assumed.
      // The reported speed is the only evidence of motion available here.
      if (gpsExtrapolateAllowed(m_Extrapolate.load(), m_FixCache.course_valid,
                                m_FixCache.speed_valid, m_FixCache.speed_mps)) {
        gpsExtrapolate(m_FixCache.gps.latitude, m_FixCache.gps.longitude, m_FixCache.course_deg,
                       m_FixCache.speed_mps,
                       gpsExtrapolateElapsedMs(now_tick - m_FixCache.tick, hold_elapsed_ms),
                       dgps.latitude, dgps.longitude);
      }

      m_HoldRemainingMs.store(gpsHoldRemainingMs(hold_elapsed_ms, hold_limit_ms));
      fix = Fix::HELD;
    }
  }

  if (fix != Fix::HELD) {
    m_HoldRemainingMs.store(0);
  }

  external_fix_t current = {};
  if (fix != Fix::NONE) {
    current.gps = dgps;
    current.timesync = timesync;
    current.age_ms = now_tick - fix_tick;
    current.position_valid = true;
    current.time_valid = true;
    current.altitude_valid = altitudeValid;
    current.accuracy_m = accuracyM;
    current.accuracy_valid = accuracyValid;
  }
  {
    const std::lock_guard<std::mutex> lock(m_FixMutex);
    m_CurrentFix = current;
  }

  m_Source.store(static_cast<uint8_t>(source));
  m_Satellites.store(satellites);
  m_Fix.store(static_cast<uint8_t>(fix));

  if (fix != Fix::NONE) {
    Control::getInstance().updateGPS(dgps, timesync);

    if ((source == SOURCE_UART) && (fix == Fix::LIVE)) {
      const uint32_t fixSequence = status.fix_sequence;
      if ((fixSequence != 0) && (fixSequence != m_PushedSequence.load())) {
        // raise the request before publishing the sequence, so a reader that
        // sees the fix pushed also sees its request
        if (dutyCycleEnabled()) {
          m_CycleRequest = true;
        }
        m_PushedSequence = fixSequence;
      }
    }

    // both fix sources are logged, the point is built from the normalized
    // dgps and timesync values and only queued, the SD writer task does the I/O.
    // A held or extrapolated fix is deliberately not logged: the camera geotag
    // wants the last known position, but a track log would record an hour of
    // synthetic points that no reader could tell from measured ones.
    if (m_LogEnabled.load() && (fix == Fix::LIVE)) {
      const uint32_t now = Platform::getInstance().tick();
      if ((m_LastLoggedFix == 0) || ((now - m_LastLoggedFix) >= m_LogPeriodMs.load())) {
        // a stale fix repeats its timestamp under duty cycling, log it once
        const uint64_t stamp =
            (((((static_cast<uint64_t>(timesync.year) * 16 + timesync.month) * 32 + timesync.day)
                   * 32
               + timesync.hour)
                  * 64
              + timesync.minute)
             * 64)
            + timesync.second;
        if (stamp != m_LastLoggedStamp) {
          const GPX::point_t point = {
              dgps.latitude,
              dgps.longitude,
              dgps.altitude,
              altitudeValid,
              dgps.satellites,
              static_cast<uint16_t>(timesync.year),
              static_cast<uint8_t>(timesync.month),
              static_cast<uint8_t>(timesync.day),
              static_cast<uint8_t>(timesync.hour),
              static_cast<uint8_t>(timesync.minute),
              static_cast<uint8_t>(timesync.second),
          };

          if (SD::getInstance().logPoint(point)) {
            m_LastLoggedFix = now;
            m_LastLoggedStamp = stamp;
            m_LogDropWarned = false;
          } else if (!m_LogDropWarned) {
            // warn once per run of drops, a full queue repeats every period
            m_LogDropWarned = true;
            ESP_LOGW(LOG_TAG, "GPX point dropped, SD writer queue is full.");
          }
        }
      }
    }
  }

#if !defined(FURBLE_NO_DISPLAY)
  // the degraded, self recovering cycle keeps retrying with the lock released.
  // Surface it on screen so a degraded GPS is not console only: a subtle warning
  // tint on the status icon, and, when there is no fix to show, the searching
  // glyph so a retrying GPS never looks switched off.
  const bool degraded = gpsIndicatorDegraded(m_Enabled.load(), isDegraded());

  // setting the source invalidates the image and forces a decode, only do it
  // when the icon actually changes
  const lv_image_dsc_t *symbol = &icon_location_disabled;
  if (fix == Fix::HELD || (fix == Fix::LIVE && source == SOURCE_COMPANION)) {
    symbol = &icon_location_searching;
  } else if (fix == Fix::LIVE) {
    symbol = &icon_my_location;
  } else if (degraded) {
    symbol = &icon_location_searching;
  }
  if ((m_Icon != NULL) && (m_IconSymbol != symbol)) {
    m_IconSymbol = symbol;
    lv_image_set_src(m_Icon, symbol);
  }

  // the tint is a local recolor override, guarded so the poll only touches the
  // style on a change. Clearing removes the local property so the theme recolor
  // returns, so recovery or a GPS off restores the normal icon.
  if ((m_Icon != NULL) && (m_IconDegraded != degraded)) {
    m_IconDegraded = degraded;
    if (degraded) {
      lv_obj_set_style_image_recolor(m_Icon, lv_color_hex(0xFFB300), 0);
      lv_obj_set_style_image_recolor_opa(m_Icon, LV_OPA_COVER, 0);
    } else {
      lv_obj_remove_local_style_prop(m_Icon, LV_STYLE_IMAGE_RECOLOR, 0);
      lv_obj_remove_local_style_prop(m_Icon, LV_STYLE_IMAGE_RECOLOR_OPA, 0);
    }
  }
#endif
}

bool GPS::wiredFixIsFresh(const status_t &status) const {
  return m_Enabled && status.position_valid && (status.location_age < MAX_AGE_MS)
         && status.date_valid && (status.date_age < MAX_AGE_MS) && status.time_valid
         && (status.time_age < MAX_AGE_MS) && status.fix;
}

GPS::source_t GPS::getSource(void) const {
  return static_cast<source_t>(m_Source.load());
}

uint8_t GPS::getSatellites(void) const {
  return m_Satellites.load();
}

GPS::Fix GPS::getFix(void) const {
  return static_cast<Fix>(m_Fix.load());
}

uint32_t GPS::getHoldRemainingMs(void) const {
  return m_HoldRemainingMs.load();
}

uint32_t GPS::getHoldLimitMs(void) const {
  return m_HoldLimitMs.load();
}

void GPS::completeNavxQuery(void) {
  if (!m_ConfigInFlight.has_value() || !m_ConfigInFlight->navx_query || !m_NavxPayloadValid
      || !m_ConfigNavxAcked) {
    return;
  }

  const size_t queryStatus = m_ConfigInFlight->status_index;
  std::vector<uint8_t> write(m_NavxPayload.begin(), m_NavxPayload.end());
  m_ConfigInFlight.reset();
  m_ConfigAttempts = 0;
  m_ConfigNavxAcked = false;
  m_NavxPayloadValid = false;
  {
    const std::lock_guard<std::mutex> lock(m_ConfigMutex);
    m_ConfigStatus[queryStatus].state = CONFIG_ACKED;
  }

  std::string fallback;
  if (m_NavxConstelSet) {
    fallback = "PCAS04," + std::to_string(m_NavxConstelVal);
  }
  if (m_NavxDyModelSet) {
    if (!fallback.empty()) {
      fallback += '\n';
    }
    fallback += "PCAS11," + std::to_string(m_NavxDyModelVal);
  }
  GpsNavx::apply(write.data(), write.size(),
                 {m_NavxConstelSet, m_NavxConstelVal, m_NavxDyModelSet, m_NavxDyModelVal});
  enqueueConfig(CFG_CLASS, CFG_NAVX_ID, write, fallback, false, true);
}

void GPS::handleNavxResponse(const uint8_t *payload, size_t length) {
  if (!m_ConfigInFlight.has_value() || !m_ConfigInFlight->navx_query
      || (m_ConfigInFlight->class_id != CFG_CLASS) || (m_ConfigInFlight->message_id != CFG_NAVX_ID)
      || (length != NAVX_PAYLOAD_SIZE)) {
    return;
  }

  std::copy(payload, payload + length, m_NavxPayload.begin());
  m_NavxPayloadValid = true;
  completeNavxQuery();
}

void GPS::serviceBinary(const uint8_t *frame, size_t length) {
  if (length < BINARY_FRAME_OVERHEAD) {
    return;
  }

  const uint16_t payloadLength = readU16(frame + 2);
  if (length != (BINARY_FRAME_OVERHEAD + payloadLength)) {
    return;
  }

  const uint8_t class_id = frame[4];
  const uint8_t message_id = frame[5];
  const uint8_t *payload = frame + BINARY_HEADER_SIZE;

  // tier 2: store polled ephemeris frames verbatim for later replay
  if (m_EphCapture.load() && Casic::Eph::isEphemerisMessage(class_id, message_id)) {
    const std::lock_guard<std::mutex> lock(m_EphMutex);
    m_EphCollector.feed(frame, length);
    return;
  }

  // MON-HW interference snapshot, hardware-tuning-pending
  if (m_MonHwPending.load() && (class_id == MON_CLASS) && (message_id == MON_HW_ID)) {
    m_MonHwPending.store(false);
    const std::lock_guard<std::mutex> lock(m_MonHwMutex);
    m_MonHw = Casic::parseMonHw(payload, payloadLength);
    m_MonHwHave = true;
    m_MonHwRawLen = std::min(static_cast<size_t>(payloadLength), m_MonHwRaw.size());
    std::copy(payload, payload + m_MonHwRawLen, m_MonHwRaw.begin());
    return;
  }

  if ((class_id == ACK_CLASS) && ((message_id == ACK_ACK_ID) || (message_id == ACK_NACK_ID))
      && (payloadLength >= 2)) {
    if (m_ConfigInFlight.has_value() && (payload[0] == m_ConfigInFlight->class_id)
        && (payload[1] == m_ConfigInFlight->message_id)) {
      if ((message_id == ACK_ACK_ID) && m_ConfigInFlight->navx_query) {
        m_ConfigNavxAcked = true;
        {
          const std::lock_guard<std::mutex> lock(m_ConfigMutex);
          auto &status = m_ConfigStatus[m_ConfigInFlight->status_index];
          status.state = CONFIG_ACKED;
          status.attempts = m_ConfigAttempts;
        }
        completeNavxQuery();
      } else {
        finishConfigCommand(message_id == ACK_ACK_ID ? CONFIG_ACKED : CONFIG_NACKED);
      }
    }
    return;
  }

  if ((class_id == CFG_CLASS) && (message_id == CFG_NAVX_ID)
      && (payloadLength == NAVX_PAYLOAD_SIZE)) {
    handleNavxResponse(payload, payloadLength);
  }
}

void GPS::processNmea(uint8_t *data, size_t length) {
  if (length == 0) {
    return;
  }

  Console::gpsRaw(reinterpret_cast<const char *>(data), length);
  {
    const std::lock_guard<std::mutex> lock(m_GPSMutex);
    // isUpdated() is a one-shot parser signal. Clear any prior parser update
    // before encoding so evidence cannot be inherited from an empty RMC in an
    // earlier UART read.
    if (m_GPS.date.isUpdated()) {
      (void)m_GPS.date.value();
    }
    if (m_GPS.location.isUpdated()) {
      (void)m_GPS.location.FixQuality();
    }
    // Consume one-shot parser signals per byte. A valid location update marks
    // this burst once; parser age is not a fresh-fix boundary.
    for (size_t i = 0; i < length; ++i) {
      m_GPS.encode(reinterpret_cast<char *>(data + i), 1);
      noteEphemerisDate(data + i, 1, m_GPS.date.isUpdated());
      if (m_GPS.date.isUpdated()) {
        (void)m_GPS.date.value();
      }
      if (m_GPS.location.isUpdated()) {
        const auto quality = m_GPS.location.FixQuality();
        if (m_GPS.location.isValid() && (quality != TinyGPSLocation::Quality::Invalid)
            && (m_FixSequence.load() != m_BurstSequence.load())) {
          m_FixSequence = m_BurstSequence.load();
#if defined(FURBLE_SIM)
          m_SimFreshFixesParsed.fetch_add(1);
          // The burst after STANDBY/RAIL_OFF is the duty wake this counter
          // isolates from the acquisition fix that armed the cycle.
          if (m_DutyWake) {
            m_SimDutyWakeFixesParsed.fetch_add(1);
          }
#endif
        }
      }
    }
  }
  captureSentences(reinterpret_cast<const char *>(data), length);
}

/** Record only a checksum-valid RMC with a nonempty date field. */
void GPS::noteEphemerisDate(const uint8_t *data, size_t length, bool dateUpdated) {
  for (size_t i = 0; i < length; ++i) {
    const char c = static_cast<char>(data[i]);
    if ((c == '\r') || (c == '\n')) {
      if ((m_EphNmeaCommitPending || dateUpdated) && hasValidRmcDate(m_EphNmeaPartial)) {
        m_EphDateSequence++;
      }
      m_EphNmeaPartial.clear();
      m_EphNmeaCommitPending = false;
      continue;
    }
    if (c == '$') {
      // A new start before CR/LF invalidates the unfinished sentence. TinyGPS++
      // also resets its parser at '$', so do not carry its commit evidence over.
      m_EphNmeaPartial.clear();
      m_EphNmeaPartial.push_back(c);
      m_EphNmeaCommitPending = false;
      continue;
    }
    if (m_EphNmeaPartial.size() >= SENTENCE_LEN) {
      // Keep unterminated/noisy input bounded to the same maximum used by the
      // raw NMEA page; the next '$' or CR/LF above recovers the parser.
      continue;
    }
    m_EphNmeaPartial.push_back(c);
    if (dateUpdated && !m_EphNmeaCommitPending && hasValidRmcDate(m_EphNmeaPartial)) {
      // Keep parser commit evidence until the CR/LF that completes this line.
      m_EphNmeaCommitPending = true;
    }
  }
}

void GPS::processSerial(const uint8_t *data, size_t length) {
  m_RxBuffer.insert(m_RxBuffer.end(), data, data + length);

  // The split is pure (lib/furble/protocol/GpsDemux) so the host fuzzer runs
  // the same demultiplexer. The piece list is a member so a read pass does
  // not allocate once it has grown.
  m_DemuxPieces.clear();
  const size_t used = GpsDemux::split(m_RxBuffer.data(), m_RxBuffer.size(), m_DemuxPieces);
  for (const auto &piece : m_DemuxPieces) {
    uint8_t *bytes = m_RxBuffer.data() + piece.offset;
    switch (piece.kind) {
      case GpsDemux::Kind::NMEA:
        processNmea(bytes, piece.length);
        break;
      case GpsDemux::Kind::CASIC:
        Console::gpsBinary(bytes, piece.length);
        serviceBinary(bytes, piece.length);
        break;
      case GpsDemux::Kind::UBX:
        Console::gpsBinary(bytes, piece.length);
        serviceUbx(bytes, piece.length);
        break;
      case GpsDemux::Kind::VENDOR:
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT
        // A Quectel $PAIR/$PQTM or Unicore $CFG line: the identification answer
        // and the acknowledgement of the command in flight.
        serviceText(bytes, piece.length);
#endif
        break;
      case GpsDemux::Kind::DROP:
        break;
    }
  }
  m_RxBuffer.erase(m_RxBuffer.begin(), m_RxBuffer.begin() + used);
}

/** Read and decode the GPS data from serial port. */
void GPS::serviceSerial(void) {
  std::array<uint8_t, BUFFER_SIZE> buffer;

  // Block, never skip: see serviceCycle(). This pass consumes the UART event,
  // so returning without a read lost the whole burst.
  const std::lock_guard<std::mutex> lock(m_CycleMutex);
  if (!m_Enabled
      || (static_cast<receiver_state_t>(m_ReceiverState.load()) == receiver_state_t::ABSENT)) {
    // enable() or disable() is waiting to reset, or the receiver is absent;
    // drop this pass before a late frame can update the fix.
    return;
  }

  FURBLE_SIM_DUTY_SCOPE();
  int bytes = uart_read_bytes(m_UART, buffer.data(), buffer.size(), 1);
  if (bytes > 0) {
    // Mirror the exact UART chunk before demultiplexing, so raw hex mode sees
    // binary CASIC frames as well as NMEA text.
    Console::gpsHex(buffer.data(), bytes);
    const uint32_t passedBefore = getCounters().passed;
    const uint32_t pvtBefore = m_UbxPvtCount.load();

    // processSerial demultiplexes NMEA text, CASIC and UBX frames and vendor
    // command lines. NMEA bytes route through processNmea, which does the
    // console echo, TinyGPSPlus encode and sentence capture. Burst and fix
    // sequence tracking stay here so they run once per read pass.
    processSerial(buffer.data(), bytes);

    // Only a checksum-valid NMEA sentence starts or extends a burst. Line
    // noise, malformed NMEA, and binary-only frames must not clear the
    // acquisition deadline, move ACQUIRING into BURST, or extend the burst
    // gap. beginBurst() owns the last-sentence timestamp.
    // A NAV-PVT is navigation output too, so a u-blox receiver keeps its
    // bursts even with NMEA disabled.
    if ((getCounters().passed != passedBefore) || (m_UbxPvtCount.load() != pvtBefore)) {
      beginBurst(Platform::getInstance().tick());
    }
  }
}

/** Split the raw stream into sentences for the debug and satellite pages. */
void GPS::captureSentences(const char *data, size_t length) {
  const bool ring = m_Capture.load();
  const bool sats = m_SatCapture.load();
  if (!ring && !sats) {
    return;
  }

  std::lock_guard<std::mutex> lock(m_CaptureMutex);

  for (size_t i = 0; i < length; i++) {
    const char c = data[i];

    if ((c == '\r') || (c == '\n')) {
      if (!m_Partial.empty()) {
        if (ring) {
          m_Sentences[m_SentenceNext] = m_Partial;
          m_SentenceNext = (m_SentenceNext + 1) % m_Sentences.size();
        }
        if (sats) {
          feedSatellite(m_Partial);
        }
        m_Partial.clear();
      }
    } else if (m_Partial.size() < SENTENCE_LEN) {
      m_Partial += c;
    }
  }
}

void GPS::feedSatellite(const std::string &sentence) {
  std::lock_guard<std::mutex> lock(m_SatMutex);
  m_SatTable.feed(sentence);
}

void GPS::setSatelliteCapture(bool capture) {
  {
    std::lock_guard<std::mutex> lock(m_SatMutex);
    if (capture) {
      m_SatTable.clear();
    }
  }
  m_SatCapture.store(capture);

  if (!m_Enabled) {
    return;
  }

  const backend_t backend = getBackend();
  if ((backend == backend_t::UBX) || (backend == backend_t::UNICORE)
      || (backend == backend_t::QUECTEL)) {
    // A u-blox receiver prints GSA and GSV by default, and $PCAS03 means
    // nothing to it. The vendor text parts decide their sentence set in the
    // configuration queue, so this page does not rewrite it under the driver.
    return;
  }

  if (capture) {
    // temporarily add GSA and GSV so the page has data to render
    sendCommand(Casic::sentenceCommand(Casic::SentenceSet::SATELLITE));
  } else if (Settings::load<Settings::GPS_NMEA>()) {
    // restore the user's pruned set
    sendCommand(Casic::sentenceCommand(Casic::SentenceSet::PRUNE));
  } else {
    // restore the default full set
    sendCommand(Casic::sentenceCommand(Casic::SentenceSet::STANDARD));
  }
}

GPS::satellite_report_t GPS::getSatelliteReport(void) {
  std::lock_guard<std::mutex> lock(m_SatMutex);
  satellite_report_t report;
  report.satellites = m_SatTable.satellites();
  report.dop = m_SatTable.dop();
  report.in_view = m_SatTable.inView();
  report.used = m_SatTable.used();
  return report;
}

void GPS::pollMonHw(void) {
  {
    std::lock_guard<std::mutex> lock(m_MonHwMutex);
    m_MonHwHave = false;
  }
  {
    const backend_t backend = getBackend();
    if ((backend == backend_t::UBX) || (backend == backend_t::QUECTEL)
        || (backend == backend_t::UNICORE)) {
      // MON-HW is a CASIC message. A u-blox receiver has no such message, and
      // neither Quectel nor Unicore documents this layout. UNKNOWN, DETECTING
      // and NMEA still poll: the console command is the CASIC path's own tool,
      // and it must work before the receiver has been identified.
      return;
    }
  }
  m_MonHwPending.store(true);

  // CFG-MSG poll of MON-HW at rate 0xFFFF asks for one copy
  const std::vector<uint8_t> payload = {
      MON_CLASS,
      MON_HW_ID,
      static_cast<uint8_t>(CFG_MSG_POLL_RATE & 0xff),
      static_cast<uint8_t>((CFG_MSG_POLL_RATE >> 8) & 0xff),
  };
  sendBinaryFrame(CFG_CLASS, CFG_MSG_ID, payload);
}

GPS::monhw_report_t GPS::getMonHw(void) {
  std::lock_guard<std::mutex> lock(m_MonHwMutex);
  monhw_report_t report;
  report.hw = m_MonHw;
  report.have = m_MonHwHave;
  report.raw = m_MonHwRaw;
  report.raw_length = m_MonHwRawLen;
  return report;
}

GPS::receiver_state_t GPS::getReceiverState(void) const {
  // No installed driver means no receiver can answer this session, whatever
  // enable() and disable() last stored. Deriving it here keeps the console,
  // the diagnostics page and the simulator query on one answer.
  if (m_UartInstallFailed.load()) {
    return receiver_state_t::ABSENT;
  }
  return static_cast<receiver_state_t>(m_ReceiverState.load());
}

uint32_t GPS::getDetectedBaud(void) const {
  return m_DetectedBaud.load();
}

const char *GPS::receiverStateName(receiver_state_t state) {
  switch (state) {
    case receiver_state_t::UNKNOWN:
      return "unknown";
    case receiver_state_t::DETECTING:
      return "detecting";
    case receiver_state_t::PRESENT:
      return "present";
    case receiver_state_t::ABSENT:
      return "absent";
  }
  return "unknown";
}

/** Start or stop raw NMEA sentence capture. */
void GPS::setCapture(bool capture) {
  std::lock_guard<std::mutex> lock(m_CaptureMutex);

  m_Capture = capture;
  if (!capture) {
    for (auto &sentence : m_Sentences) {
      sentence.clear();
    }
    m_SentenceNext = 0;
    m_Partial.clear();
  }
}

/** Get the captured raw NMEA sentences, oldest first. */
std::vector<std::string> GPS::getSentences(void) {
  std::vector<std::string> sentences;

  std::lock_guard<std::mutex> lock(m_CaptureMutex);

  for (size_t i = 0; i < m_Sentences.size(); i++) {
    const auto &sentence = m_Sentences[(m_SentenceNext + i) % m_Sentences.size()];
    if (!sentence.empty()) {
      sentences.push_back(sentence);
    }
  }

  return sentences;
}

GPS::counters_t GPS::getCounters(void) const {
  const std::lock_guard<std::mutex> lock(m_GPSMutex);
  return {m_GPS.charsProcessed(), m_GPS.passedChecksum(), m_GPS.failedChecksum()};
}

GPS::status_t GPS::getStatusSnapshot(void) const {
  const std::lock_guard<std::mutex> lock(m_GPSMutex);
  TinyGPSPlus &gps = m_GPS;
  const TinyGPSLocation::Quality quality = gps.location.FixQuality();

  status_t status = {};
  status.position_valid = gps.location.isValid();
  status.date_valid = gps.date.isValid();
  status.time_valid = gps.time.isValid();
  status.altitude_valid = gps.altitude.isValid();
  // TinyGPSPlus keeps the last valid location and quality long after the
  // receiver stops producing sentences. A fix is only present while it is
  // fresh; otherwise the status would claim a fix with zero satellites
  // indefinitely. Sample the age once so the predicate and the reported age
  // cannot straddle MAX_AGE_MS and disagree.
  const GPSFreshness::fix_t fix = GPSFreshness::evaluate(
      status.position_valid, quality != TinyGPSLocation::Quality::Invalid,
      [&gps]() { return gps.location.age(); }, MAX_AGE_MS);
  status.fix = fix.fix;
  status.satellites = gps.satellites.value();
  status.latitude = gps.location.lat();
  status.longitude = gps.location.lng();
  status.altitude = gps.altitude.meters();
  status.speed_kmph = gps.speed.kmph();
  // Course and speed feed the dead reckoning in update(), which runs on the UI
  // task. deg() and mps() clear the parser's update flag, so like every other
  // accessor they are read here under the lock rather than there without it.
  status.course_valid = gps.course.isValid();
  status.speed_valid = gps.speed.isValid();
  status.course_age = gps.course.age();
  status.speed_age = gps.speed.age();
  status.course_deg = gps.course.deg();
  status.speed_mps = gps.speed.mps();
  status.hdop = gps.hdop.hdop();
  status.location_age = fix.locationAgeMs;
  status.date_age = gps.date.age();
  status.time_age = gps.time.age();
  status.year = static_cast<uint16_t>(gps.date.year());
  status.month = gps.date.month();
  status.day = gps.date.day();
  status.hour = gps.time.hour();
  status.minute = gps.time.minute();
  status.second = gps.time.second();
  status.centisecond = gps.time.centisecond();
  status.chars_processed = gps.charsProcessed();
  status.sentences_passed = gps.passedChecksum();
  status.sentences_failed = gps.failedChecksum();
  status.fix_sequence = m_FixSequence.load();
  status.time_resolved = true;
  applyPvt(status);
  return status;
}

}  // namespace Furble
