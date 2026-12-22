#ifndef FURBLE_CONTROL_H
#define FURBLE_CONTROL_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <Camera.h>

#include "FurbleReconnectBackoff.h"

#if defined(FURBLE_SIM) && !defined(FURBLE_SIM_NO_SCHED_MUTEX)
// FURBLE_SIM only, and a type alias only: the simulator substitutes a
// condition variable that reports its wait to the scheduler. Target::getCommand()
// waits here for a producer on another task, and a host wait the scheduler
// cannot see would keep that producer from getting the turn (issue 289).
// Firmware, the host tests and FURBLE_SIM_NO_SCHED_MUTEX all compile
// std::condition_variable, so the shipping path is unchanged.
#include "clock.h"
#endif

namespace Furble {

#if defined(FURBLE_SIM) && !defined(FURBLE_SIM_NO_SCHED_MUTEX)
using target_queue_condition_t = Sim::SchedulerConditionVariable;
#else
using target_queue_condition_t = std::condition_variable;
#endif

class Control {
 public:
  typedef enum {
    CMD_SHUTTER_PRESS,
    CMD_SHUTTER_RELEASE,
    CMD_FOCUS_PRESS,
    CMD_FOCUS_RELEASE,
    CMD_GPS_UPDATE,
    CMD_CONNECT,
    CMD_DISCONNECT,
    CMD_ERROR
  } cmd_t;

  typedef enum {
    /** No connections, waiting. */
    STATE_IDLE,
    /** Initiate connections. */
    STATE_CONNECT,
    /** Connections in progress. */
    STATE_CONNECTING,
    /** Initial connection attempt failed. */
    STATE_CONNECT_FAILED,
    /** All connections active. */
    STATE_ACTIVE,
    /** Disconnecting. */
    STATE_DISCONNECTING,
  } state_t;

  class Target {
    friend class Control;

   public:
    Target(std::shared_ptr<Camera> camera);
    ~Target();

    std::shared_ptr<Camera> getCamera(void) const;
    cmd_t getCommand(void);

    /**
     * Send one command to this target's queue without blocking.
     *
     * Caller must hold Control::m_Mutex. Every producer of this queue does, and
     * that lock, not the queue, is what makes the disconnect rule and the
     * pending check atomic: the CMD_DISCONNECT drain and the m_DisconnectPending
     * check sit in the same critical section as every other producer's check
     * and send, and no producer can take a slot this side just freed. A caller
     * that posts here without the lock voids both guarantees.
     *
     * Both this side and the target task's getCommand() also take
     * m_QueueMutex, so a dequeue cannot land between makeRoomForRelease()'s
     * non-blocking drain and its re-sends. That is what keeps the waiting
     * commands in their original order.
     *
     * Every request is bounded by the queue and refused when it is full. A
     * shutter or focus release is not: it displaces the oldest waiting GPS
     * update, or failing that the oldest waiting request, and goes to the tail, because the press
     * it ends has already been delivered and no vendor driver times that hold out, so losing the
     * release leaves the shutter held (plan 374). A queued release is displaced only when the queue
     * holds nothing but releases, and then only one that a later release of the same kind repeats,
     * because a focus release and a shutter release are not interchangeable (plan 546). Eight
     * releases of two kinds always repeat one, so a full queue never refuses a release.
     */
    BaseType_t sendCommand(cmd_t cmd);

    /**
     * Record the GPS fix the target task hands to the camera.
     *
     * Caller must hold Control::m_Mutex: Control::updateGPS() walks m_Targets and
     * calls this in the same critical section, which is what keeps the target
     * alive across the call. That is a lifetime contract, not reader
     * synchronization: the target task reads both fields with no lock in the
     * CMD_GPS_UPDATE case (FurbleControl.cpp:347-349), so that read stays the
     * handoff race recorded in plan 327. Pure member assignment, so it must
     * never grow a radio call, a heap allocation or a delay.
     */
    void updateGPS(const Camera::gps_t &gps, const Camera::timesync_t &timesync);

    void task(void);

    /** True when no queued camera command is pending or executing. */
    bool idle(void) const;

   protected:
    std::atomic<bool> m_Stopped {false};

   private:
    static constexpr UBaseType_t m_QueueLength = 8;

    /** sendCommand()'s full-queue path for a release. Caller holds m_Mutex and m_QueueMutex. */
    BaseType_t makeRoomForRelease(cmd_t cmd);

