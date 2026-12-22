#ifndef FURBLE_OTA_H
#define FURBLE_OTA_H

#include <cstddef>
#include <cstdint>

namespace Furble {
namespace OTA {

/** Lifecycle of one explicit OTA update request. */
enum class State : uint8_t {
  Idle,
  Checking,
  Downloading,
  Verifying,
  Applying,
  Done,
  Error,
};

/** Failure reported by the state machine. */
enum class Error : uint8_t {
  None,
  Busy,
  InvalidRequest,
  InvalidResume,
  CheckFailed,
  DownloadFailed,
  VerificationFailed,
  ApplyFailed,
  Aborted,
};

/** Result of one non-blocking transport download poll. */
enum class DownloadResult : uint8_t {
  InProgress,
  Complete,
  Failed,
};

struct DownloadProgress {
  DownloadResult result = DownloadResult::InProgress;
  size_t bytesDownloaded = 0;
  size_t totalBytes = 0;
};

/**
 * Narrow seam between the OTA state machine and a delivery implementation.
 *
 * check() opens the update source and returns its image size when known. The
 * resume offset is a byte checkpoint from a previous attempt. download() is
 * polled until it returns Complete. verify() authenticates and closes the
 * staged image, while apply() makes it the next boot image. A transport must
 * make abort() safe before and after a failed operation.
 */
class Transport {
 public:
  virtual ~Transport() = default;

  virtual bool check(const char *url, size_t resumeOffset, size_t &totalBytes) = 0;
  virtual DownloadProgress download() = 0;
  virtual bool verify() = 0;
  virtual bool apply() = 0;
  virtual void abort() = 0;
};

struct Snapshot {
  State state = State::Idle;
  Error error = Error::None;
  uint8_t progress = 0;
  size_t bytesDownloaded = 0;
  size_t totalBytes = 0;
  size_t resumeOffset = 0;
};

/** OTA boot state reported by the ESP-IDF rollback API. */
enum class RollbackState : uint8_t {
  ReadError,
  Undefined,
  New,
  PendingVerify,
  Valid,
  Invalid,
  Aborted,
};

/** Convert esp_ota_get_state_partition() output; false means the read failed. */
RollbackState rollbackStateFromIdf(bool readSucceeded, uint32_t stateValue);

/** How esp_ota_get_state_partition() answered for the running app. */
enum class SlotRead : uint8_t {
  Ok,
  /** ESP_ERR_NOT_SUPPORTED: the running app is not in an OTA slot, a factory image. */
  NotOta,
  /**
   * ESP_ERR_NOT_FOUND: no otadata partition, or no CRC-valid record for the
   * running slot. Blank otadata is not this case on these partition tables:
   * with no factory app the bootloader writes a VALID record for ota_0 on the
   * first boot (bootloader_utility.c set_actual_ota_seq()).
   */
  NoRecord,
  /** Any other error, or no running partition at all. */
  Failed,
};

/**
 * Rollback state of the running app from a slot read.
 *
 * The bootloader writes PENDING_VERIFY only into a CRC-valid otadata record of
 * an OTA slot, so a factory image and a slot without a record can never be
 * pending. Both read as Undefined, which the evaluator treats as settled.
 */
RollbackState rollbackStateFromSlotRead(SlotRead read, uint32_t stateValue);

/** Side effect requested after evaluating a pending image. */
enum class BootAction : uint8_t {
  NoAction,
  WaitForHealth,
  MarkValid,
  MarkInvalidRollbackAndReboot,
};

/** First failed gate in the rollback health contract. */
enum class BootFailure : uint8_t {
  None,
  NotPending,
  StateRead,
  UnexpectedState,
  Nvs,
  Platform,
  Ble,
  Control,
  ServiceLoop,
  Heap,
  Soak,
};

/**
 * Hardware-independent observations needed before confirming an OTA image.
 *
 * The firmware caller supplies these observations from its existing init and
 * task seams. Keeping the policy value-only makes the rollback decision
 * deterministic in host tests and prevents a premature mark-valid call from
 * being hidden in app_main().
 */
struct BootHealth {
  /**
   * Minimum uptime before a pending image may be marked valid.
   *
   * A valid image is never rolled back again, so it must first live through
   * the boot work that runs after app_main(): on the one measured StickS3 boot
   * WiFi associated at 4.6 s, took its lease at 5.7 s, MQTT connected at 6.8 s
   * and the UI settled at 12.8 s (docs/boot-timing.md). 20 s leaves margin
   * for a slow association and the first MQTT retry gap is 10 s
   * (MQTT::RETRY_INITIAL_MS), so a first attempt that fails still runs again
   * inside the window. A panic in that work resets the pending image and the
   * bootloader rolls it back.
   */
  static constexpr uint32_t MIN_UPTIME_MS = 20000;