    QueueHandle_t m_Queue = NULL;
    // Serializes the producer-side queue drain/re-send with the target task's
    // dequeue. Without it a command the target takes halfway through a
    // rearrangement is re-sent behind the items that were behind it, reversing
    // their execution order. Lock order: Control::m_Mutex, then this.
    std::mutex m_QueueMutex;
    // Wakes the target task's getCommand() when a producer has queued an item.
    // Guarded by m_QueueMutex; one flag covers every item posted before the
    // task takes it, and the consumer receives under the lock.
    target_queue_condition_t m_QueueWake;
    bool m_QueueQueued = false;
    std::atomic<uint32_t> m_InFlight {0};
    // Set when CMD_DISCONNECT is queued and read by every other producer. Once
    // the teardown is on the queue nothing may follow it: the target task exits
    // on that command, it is the one the queue must never lose or delay, and a
    // later release would otherwise be able to take its slot (sendCommand).
    //
    // It is only ever stored true, with no reset on a failed teardown or on a
    // reconnect, and that is safe because the flag is terminal for the Target it
    // is set on. Both call sites that post a teardown drop the Target from
    // m_Targets in the same critical section: disconnect() moves every target to
    // m_ZombieTargets and clears the vector, and retireCancelledTargetsLocked()
    // moves the target into m_ZombieTargets and erases it. m_Targets is the only
    // route sendCommand has, so no later producer can reach the flagged Target,
    // and addActive() builds a fresh one next session. Anything that lets a
    // Target outlive its teardown while staying in m_Targets would refuse every
    // command forever while allConnectedLocked() still reports the camera up.
    std::atomic<bool> m_DisconnectPending {false};
    // Owns a strong reference so the Camera outlives a CameraList::load() that
    // drops the list's reference while this target is still connecting or active.
    std::shared_ptr<Furble::Camera> m_Camera;
    Camera::gps_t m_GPS;
    Camera::timesync_t m_Timesync;
    float m_RssiAverage = 0.0f;
    bool m_HasRssi = false;
  };

  static Control &getInstance();

  Control(Control const &) = delete;
  Control(Control &&) = delete;
  Control &operator=(Control const &) = delete;
  Control &operator=(Control &&) = delete;

  const uint32_t TIMEOUT_DEFAULT_MS = (30 * 1000);
  const uint32_t TIMEOUT_INFINITE_MS = (5 * 1000);
  // Granularity of the interruptible reconnect wait. Short enough that a
  // disconnect request cancels the wait promptly. The wait length itself comes
  // from ReconnectBackoff::delayMs().
  const uint32_t BACKOFF_SLICE_MS = 100;
  // Deep-sleep resume gives the camera and radio time to settle before its one
  // bounded retry. Ordinary bounded connects pass zero and retry immediately.
  static constexpr uint32_t RESUME_RETRY_GAP_MS = (3 * 1000);
  // Bound the wait for the queued shutter release to reach the camera before
  // a timed power off. A camera that does not acknowledge stays awake.
  static constexpr uint32_t RESUME_RELEASE_WAIT_MS = (2 * 1000);
  static constexpr uint32_t DISCONNECT_TIMEOUT_MS = (1 * 1000);
  // Interactive disconnect safety cap. The interactive path waits for the
  // teardown to actually complete instead of force-completing, so this is only
  // a backstop against a genuinely stuck NimBLE teardown, never the normal
  // exit. Sized to the connect timeout so an aborting connect always unwinds
  // first.
  static constexpr uint32_t DISCONNECT_WAIT_MAX_MS = (30 * 1000);
  // Wait slice for the interactive teardown wait. Short enough to feed the
  // M5PM1 watchdog well inside its window while holding no mutex across it.
  static constexpr uint32_t DISCONNECT_WAIT_SLICE_MS = 20;
  // Drain bound for the non-blocking interactive disconnect. A live peer clears
  // isConnected() (via onDisconnect self-deleting the client) in well under this,
  // so the drained target reaps as soon as the link is really down. A gone peer
  // whose ble_gap_terminate stalls never fires onDisconnect, so after this bound
  // the control task reclaims the orphaned client itself, releasing the connect
  // gate in a couple of seconds instead of the 30 s backstop. Kept comfortably
  // above a live peer's teardown so a healthy disconnect always reaps on the
  // real link-down, never on this reclaim.
  static constexpr uint32_t DISCONNECT_DRAIN_RECLAIM_MS = (2 * 1000);

  /**
   * FreeRTOS control task function.
   */
  void task(void);

  /**
   * Send control command to active connections.
   */
  BaseType_t sendCommand(cmd_t cmd);

  struct command_delivery_t {
    bool any;
    /** Every target in the session, including a disconnected one. */
    bool all;
    /** Every currently connected target; a disconnected target is skipped. */
    bool connected_all;
    uint32_t session;
    /** Addresses of the targets that accepted the command. */
    std::vector<uint64_t> accepted;
  };

  /**
   * Send a camera command and report partial per-target queue delivery.
   *
   * When only is non-null, the command is sent only to the targets whose
   * address is listed. This lets a held-command release retry address the
   * cameras that still owe a release instead of broadcasting to survivors that
   * already accepted it.
   */
  command_delivery_t sendCameraCommand(cmd_t cmd,
                                       uint32_t expectedSession = UINT32_MAX,
                                       const std::vector<uint64_t> *only = nullptr);

  /** Generation of the active target set. Changes when the whole session ends. */
  uint32_t getSessionGeneration(void) const;

  /**
   * Wait until every target queue is empty and no camera command is executing.
   *
   * Bounded and lock-free across the wait: the mutex is only held while the
   * target vector is inspected. Used before a timed power off so a queued
   * shutter release reaches the camera first.
   */
  bool waitForCameraCommands(uint32_t timeout_ms);

  /**
   * Update GPS and timesync values.
   *
   * Runs on the task that drives the 1 Hz GPS service, the UI loop: the LVGL
   * gps_service_timer in display builds and vUITask() in headless ones, both
   * from app_main's task. Never on GPS::task(), which only publishes the fix.
   * Holds m_Mutex for the walk and the per-target store only, never across a
   * radio call or a delay; the command that wakes the control task is posted
   * with the lock released.
   */
  BaseType_t updateGPS(const Camera::gps_t &gps, const Camera::timesync_t &timesync);

  /**
   * Are all active cameras still connected?
   *
   * Safe from any task that does not already hold m_Mutex: it takes the lock
   * and delegates to allConnectedLocked(). A caller already inside m_Mutex must
   * call allConnectedLocked() instead, because m_Mutex is a plain std::mutex,
   * so re-entering here self-deadlocks. False when there are no active cameras.
   * An empty session is not vacuously connected: returning true for one
   * published STATE_ACTIVE for a session containing nothing, so the UI
   * signalled CONNECTED while sendCommand() iterated an empty target list and
   * the shutter did nothing.
   */
  bool allConnected(void);

  /**
   * Get a snapshot of the active targets.
   *
   * Copied under the mutex so callers never iterate the live vector while
   * disconnect() clears it. The pointers stay owned by Control.
   */
  std::vector<Control::Target *> getTargets(void);

  /** Snapshot connected target state for non-UI services. */
  typedef struct {
    std::string id;
    std::string name;
    Camera::Type type;
    bool connected;
    uint8_t progress;
    int16_t rssi;
  } target_status_t;

  std::vector<target_status_t> getTargetStatus(void);

  /**
   * Intersection of the capabilities of every active target.
   *
   * This is what the UI may offer for the current session: a control is
   * available only when every connected camera can honour it. Idle with no
   * targets reports every capability true so the UI is unchanged outside a
   * session.
   */
  Camera::Capability getActiveCapability(void);

  /** Send a command to one connected target. */
  BaseType_t sendTargetCommand(const std::string &id, cmd_t cmd);

  /** Return the stable MQTT identifier for a saved camera. */
  static std::string getCameraID(const Camera &camera);

  /**
   * Get strong references to the active target cameras.
   *
   * UI callbacks can run while the control task drains a disconnect and
   * destroys Target objects. Returning the cameras themselves keeps the
   * pairing prompt owner alive without exposing raw Target pointers across
   * that task boundary.
   */
  std::vector<std::shared_ptr<Camera>> getTargetCameras(void) const;

  /**
   * Connect to all active cameras.
   *
   * Requests, rather than performs, the re-arm of every target camera's connect
   * cancel token. The request is consumed at the top of the next connect cycle
   * on the control task, which is the only place no attempt can be in flight.
   * Clearing the token here would clear it out from under an attempt that a
   * capped teardown drained but did not stop.
   */
  /**
   * Connect to all active cameras.
   *
   * @param[in] boundedRetryGapMs Optional gap before the one bounded retry.
   *                              Resume uses this; ordinary connects pass zero.
   */
  void connectAll(bool infiniteReconnect, uint32_t boundedRetryGapMs = 0);