  /**
   * Time since boot at which a pending image still failing a gate is rolled
   * back. Runtime integration derives validationDeadlineReached from it with
   * deadlineReached(), rather than choosing a timer at each call site. It
   * leaves a healthy board 40 s after the soak to pass every gate.
   */
  static constexpr uint32_t VALIDATION_WINDOW_MS = 60000;
  static constexpr uint32_t MIN_SERVICE_TICKS = 100;
  static_assert(MIN_UPTIME_MS < VALIDATION_WINDOW_MS,
                "a healthy image needs a window after the soak to pass every gate");

  /**
   * How stale the last observed control-task heartbeat may be at the health
   * decision. Control::task() bumps its heartbeat once per pass and its idle
   * wait is 250 ms, so a running loop refreshes this many times inside the
   * window. A pass that blocks by design (a Camera::connect attempt, bounded by
   * Control::TIMEOUT_DEFAULT_MS) is reported separately as
   * Control::connectInProgress() and is not read as a stall; the reconnect backoff
   * sleep bumps the heartbeat per slice for the same reason.
   */
  static constexpr uint32_t CONTROL_PROGRESS_MAX_AGE_MS = 2000;

  static constexpr bool controlProgressRecent(uint32_t nowMs, uint32_t lastProgressMs) {
    return static_cast<uint32_t>(nowMs - lastProgressMs) <= CONTROL_PROGRESS_MAX_AGE_MS;
  }

  static constexpr bool deadlineReached(uint32_t elapsedMs) {
    return elapsedMs >= VALIDATION_WINDOW_MS;
  }

  RollbackState rollbackState = RollbackState::ReadError;
  bool nvsReady = false;
  bool platformReady = false;
  bool bleReady = false;
  /**
   * The control task made progress recently, or is inside one bounded connect
   * attempt that blocks its pass by design.
   */
  bool controlReady = false;
  uint32_t serviceTicks = 0;
  size_t freeHeap = 0;
  size_t heapFloor = 0;
  size_t largestBlock = 0;
  size_t largestBlockFloor = 0;
  bool uptimeSoaked = false;
  bool validationDeadlineReached = false;
};

struct BootDecision {
  BootAction action = BootAction::NoAction;
  BootFailure failure = BootFailure::None;
};

/** Evaluate the rollback health contract without performing hardware actions. */
BootDecision evaluateBootHealth(const BootHealth &health);

/** Stable diagnostic label for logging the decision before any reboot action. */
const char *bootFailureName(BootFailure failure);

/**
 * Drives evaluateBootHealth() through one boot: state in, action out.
 *
 * The caller reads the running slot once, counts every UI or headless service
 * loop pass and polls with fresh probes. poll() fills the rollback state, the
 * pass count, the soak and the deadline itself, so a call site cannot pass a
 * stale value. Every decision other than WaitForHealth settles the monitor, so
 * MarkValid or MarkInvalidRollbackAndReboot is returned at most once and a
 * settled monitor only returns NoAction. The caller performs the side effect
 * it is handed and nothing else.
 */
class BootMonitor {
 public:
  explicit BootMonitor(RollbackState state = RollbackState::Undefined) : m_State(state) {}

  /** Count one completed service loop pass. */
  void countServiceTick(void);

  /** Evaluate fresh probes at elapsedMs since boot. */
  BootDecision poll(BootHealth probes, uint32_t elapsedMs);

  bool settled(void) const { return m_Settled; }

 private:
  RollbackState m_State;
  uint32_t m_ServiceTicks = 0;
  bool m_Settled = false;
};

/**
 * Transport-independent OTA lifecycle controller.
 *
 * The caller starts an update with begin() and calls step() from its own task
 * until busy() is false. The engine has no task, delay, mutex, or network
 * dependency, which keeps the lifecycle directly host-testable.
 */
class Engine {
 public:
  static constexpr size_t MAX_URL_LENGTH = 256;

  explicit Engine(Transport &transport);

  /** Start a new update, optionally from a transport checkpoint. */
  bool begin(const char *url, size_t resumeOffset = 0);

  /** Advance one lifecycle stage or one transport download poll. */
  bool step();

  /** Cancel a running update and leave it resumable at its last checkpoint. */
  void abort();

  bool busy() const;
  const Snapshot &snapshot() const;
  Error lastError() const;

 private:
  bool fail(Error error);
  void updateProgress(size_t bytesDownloaded, size_t totalBytes);

  Transport &m_Transport;
  Snapshot m_Snapshot;
  Error m_LastError = Error::None;
  char m_Url[MAX_URL_LENGTH] = {};
};

const char *stateName(State state);
const char *errorName(Error error);

}  // namespace OTA
}  // namespace Furble

#endif