  /**
   * Disconnect all connected cameras.
   *
   * The interactive path (forRestart == false) waits until the teardown has
   * actually completed before clearing targets and returning to STATE_IDLE, so
   * a later connect never races NimBLE state that is still being freed. Only
   * the restart caller passes forRestart == true, which force-completes on the
   * timeout: esp_restart() runs immediately after and kills the in-flight
   * teardown, so the force-complete race cannot happen there.
   *
   * @param[in] timeout_ms Cap on the wait, honoured by both paths. The
   *                        interactive path used to ignore this and always
   *                        waited DISCONNECT_WAIT_MAX_MS, which is this
   *                        parameter's default, so every caller is unchanged.
   * @param[in] forRestart Caller will esp_restart() immediately, so a timeout
   *                       may force-complete the teardown.
   * @return true if all disconnect work completed before the timeout.
   */
  bool disconnect(uint32_t timeout_ms = DISCONNECT_WAIT_MAX_MS, bool forRestart = false);

  /**
   * Add specified camera to active target list.
   *
   * A camera whose address is already a target is ignored. Otherwise the
   * admit hook runs first, under the Control lock, with every internal byte
   * the new target allocates, and only then is the target built.
   */
  void addActive(std::shared_ptr<Camera> camera);

  /** Called by addActive() before it allocates a target. */
  typedef void (*admit_hook_t)(size_t bytes);

  /**
   * Register the admission hook. Boot code registers MemoryPressure::admit();
   * the host Control harnesses register none. It runs under the Control
   * lock, so it must not call Control or block. One hook; a later call
   * replaces it.
   */
  static void setAdmitHook(admit_hook_t hook);

  /**
   * Get current camera connection attempt.
   *
   * Returns a strong reference so the caller can safely read the camera even if
   * CameraList::load() drops the list's reference mid-connect.
   *
   * @return Camera being connected otherwise nullptr.
   */
  std::shared_ptr<Camera> getConnectingCamera(void) const;

  /**
   * Counter of connecting-camera changes.
   *
   * getConnectingCamera() takes m_Mutex, which the 20 Hz connect timer on the
   * LVGL task must not do on every tick. This is a lock-free change token:
   * read it, and take the snapshot only when it differs from the one held.
   */
  uint32_t getConnectingCameraGeneration(void) const;

  /** Retrieve current control state. */
  state_t getState(void) const;

#if defined(FURBLE_CONSOLE) || defined(FURBLE_SIM)
  /**
   * Full control state machine snapshot for the debug console.
   *
   * Best-effort read of the internals a developer cannot otherwise observe:
   * the state, target and zombie counts, the reconnect and abort flags, the
   * light sleep lock, and the adaptive transmit power tracker. Debug builds
   * only, never called on any hot path.
   */
  struct debug_state_t {
    state_t state;
    size_t targetCount;
    size_t connectedCount;
    size_t zombieCount;
    bool connectInProgress;
    bool connectAbort;
    bool sleepLockHeld;
    bool infiniteReconnect;
    bool reconnectBackoff;
    uint32_t reconnectAttempt;
    bool adaptiveActive;
    int userPowerLevel;
    int adaptivePowerLevel;
    uint8_t rssiStrongSamples;
    uint8_t rssiWeakSamples;
    std::string connectingCamera;
    // Empty for every ordinary failure. Non-empty only when the cycle stopped
    // for a reason retrying cannot fix, so the bench can assert the re-pair
    // outcome over the console instead of reading logs.
    std::string connectFailReason;
  };

  /** Capture the control state snapshot under m_Mutex. */
  debug_state_t getDebugState(void) const;

#if defined(FURBLE_SIM)
  /** Queue-timeout idle ticks, for the power scenarios. */
  uint32_t getIdleTicks(void) const { return m_SimIdleTicks.load(); }
#endif
#endif  // FURBLE_CONSOLE || FURBLE_SIM

  /**
   * Why the last connect cycle ended in STATE_CONNECT_FAILED.
   *
   * Empty unless the failure has an explanation worth putting in front of the
   * user. Today the only such failure is a camera that no longer holds our
   * pairing: retrying is futile, so the cycle stops and the UI shows this text
   * instead of the reconnect spinner. Cleared when a new connect cycle starts.
   *
   * Returns a copy taken under m_Mutex so the caller never reads a string the
   * control task is rewriting.
   */
  std::string getConnectFailReason(void) const;

  /** Cached target state and filtered RSSI for one camera. */
  bool getTargetState(const Camera *camera, int8_t &rssi) const;

  /** Retrieve the number of active camera targets. */
  size_t getTargetCount(void) const;

  /** Retrieve the number of connected camera targets. */
  size_t getConnectedTargetCount(void) const;

  /**
   * Name of the first target whose link is currently down.
   *
   * Returns an empty string when every target is connected. Used by the
   * reconnect indicators to name the dropped camera when exactly one of a
   * multi-connect session is down, so the user sees which camera is
   * reconnecting rather than only a count.
   */
  std::string getDisconnectedName(void) const;

  /** Set the maximum transmit power and reset the adaptive level. */
  void setPower(esp_power_level_t power);

  /** The saved transmit power setting as a camera library level. */
  static TxPower savedTxPower(void);

  /**
   * Passes the control task has started through its loop.
   *
   * The OTA boot health check reads it to prove that the task is still
   * draining its queue after boot, not only that it was created. It is bumped
   * once per pass and once per reconnect-backoff slice, because that bounded
   * sleep runs inside one pass.
   */
  uint32_t heartbeat(void) const { return m_Heartbeat.load(std::memory_order_relaxed); }

  /**
   * True while a connect cycle runs a Camera::connect() attempt on the control
   * task.
   *
   * The attempt blocks the control pass for its bounded timeout by design, so
   * the OTA boot health check reads this to tell that block from a wedged loop.
   * It is false again as soon as the attempt returns, before the reconnect
   * backoff wait.
   */
  bool connectInProgress(void) const { return m_ConnectInProgress.load(std::memory_order_acquire); }

  /**
   * Install the WiFi station probe the adaptive power policy reads.
   *
   * The adaptive policy floors its step-down while the station is connected:
   * BLE and WiFi share one 2.4 GHz front end, so a step that is comfortable on
   * an idle channel buys a retry once WiFi is transmitting. Control must not
   * depend on the WiFi service (the control host suite compiles Control against
   * shims, and the probe is the only thing it needs), so the WiFi service
   * installs this at init. Until it does, the probe answers "not connected" and
   * the policy keeps its default floor. A null probe uninstalls it.
   */
  static void setWifiConnectedProbe(bool (*probe)(void));

  /**
   * Enable or disable adaptive connection parameters on active cameras.
   *
   * Returns at once. The fan-out enters NimBLE per camera and can block on the
   * HCI transport for seconds, while the UI toggle that calls this runs on the
   * LVGL task, so the request is published and applied by the control task.
   */
  void setConnSaver(bool enabled);

#if defined(FURBLE_HOST_CONTROL_TEST)
  /**
   * Run one adaptive power sample from the calling thread (host tests only).
   *
   * The production caller is the control task's tick, once every
   * `RSSI_SAMPLE_INTERVAL_MS`. A host test shrinks that cadence through
   * `FURBLE_HOST_RSSI_SAMPLE_INTERVAL_MS` and then drives the samples it wants,
   * so the policy is exercised without a wall-clock wait per step.
   */
  void sampleAdaptivePowerForTest(void) { sampleAdaptivePower(); }

  /**
   * Reset the singleton to a fresh-boot state (host tests only).
   *
   * Simulates the RAM side of a device restart so one test process can run a
   * pre-reboot session and a post-reboot session against the same Control.
   * Drops the command queue, quiesces the per-target teardown tasks through
   * the production disconnect path (a host thread cannot be killed mid-flight
   * the way a reboot kills a FreeRTOS task), holds the machine in
   * STATE_DISCONNECTING while it reaps the drain through the production
   * reapZombieTargets() predicate, then wipes every session flag a reboot
   * clears and publishes a fresh STATE_IDLE last. The control task itself
   * keeps running, exactly as it is recreated at boot. Never compiled into
   * firmware: only host test targets define FURBLE_HOST_CONTROL_TEST.
   */
  void resetForTest(void);
#endif

#if defined(FURBLE_SIM)
  /**
   * Simulate a mid-session BLE link drop on the active target (test only).
   *
   * Marks the connected camera as disconnected and leaves STATE_ACTIVE, exactly
   * as the control task does on device when the supervision timeout fires.
   * Reconnect mode re-enters connecting, otherwise the link goes idle. Lets the
   * host harness drive the post-active path (task #54 / F3).
   *
   * With index < 0 every active link drops. With index >= 0 only that target's
   * link drops, so a multi-connect session can lose one camera while the rest
   * stay connected and the trigger stays live.
   */
  void simDropActiveLink(int index = -1);
#endif

 private:
  Control() {};

  /** Iterate over cameras and attempt connection. */
  state_t connectAll(void);

  /** Check whether all disconnect work has completed. */
  bool disconnectComplete(void);

  /** Publish the camera whose connect attempt is in flight, under m_Mutex. */
  void setConnectCamera(std::shared_ptr<Camera> camera);

  /**
   * Have all per-target teardown tasks stopped and any in-flight connect
   * unwound?
   *
   * True once every target task has left Camera::disconnect() (m_Stopped) and no
   * connect is in progress. Unlike disconnectComplete() this does not wait for
   * the link to actually drop (isConnected() clearing), which for a dead peer is
   * the ~30 s stall. It is the barrier the non-blocking interactive disconnect
   * waits on so no task is still dereferencing the link when it returns; the
   * link-down and client-free are then finished off the UI task by the drain.
   */
  bool targetTasksStopped(void);

  /**
   * Destroy quarantined targets whose task has finished.
   *
   * Control task, plus the host-only resetForTest() reset path under
   * FURBLE_HOST_CONTROL_TEST, which reaps through this predicate rather than
   * freeing quarantined targets itself. Takes m_Mutex, so callers must not hold
   * it. A target force-completed while its task was still tearing down the
   * camera is held in m_ZombieTargets, not freed, because that task still
   * writes m_Stopped through its own object. Once m_Stopped has flipped the
   * task no longer touches the object, so it is safe to destroy and ~Target()
   * skips its radio call. No radio calls, no delays.
   */
  void reapZombieTargets(void);

  // Caller holds m_Mutex. Reuse the drain set for deliberately declined peers.
  bool retireCancelledTargetsLocked(void);

  /**
   * The target walk behind allConnected(), for callers already holding m_Mutex.
   *
   * addActive() reallocates m_Targets and disconnect() empties it from other
   * tasks, so this walk has to run under the lock that owns the vector.
   */
  bool allConnectedLocked(void);

  /**
   * Is a prior teardown still draining?
   *
   * Control task, plus the host-only resetForTest() reset path under
   * FURBLE_HOST_CONTROL_TEST, which polls it while draining. Takes m_Mutex, so
   * callers must not hold it. True while any force-completed target is still
   * quarantined in m_ZombieTargets. connectAll() must not start a new
   * connection while this holds: a fresh NimBLE client allocated here would
   * race the client that a zombie's teardown task is still releasing, the
   * connect-side use-after-free.
   */
  bool teardownDraining(void);

  /**
   * Move to a new state and update the light sleep lock to match.
   *
   * Every state change goes through here, that is what keeps the lock balanced.
   */
  void setState(state_t state);

  /**
   * Sample connection RSSI and adjust the shared transmit power.
   *
   * Control task only. Takes m_Mutex internally in short sections. NVS reads,
   * per-camera RSSI reads and radio calls all run with the mutex released.
   */
  void sampleAdaptivePower(void);

  /**
   * Reset adaptive power tracking state. No NVS or radio calls.
   *
   * Caller must hold m_Mutex.
   */
  void resetAdaptiveState(void);

  /**
   * Request one shared connection transmit power level from the radio.
   *
   * Blocking radio call. Caller must not hold m_Mutex.
   */
  void applyPower(esp_power_level_t power);

  /**
   * Apply a queued setConnSaver() request to every live target.
   *
   * Blocking radio call. Caller must not hold m_Mutex.
   */
  void applyPendingConnSaver(void);

  static constexpr UBaseType_t m_QueueLength = 32;
  static constexpr const char *POWER_LOCK_OWNER = "control";

  QueueHandle_t m_Queue = NULL;
  mutable std::mutex m_Mutex;
  std::vector<std::unique_ptr<Control::Target>> m_Targets;
  uint32_t m_SessionGeneration = 0;

  // Targets whose teardown is still draining: either force-completed while their
  // task was still tearing down the camera (restart path), or handed off by the
  // non-blocking interactive disconnect so the wait runs here instead of on the
  // UI task. Held, not freed, until the task sets m_Stopped and the link is
  // really down. Reaped by reapZombieTargets(), on the control task and on the
  // host-only reset path. Guarded by m_Mutex.
  std::vector<std::unique_ptr<Control::Target>> m_ZombieTargets;

  // Backstop deadline (absolute tick) for the drain set. A drained target is
  // normally freed once its link is really down (isConnected() false, client
  // freed), which keeps a reconnect from racing the client free. If a teardown
  // is genuinely stuck the deadline force-frees the stopped target so a later
  // connect never wedges behind it. Guarded by m_Mutex.
  TickType_t m_ZombieDeadline = 0;

  std::atomic<bool> m_InfiniteReconnect {false};
  std::atomic<bool> m_ReconnectBackoff {false};
  std::atomic<uint32_t> m_ReconnectAttempt {0};
  std::atomic<bool> m_ReconnectHintLogged {false};
  // Consecutive failed connect cycles, used only by the non-infinite retry
  // budget in connectAll(). A member rather than a function-local static so a
  // reboot clears it with the rest of the session state.
  uint32_t m_ConnectFailCount = 0;
  // User-facing explanation for a STATE_CONNECT_FAILED that retrying cannot
  // fix. Empty for every ordinary failure. Guarded by m_Mutex.
  std::string m_ConnectFailReason;
  std::atomic<uint32_t> m_BoundedRetryGapMs {0};
  std::atomic<bool> m_ConnectAbort {false};
  std::atomic<bool> m_ConnectInProgress {false};
  // A user connect cycle has asked for the cancel tokens to be re-armed. Set by
  // connectAll(bool) off the control task, consumed and cleared by connectAll()
  // on the control task at the top of the cycle, which is the only point where
  // no attempt can be in flight, and cleared by disconnect() so a request whose
  // CMD_CONNECT was dropped cannot go stale across a teardown. The automatic
  // reconnect never sets it, so a cancel landing mid-reconnect survives.
  // Guarded by m_Mutex at every access, unlike the separately synchronized
  // session flags above.
  bool m_ClearConnectCancel = false;
  std::atomic<state_t> m_State {STATE_IDLE};

  // setConnSaver() publishes the requested value and raises the pending flag;
  // the control task applies it to every target in applyPendingConnSaver().
  // Atomics because the request comes from the UI task, and a plain bool pair
  // would be the same unlocked cross-task write the rest of this class avoids.
  std::atomic<bool> m_ConnSaverWanted {false};
  std::atomic<bool> m_ConnSaverPending {false};
  std::atomic<uint32_t> m_Heartbeat {0};

#if defined(FURBLE_SIM)
  std::atomic<uint32_t> m_SimIdleTicks {0};
#endif

  // setState() runs from the control task and from the UI task
  std::mutex m_StateMutex;
  std::atomic<bool> m_SleepLockHeld {false};

  // Camera connects are serialised, the following tracks the last attempt.
  // Holds a strong reference so an in-flight connect keeps its Camera alive even
  // if CameraList::load() drops the list's reference.
  //
  // Guarded by m_Mutex. It is written by the control task and read by the UI
  // task, so every access takes the mutex and publication goes through
  // setConnectCamera().
  std::shared_ptr<Camera> m_ConnectCamera;
  // Bumped under m_Mutex on every m_ConnectCamera write, read without it.
  std::atomic<uint32_t> m_ConnectCameraGeneration {0};

  /** Publish a new connecting camera. Caller holds m_Mutex. */
  void setConnectCameraLocked(std::shared_ptr<Camera> camera);

  // User transmit power cap, loaded from TX_POWER at first getInstance()
  esp_power_level_t m_Power = ESP_PWR_LVL_P3;

  // Adaptive power state, guarded by m_Mutex
  uint32_t m_LastRssiSample = 0;
  uint8_t m_RssiStrongSamples = 0;
  uint8_t m_RssiWeakSamples = 0;
  bool m_AdaptiveActive = false;
  esp_power_level_t m_AdaptivePower = ESP_PWR_LVL_P3;
};

};  // namespace Furble

extern "C" {
void control_task(void *param);
}

struct FurbleCtx {
  Furble::Control *control;
  bool cancelled;
};

#endif
