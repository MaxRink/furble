#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <utility>

#include "Device.h"

#include <cstdio>
#include "FurbleControl.h"
#if defined(FURBLE_SIM)
#include "ble_sim.h"
#include "power_profiler.h"
#endif
#include "FurbleMemoryPressure.h"
#include "FurblePlatform.h"
#include "FurblePower.h"
#include "FurbleSettings.h"
#include "FurbleTaskMemory.h"
#include "FurbleTestSync.h"
#include "FurbleTimezone.h"
#include "protocol/UtcTime.h"

namespace Furble {

namespace {

#if defined(FURBLE_HOST_RSSI_SAMPLE_INTERVAL_MS)
// Host tests shrink only the cadence so a three-sample policy step is not
// fifteen seconds of wall clock. Every policy number below is unchanged.
constexpr uint32_t RSSI_SAMPLE_INTERVAL_MS = FURBLE_HOST_RSSI_SAMPLE_INTERVAL_MS;
#else
constexpr uint32_t RSSI_SAMPLE_INTERVAL_MS = 5000;
#endif
constexpr float RSSI_FILTER_ALPHA = 0.25f;
constexpr int8_t RSSI_STEP_DOWN_DBM = -60;
constexpr int8_t RSSI_STEP_UP_DBM = -80;
constexpr uint8_t RSSI_STEP_DOWN_SAMPLES = 3;
constexpr uint8_t RSSI_STEP_UP_SAMPLES = 2;

constexpr std::array<esp_power_level_t, 3> POWER_LEVELS = {
    ESP_PWR_LVL_P3,
    ESP_PWR_LVL_P6,
    ESP_PWR_LVL_P9,
};

// The WiFi station probe, installed by the WiFi service at init. Null until it
// does, which reads as "no station" and leaves the adaptive floor where it was.
std::atomic<bool (*)(void)> g_WifiConnectedProbe {nullptr};

bool wifiConnected(void) {
  const auto probe = g_WifiConnectedProbe.load(std::memory_order_acquire);
  return (probe != nullptr) && probe();
}

int powerIndex(esp_power_level_t power) {
  for (size_t i = 0; i < POWER_LEVELS.size(); i++) {
    if (POWER_LEVELS[i] == power) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

/** Map an ESP-IDF transmit power level to the camera library level. */
TxPower txPower(esp_power_level_t power) {
  switch (power) {
    case ESP_PWR_LVL_P6:
      return TxPower::P6;
    case ESP_PWR_LVL_P9:
      return TxPower::P9;
    default:
      return TxPower::P3;
  }
}

const char *stateName(Control::state_t state) {
  switch (state) {
    case Control::STATE_IDLE:
      return "idle";
    case Control::STATE_CONNECT:
      return "connect";
    case Control::STATE_CONNECTING:
      return "connecting";
    case Control::STATE_CONNECT_FAILED:
      return "connect_failed";
    case Control::STATE_ACTIVE:
      return "active";
    case Control::STATE_DISCONNECTING:
      return "disconnecting";
  }
  return "unknown";
}

/**
 * True for the two commands that end a press the camera is already acting on.
 *
 * These are the camera commands a full target queue must not discard: the
 * press before them has already been delivered, and the camera holds whatever
 * that press asserted until the matching release arrives. No vendor driver
 * times the hold out (plan 374), so a dropped release is the shutter held.
 */
bool isReleaseCommand(Control::cmd_t cmd) {
  return (cmd == Control::CMD_SHUTTER_RELEASE) || (cmd == Control::CMD_FOCUS_RELEASE);
}

std::atomic<Control::admit_hook_t> s_AdmitHook {nullptr};

}  // namespace

Control::Target::Target(std::shared_ptr<Camera> camera) : m_Camera(std::move(camera)) {
  m_Queue = xQueueCreate(m_QueueLength, sizeof(cmd_t));
}

Control::Target::~Target() {
  vQueueDelete(m_Queue);
  m_Queue = NULL;
  if (!m_Stopped.load(std::memory_order_acquire)) {
    m_Camera->disconnect();
  }
  // Drop this target's strong reference. The Camera is freed here only if no
  // other reference (the list, an in-flight connect) still holds it.
  m_Camera = nullptr;
}

std::shared_ptr<Camera> Control::Target::getCamera(void) const {
  return m_Camera;
}

BaseType_t Control::Target::sendCommand(cmd_t cmd) {
  // Excludes the target task's dequeue for the whole check/send sequence, so a
  // rearrangement below cannot interleave with it and lose the queue order.
  const std::lock_guard<std::mutex> queueLock(m_QueueMutex);
  if (cmd == CMD_DISCONNECT) {
    // Refuse every other command from here on, before this side drains. The
    // drain then leaves exactly one item, the disconnect, because no producer
    // can race another command past this flag, and the release rule below can
    // therefore never evict the one command the queue must not lose.
    m_DisconnectPending.store(true, std::memory_order_release);
    // CMD_DISCONNECT must never be dropped. Losing it strands the target task in
    // its command loop and hangs disconnect(). The transient commands still in
    // the queue (shutter, focus, GPS) are moot once we are tearing down, so
    // clear the queue and place the disconnect at the front for immediate
    // delivery. Reset guarantees space, so this never blocks the caller and
    // never fails on a full queue.
    // Drain with non-blocking receives. A queue-length snapshot followed by
    // xQueueReset can include a command the target dequeued in between, which
    // would subtract that still-executing command's reservation and break the
    // idle() contract. A successful receive proves this side removed the item,
    // so exactly one reservation is retired per removed command.
    cmd_t dropped = CMD_ERROR;
    while (xQueueReceive(m_Queue, &dropped, 0) == pdTRUE) {
      m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    m_InFlight.fetch_add(1, std::memory_order_acq_rel);
    const BaseType_t sent = xQueueSendToFront(m_Queue, &cmd, 0);
    if (sent != pdTRUE) {
      m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    } else {
      m_QueueQueued = true;
      m_QueueWake.notify_one();
    }
    return sent;
  }

  if (m_DisconnectPending.load(std::memory_order_acquire)) {
    // The teardown is already queued and the target task exits on it, so this
    // command would never run. Refuse it before the reservation instead of
    // queueing work that only the destructor would ever remove.
    ESP_LOGD(LOG_TAG, "Dropped command %d: target is disconnecting.", static_cast<int>(cmd));
    return pdFALSE;
  }

  // Reserve the count before the command can be received. Incrementing after
  // xQueueSend lets a fast target finish and decrement first, which can make
  // the counter zero while the command is still executing.
  m_InFlight.fetch_add(1, std::memory_order_acq_rel);
  BaseType_t ret = xQueueSend(m_Queue, &cmd, 0);
  if ((ret != pdTRUE) && isReleaseCommand(cmd)) {
    ret = makeRoomForRelease(cmd);
  }
  if (ret != pdTRUE) {
    m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    ESP_LOGE(LOG_TAG, "Failed to send command to target.");
  } else {
    // sendCommand holds m_QueueMutex and the caller holds Control::m_Mutex.
    m_QueueQueued = true;
    m_QueueWake.notify_one();
  }
  return ret;
}

BaseType_t Control::Target::makeRoomForRelease(cmd_t cmd) {
  // Called from sendCommand() with m_QueueMutex held, so the target task cannot
  // take an item between the drain below and the re-sends.
  // A release must not be the command a full queue discards. The press it ends
  // has already been delivered, the camera is holding it, and nothing in the
  // firmware or in a vendor driver lets go on its own (plan 374), so a dropped
  // release leaves the shutter held until the user presses and releases again.
  //
  // Take the whole queue out, drop one command and put the rest back in order.
  // Every producer of this queue holds Control::m_Mutex (the contract on
  // sendCommand in include/FurbleControl.h), so no producer can take a freed
  // slot meanwhile, and the target task only ever removes items, so the re-sends
  // cannot fail. A receive proves this side removed the item, so exactly one
  // reservation retires per command dropped, the rule the CMD_DISCONNECT drain
  // uses.
  std::array<cmd_t, m_QueueLength> queued {};
  UBaseType_t count = 0;
  while ((count < m_QueueLength) && (xQueueReceive(m_Queue, &queued[count], 0) == pdTRUE)) {
    count++;
    if (count == 1) {
      // The moment a consumer outside m_QueueMutex could steal an item that is
      // about to be re-sent behind it. control-release-durability uses it.
      FURBLE_TEST_SYNC_POINT("release_queue_first_removed");
    }
  }

  // The victim is a request, never a release. The oldest GPS update goes first:
  // it only re-sends the stored fix, so a newer fix loses nothing, and the next
  // one comes a second later. Only then the oldest other request, a press: the
  // shot it would have fired is lost and the release behind it answers the
  // camera with an up it ignores.
  //
  // A queued release is not disposable, because the two kinds are not
  // interchangeable: on Lumix, Sony, Canon EOS Smart, Nikon Remote, Ricoh and
  // DJI a focus release does not let go of the shutter, nor a shutter release of
  // a held half press (plans 374 and 546). Only when the queue holds nothing but
  // releases does one go, and then only a release that a later release of the
  // same kind repeats, so the camera ends the drain in the same state. Eight
  // releases of two kinds always repeat one.
  UBaseType_t victim = count;
  if (count == m_QueueLength) {
    for (UBaseType_t i = 0; (i < count) && (victim == count); i++) {
      if (queued[i] == CMD_GPS_UPDATE) {
        victim = i;
      }
    }
    for (UBaseType_t i = 0; (i < count) && (victim == count); i++) {
      if (!isReleaseCommand(queued[i])) {
        victim = i;
      }
    }
    for (UBaseType_t i = 0; (i < count) && (victim == count); i++) {
      for (UBaseType_t j = i + 1; j < count; j++) {
        if (queued[j] == queued[i]) {
          victim = i;
          break;
        }
      }
    }
  }

  for (UBaseType_t i = 0; i < count; i++) {
    if (i == victim) {
      m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    } else if (xQueueSend(m_Queue, &queued[i], 0) != pdTRUE) {
      // Unreachable with the slots free. Keep the count exact if it happens.
      m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
  }
  // The release goes to the tail. The requests in front of it may be presses
  // that assert the button again, so a release put ahead of them would leave
  // the camera held when the drain ends. With a full queue and no victim the
  // send is refused, which the selection above makes unreachable; a queue the
  // target task drained in the meantime has the room without a victim.
  const BaseType_t sent = xQueueSend(m_Queue, &cmd, 0);
  if (sent == pdTRUE) {
    // Caller holds m_QueueMutex, so the task cannot dequeue until the
    // rearranged queue is complete; one wake covers the whole batch.
    m_QueueQueued = true;
    m_QueueWake.notify_one();
  }
  return sent;
}

Control::cmd_t Control::Target::getCommand(void) {
  cmd_t cmd = CMD_ERROR;
  std::unique_lock<std::mutex> queueLock(m_QueueMutex);
  if (xQueueReceive(m_Queue, &cmd, 0) == pdTRUE) {
    // The fast path consumed an item, so the wake flag is stale too. Clearing
    // it here keeps a drained burst from making the next wait return at once.
    m_QueueQueued = false;
    return cmd;
  }
  // Wait on the condition variable rather than a blocking xQueueReceive: the
  // producer needs m_QueueMutex to post a command or to finish a full-queue
  // rearrangement, and holding the mutex across a blocking receive would stall
  // it (deadlock for the drain). wait_for releases the mutex while parked and
  // the 250 ms timeout is the idle tick that drives the saver and RSSI sampler.
  if (!m_QueueWake.wait_for(queueLock, std::chrono::milliseconds(250),
                            [this] { return m_QueueQueued; })) {
    return CMD_ERROR;
  }
  m_QueueQueued = false;
  if (xQueueReceive(m_Queue, &cmd, 0) == pdTRUE) {
    return cmd;
  }
  return CMD_ERROR;
}

void Control::Target::updateGPS(const Camera::gps_t &gps, const Camera::timesync_t &timesync) {
  m_GPS = gps;
  m_Timesync = timesync;
}

void Control::Target::task(void) {
  const char *name = m_Camera->getName().c_str();

  while (true) {
    cmd_t cmd = this->getCommand();
#if defined(FURBLE_SIM)
    // Observability only. The simulator counts the commands that actually
    // reach a camera task, which is where a shutter press stops being a UI
    // event and becomes radio traffic. No policy is changed here.
    Sim::noteCameraCommand(static_cast<int>(cmd));
#endif
    switch (cmd) {
      case CMD_SHUTTER_PRESS:
        m_Camera->noteConnActivity(true);
        // Request the fast profile but do not wait for it. A central-initiated
        // update applies a few connection events after the request, so this
        // press still goes out at the current (possibly idle) interval. The
        // fast profile serves the follow-up commands.
        m_Camera->setConnProfile(Camera::ConnProfile::FAST);
        ESP_LOGI(LOG_TAG, "shutterPress(%s)", name);
        m_Camera->shutterPress();
        break;
      case CMD_SHUTTER_RELEASE:
        m_Camera->noteConnActivity(false);
        ESP_LOGI(LOG_TAG, "shutterRelease(%s)", name);
        m_Camera->shutterRelease();
        break;
      case CMD_FOCUS_PRESS:
        m_Camera->noteConnActivity(true);
        // Same fire-and-forget fast request as CMD_SHUTTER_PRESS.
        m_Camera->setConnProfile(Camera::ConnProfile::FAST);
        ESP_LOGI(LOG_TAG, "focusPress(%s)", name);
        m_Camera->focusPress();
        break;
      case CMD_FOCUS_RELEASE:
        m_Camera->noteConnActivity(false);
        ESP_LOGI(LOG_TAG, "focusRelease(%s)", name);
        m_Camera->focusRelease();
        break;
      case CMD_GPS_UPDATE:
        ESP_LOGI(LOG_TAG, "updateGeoData(%s)", name);
        m_Camera->updateGeoData(m_GPS, m_Timesync);
        break;
      case CMD_DISCONNECT:
        m_Camera->setActive(false);
        m_Camera->disconnect();
        m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
        goto task_exit;
      case CMD_ERROR:
        // Not an error: getCommand() returns CMD_ERROR when the 250 ms queue
        // wait times out. Reuse that tick as the idle profile timer and the
        // connection statistics sampler (both are internally rate limited).
        m_Camera->maybeSetIdle();
        m_Camera->updateConnStats();
        break;
      default:
        ESP_LOGE(LOG_TAG, "Invalid control command %d.", cmd);
    }
    if (cmd != CMD_ERROR) {
      m_InFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
#if defined(FURBLE_TEST_SYNC)
    if (cmd != CMD_ERROR && cmd != CMD_DISCONNECT) {
      FURBLE_TEST_SYNC_POINT("target_command_complete");
    }
#endif
  }
task_exit:
  m_Stopped.store(true, std::memory_order_release);
  vTaskDelete(NULL);
}

Control &Control::getInstance(void) {
  static Control instance;
  if (instance.m_Queue == NULL) {
    instance.m_Queue = xQueueCreate(m_QueueLength, sizeof(cmd_t));
    if (instance.m_Queue == NULL) {
      ESP_LOGE(LOG_TAG, "Failed to create control queue.");
      abort();
    }

    // First call runs after Settings::init() in app_main. Load the user
    // transmit power cap so boot matches Device::init() instead of pinning
    // the compile-time default.
    instance.m_Power = Settings::load<esp_power_level_t>(Settings::TX_POWER);
    instance.m_AdaptivePower = instance.m_Power;
  }

  return instance;
}

Control::state_t Control::connectAll(void) {
  uint32_t timeout = m_InfiniteReconnect.load(std::memory_order_acquire) ? TIMEOUT_INFINITE_MS
                                                                         : TIMEOUT_DEFAULT_MS;
  const uint32_t boundedRetryGapMs = m_BoundedRetryGapMs.load(std::memory_order_acquire);
  std::vector<std::shared_ptr<Camera>> cameras;
  std::vector<std::shared_ptr<Camera>> all;

  const bool connSaver = Settings::connSaverEffective();
  bool cancelledSession = false;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);

    cancelledSession = retireCancelledTargetsLocked();

    // Re-arm the cancel tokens the user's connect cycle asked for. See
    // connectAll(bool): doing it here means no attempt can be in flight, because
    // an in-flight attempt runs inside this function on this task.
    if (m_ClearConnectCancel) {
      m_ClearConnectCancel = false;
      // A user connect cycle starts a fresh retry budget. Reset it here, on
      // the control task, rather than in connectAll(bool) where it races a
      // failed attempt that is still in flight on this task.
      m_ConnectFailCount = 0;
      for (const auto &target : m_Targets) {
        target->getCamera()->clearConnectCancel();
      }
    }

    // Snapshot cameras so the mutex is not held during connection attempts. The
    // snapshot holds strong references, so a camera stays alive through the
    // unlocked connect even if disconnect() clears its target meanwhile.
    for (const auto &target : m_Targets) {
      auto camera = target->getCamera();
      if (camera->pairingCancelled()) {
        continue;
      }
      all.push_back(camera);
      if (!camera->isConnected()) {
        cameras.push_back(camera);
      }
    }

    // An empty selection must not pass the vacuous allConnected() check below
    // and publish ACTIVE without connecting a camera.
    if (all.empty()) {
      return (m_ConnectAbort.load(std::memory_order_acquire)
              || m_State.load(std::memory_order_acquire) == STATE_DISCONNECTING)
                 ? STATE_DISCONNECTING
                 : STATE_IDLE;
    }
    m_ConnectInProgress.store(true, std::memory_order_release);
  }

  if (all.empty()) {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ConnectInProgress.store(false, std::memory_order_release);
    if (m_ConnectAbort.load(std::memory_order_acquire)
        || m_State.load(std::memory_order_acquire) == STATE_DISCONNECTING) {
      return STATE_DISCONNECTING;
    }
    if (cancelledSession || retireCancelledTargetsLocked()) {
      // Every remaining target declined pairing. This is a deliberate terminal
      // outcome for this session, not a failed connect that should open an
      // error box or consume another retry.
      m_ReconnectAttempt.store(0, std::memory_order_release);
      m_ConnectFailCount = 0;
      return STATE_IDLE;
    }
    ESP_LOGW(LOG_TAG, "Connect requested with no cameras in the session.");
    return STATE_CONNECT_FAILED;
  }

  ESP_LOGD(LOG_TAG,
           "connectAll: %u target(s), %u to connect, reconnect attempt %lu, timeout %lu ms",
           static_cast<unsigned>(all.size()), static_cast<unsigned>(cameras.size()),
           static_cast<unsigned long>(m_ReconnectAttempt.load(std::memory_order_acquire)),
           static_cast<unsigned long>(timeout));

  // Apply the setting outside the mutex. On an already connected camera this
  // enters NimBLE and can block on the HCI transport.
  for (const auto &camera : all) {
    camera->setConnSaverEnabled(connSaver);
  }

  // Set when a camera reports that it no longer holds our pairing. Retrying is
  // futile, so the cycle ends with a prompt instead of another backoff sleep.
  std::string repairReason;

  for (const auto &camera : cameras) {
    if (m_ConnectAbort.load(std::memory_order_acquire)) {
      break;
    }

    setConnectCamera(camera);
    const bool connected = camera->connect(txPower(m_Power), timeout);
    // Clear on both outcomes. The failure branch used to leave the field set,
    // so it no longer named an attempt in flight, and disconnect() and
    // getConnectingCamera() were handed a stale pointer.
    setConnectCamera(nullptr);
    if (!connected) {
      if (camera->pairingCancelled()) {
        // A user decline/expiry is terminal for this target, not a transport
        // failure. Do not count it toward retry/backoff or manufacture an
        // unrelated connect-error dialog.
        continue;
      }
      m_ConnectFailCount++;
      if (camera->needsRepair()) {
        // "<camera>: <instruction>" exactly, and kept short on purpose. This
        // string is the body of a message box that has to fit an 80x160 panel,
        // and the camera name in front of it grows to model plus serial. The
        // console prints the same string, so it has to stand on its own there
        // too. UI::showConnectError() splits it on that first ": " to give the
        // name a line of its own, so the separator is a contract rather than
        // formatting; tests/host/fujifilm_repair_needed_test.cpp pins the whole
        // string. getDisplayName() supplies the stand-in for a camera that
        // advertised no name, so the box can never open with a blank first line.
        repairReason = camera->getDisplayName() + ": put it in pairing mode, then connect.";
      }
      break;
    }
  }

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ConnectInProgress.store(false, std::memory_order_release);

    if (m_ConnectAbort.load(std::memory_order_acquire)
        || m_State.load(std::memory_order_acquire) == STATE_DISCONNECTING) {
      m_ConnectCamera = nullptr;  // caller holds m_Mutex
      // Report the abort, never the state that happened to be published when it
      // was read. disconnect() arms m_ConnectAbort one statement before it
      // publishes STATE_DISCONNECTING, so a read landing in that window still
      // sees STATE_CONNECTING. Returning it made the control task stamp
      // STATE_CONNECTING back over the STATE_IDLE disconnect() ends with, and
      // STATE_CONNECTING is as terminal for the control task as
      // STATE_DISCONNECTING is: the machine ignored every later command until
      // reboot. The task already drops STATE_DISCONNECTING for exactly this
      // reason, so name the one state that means disconnect owns this.
      return STATE_DISCONNECTING;
    }

    if (retireCancelledTargetsLocked()) {
      return STATE_IDLE;
    }
    if (allConnectedLocked()) {
      m_ConnectFailCount = 0;
      m_ReconnectAttempt.store(0, std::memory_order_release);
      m_ReconnectHintLogged.store(false, std::memory_order_release);
      return STATE_ACTIVE;
    }
  }

  if (!repairReason.empty()) {
    // The camera side dropped the bond and is not in pairing mode, so the
    // stale-bond recovery already deleted the local bond. No amount of
    // retrying re-creates a pairing the user has to authorise on the camera,
    // and the 2026-09-02 X100VI bench run showed exactly that loop running
    // forever. End the cycle and let the UI say what to do.
    ESP_LOGE(LOG_TAG, "%s", repairReason.c_str());
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ConnectFailReason = repairReason;
    return STATE_CONNECT_FAILED;
  }

  if (m_InfiniteReconnect.load(std::memory_order_acquire) || (m_ConnectFailCount < 2)) {
    uint32_t delay;
    if (m_InfiniteReconnect.load(std::memory_order_acquire)) {
      delay = ReconnectBackoff::delayMs(m_ReconnectAttempt.load(std::memory_order_acquire),
                                        m_ReconnectBackoff.load(std::memory_order_acquire));

      if ((m_ReconnectAttempt.load(std::memory_order_acquire) == 0)
          && !m_ReconnectHintLogged.load(std::memory_order_acquire)) {
        ESP_LOGW(LOG_TAG,
                 "Reconnect failed; camera may still hold the previous session. Retrying in "
                 "%lu ms.",
                 delay);
        m_ReconnectHintLogged.store(true, std::memory_order_release);
      }

      ESP_LOGI(LOG_TAG, "Reconnect retry %lu, waiting %lu ms.",
               m_ReconnectAttempt.load(std::memory_order_acquire) + 1, delay);
      m_ReconnectAttempt.fetch_add(1, std::memory_order_acq_rel);
    } else {
      // Bounded connect retry. Resume supplies a settle gap; ordinary bounded
      // connects supply zero and retain their immediate retry behavior. The
      // failure budget remains two total attempts: one initial attempt and one
      // retry while m_ConnectFailCount is below two.
      delay = boundedRetryGapMs;
      ESP_LOGI(LOG_TAG, "Connect retry %lu of 1, waiting %lu ms.", m_ConnectFailCount, delay);
    }

    // Sleep in short slices so disconnect can interrupt the retry wait. The
    // heartbeat moves per slice: this bounded wait runs inside one control pass,
    // and the OTA boot health check must read it as progress, not as a stall.
    uint32_t remaining = delay;
    while (remaining > 0 && !m_ConnectAbort.load(std::memory_order_acquire)
           && m_State.load(std::memory_order_acquire) != STATE_DISCONNECTING) {
      const uint32_t slice = remaining < BACKOFF_SLICE_MS ? remaining : BACKOFF_SLICE_MS;
      vTaskDelay(pdMS_TO_TICKS(slice));
      remaining -= slice;
      m_Heartbeat.fetch_add(1, std::memory_order_relaxed);
    }

    // Same rule as the abort path above: an aborted pass reports the abort, not
    // whatever m_State read at the moment the retry wait was interrupted.
    return (m_ConnectAbort.load(std::memory_order_acquire)
            || m_State.load(std::memory_order_acquire) == STATE_DISCONNECTING)
               ? STATE_DISCONNECTING
               : STATE_CONNECT;
  }

  return STATE_CONNECT_FAILED;
}

void Control::task(void) {
  while (true) {
    m_Heartbeat.fetch_add(1, std::memory_order_relaxed);
    // Free any target that was force-completed on a disconnect timeout and whose
    // teardown task has since finished. Runs every 50 ms tick regardless of
    // state, so quarantined objects never linger and are never freed while their
    // task can still touch them.
    reapZombieTargets();

    // Apply a connection-saver change published by another task. Runs every
    // tick regardless of state, before any state work, so a toggle issued while
    // the machine is connecting is not queued behind the attempt.
    applyPendingConnSaver();

    bool retired = false;
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      retired = retireCancelledTargetsLocked() && m_State != STATE_DISCONNECTING;
    }
    if (retired) {
      // setState() reads the connected-target count under m_Mutex, so it must
      // not run with that lock already held.
      setState(STATE_IDLE);
    }

    cmd_t cmd;
    // Commands arrive through the queue and wake this receive immediately. The
    // timeout is the idle housekeeping tick: zombie reaping and the state
    // machine. 250 ms cuts idle wakeups fivefold with no command latency.
    BaseType_t ret = xQueueReceive(m_Queue, &cmd, pdMS_TO_TICKS(250));
    if (ret != pdTRUE) {
#if defined(FURBLE_SIM)
      m_SimIdleTicks.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    switch (m_State.load(std::memory_order_acquire)) {
      case STATE_IDLE:
        if (ret == pdTRUE) {
          if (cmd == CMD_CONNECT) {
            FURBLE_TEST_SYNC_POINT("idle_connect_dequeued");
            setState(STATE_CONNECT);
            continue;
          }
        }
        break;

      case STATE_CONNECT:
        // Do not start a new connection while a prior teardown is still
        // draining. A fresh NimBLE client allocated in connectAll() would race
        // the client a quarantined target's teardown task is still releasing,
        // the connect-side use-after-free. Stay in STATE_CONNECT and retry on
        // the next tick; reapZombieTargets() above clears the drain once each
        // teardown task has stopped.
        if (teardownDraining()) {
          break;
        }
        setState(STATE_CONNECTING);
        {
          const state_t next = connectAll();
          FURBLE_TEST_SYNC_POINT("connectall_returned");
          // An aborted connect returns STATE_DISCONNECTING, meaning disconnect()
          // owns the state. Never republish it from here: disconnect() can move
          // the machine to IDLE between connectAll() deciding and this store,
          // and a state the control task does not act on is terminal for it, so
          // stamping one back would wedge the state machine until reboot.
          if (next != STATE_DISCONNECTING) {
            setState(next);
          }
        }
        break;

      case STATE_CONNECTING:
      case STATE_CONNECT_FAILED:
        break;

      case STATE_ACTIVE:
      {
        // The liveness check and the command fan-out below are the two unlocked
        // walks of m_Targets this task used to do. Taking the lock here is what
        // makes the check and the walks agree with addActive() and with a
        // disconnect() arriving on the UI or companion task.
        bool connected;
        {
          const std::lock_guard<std::mutex> lock(m_Mutex);
          connected = allConnectedLocked();
        }
        if (!connected) {
          {
            const std::lock_guard<std::mutex> lock(m_Mutex);
            resetAdaptiveState();
          }
          setState(STATE_CONNECT);
          continue;
        }

        sampleAdaptivePower();

        if ((ret == pdTRUE) && (cmd != CMD_ERROR)) {
          // Held across the fan-out only: Target::sendCommand() is a
          // non-blocking queue post, so no radio call and no wait runs here.
          const std::lock_guard<std::mutex> lock(m_Mutex);
          for (const auto &target : m_Targets) {
            switch (cmd) {
              case CMD_SHUTTER_PRESS:
              case CMD_SHUTTER_RELEASE:
              case CMD_FOCUS_PRESS:
              case CMD_FOCUS_RELEASE:
              case CMD_GPS_UPDATE:
                target->sendCommand(cmd);
                break;
              default:
                ESP_LOGE(LOG_TAG, "Invalid control command %d.", cmd);
                break;
            }
          }
        }
        break;
      }

      case STATE_DISCONNECTING:
        break;
    }
  }
}

BaseType_t Control::sendCommand(cmd_t cmd) {
  // Camera-action commands (shutter and focus) are routed straight to the
  // per-target queues here, gated on each target's live link, instead of being
  // buffered on the control queue. This closes the reconnect replay bug: a press
  // issued while a target is not active must be dropped for that target, never
  // parked on the control queue and flushed when the link returns. On device the
  // reconnect runs synchronously on the control task, so anything left on the
  // control queue during a drop is dispatched the moment the link is back, which
  // is exactly the buffered replay the user saw.
  //
  // Delivery is per-target, not global: a camera still connected in a
  // multi-connect session keeps firing even while another target is mid-reconnect
  // (that survivor's own task drains its queue independently), and the dropped
  // target's press is discarded rather than replayed once it reconnects.
  switch (cmd) {
    case CMD_SHUTTER_PRESS:
    case CMD_SHUTTER_RELEASE:
    case CMD_FOCUS_PRESS:
    case CMD_FOCUS_RELEASE:
      return sendCameraCommand(cmd).any ? pdTRUE : pdFALSE;
    default:
      break;
  }

  return xQueueSend(m_Queue, &cmd, 0);
}

Control::command_delivery_t Control::sendCameraCommand(cmd_t cmd,
                                                       uint32_t expectedSession,
                                                       const std::vector<uint64_t> *only) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  command_delivery_t delivery = {false, true, true, m_SessionGeneration, {}};
  if ((cmd != CMD_SHUTTER_PRESS) && (cmd != CMD_SHUTTER_RELEASE) && (cmd != CMD_FOCUS_PRESS)
      && (cmd != CMD_FOCUS_RELEASE)) {
    delivery.all = false;
    delivery.connected_all = false;
    return delivery;
  }
  if ((expectedSession != UINT32_MAX) && (expectedSession != m_SessionGeneration)) {
    delivery.all = false;
    delivery.connected_all = false;
    return delivery;
  }
  bool sawConnected = false;
  for (const auto &target : m_Targets) {
    const uint64_t address = static_cast<uint64_t>(target->getCamera()->getAddress());
    if (only != nullptr && std::find(only->begin(), only->end(), address) == only->end()) {
      continue;
    }
    if (target->getCamera()->isConnected()) {
      sawConnected = true;
      const bool queued = target->sendCommand(cmd) == pdTRUE;
      delivery.any = queued || delivery.any;
      delivery.all = queued && delivery.all;
      delivery.connected_all = queued && delivery.connected_all;
      if (queued) {
        delivery.accepted.push_back(address);
      }
    } else {
      // A disconnected target cannot receive the command. It keeps delivery.all
      // false, but must not hold the connected-target verdict false forever, or
      // a held-command retry keeps broadcasting the release to every surviving
      // target that already accepted it.
      delivery.all = false;
      ESP_LOGD(LOG_TAG, "Dropped camera command %d for '%s': link not active.",
               static_cast<int>(cmd), target->getCamera()->getName().c_str());
    }
  }
  if (!delivery.any || !sawConnected) {
    delivery.all = false;
    delivery.connected_all = false;
  }
  return delivery;
}

uint32_t Control::getSessionGeneration(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_SessionGeneration;
}

BaseType_t Control::updateGPS(const Camera::gps_t &gps, const Camera::timesync_t &timesync) {
  // The GPS task and the aid cache keep UTC. Convert once here so every camera
  // receives the same civil time and zone while the wall clock stays UTC.
  Camera::timesync_t local = timesync;
  const uint32_t utcSeconds = UtcTime::epochSeconds(
      timesync.year, timesync.month, timesync.day, timesync.hour, timesync.minute, timesync.second);
  Timezone::local_t civil = {};
  if ((utcSeconds != 0)
      && Timezone::toLocal(static_cast<uint64_t>(utcSeconds) * 1000000ULL, civil)) {
    local.local = {civil.year,   civil.month,  civil.day,           civil.hour,
                   civil.minute, civil.second, timesync.centisecond};
    local.tz_offset_minutes = civil.offset_minutes;
    local.tz_standard_offset_minutes = civil.standard_offset_minutes;
    local.tz_dst_offset_minutes = civil.dst_offset_minutes;
    local.dst = civil.dst;
  } else {
    // An invalid date has no local view. Keep the old UTC fields so a vendor
    // packet is still well-formed enough to be rejected by the camera.
    local.local = {timesync.year,   timesync.month,  timesync.day,        timesync.hour,
                   timesync.minute, timesync.second, timesync.centisecond};
    local.tz_offset_minutes = 0;
    local.tz_standard_offset_minutes = 0;
    local.tz_dst_offset_minutes = 0;
    local.dst = false;
  }

  // Fan the fix out under m_Mutex. This runs on the task that drives the 1 Hz
  // GPS service, the UI loop, never on GPS::task(): the LVGL gps_service_timer
  // in display builds and vUITask() in headless ones both run from app_main's
  // task. Meanwhile addActive() reallocates m_Targets and disconnect() empties
  // it from the UI, companion and control tasks. Walking the live vector here
  // read its storage while it was being replaced, so a fix landing on a connect
  // or a teardown could follow a freed buffer.
  //
  // The whole walk stays inside one critical section because owning the lock is
  // also what keeps each Target alive: m_Targets owns the targets, so a snapshot
  // taken without the lock would let a retire free one between the copy and the
  // call. Target::updateGPS() is two struct assignments with no radio call, no
  // heap allocation and no delay, which is why it may run here; FurbleControl.h
  // records that contract, and it must not grow one.
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto &target : m_Targets) {
      target->updateGPS(gps, local);
    }
  }

  // Posted outside the lock, so the control queue's own lock is never taken
  // under m_Mutex. m_Mutex already nests outside a target queue's lock
  // (disconnect() posts under it); keeping this pair one-way is what leaves the
  // control task free to do work on receive.
  cmd_t cmd = CMD_GPS_UPDATE;
  return xQueueSend(m_Queue, &cmd, 0);
}

bool Control::allConnected(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return allConnectedLocked();
}

bool Control::allConnectedLocked(void) {
  // No targets is not "all connected". The vacuous truth published STATE_ACTIVE
  // for a session containing nothing: the UI signalled CONNECTED, revealed the
  // main menu and set sessionEstablished, while sendCommand() iterated an empty
  // m_Targets so shutter and focus did nothing and reported nothing. Recovery
  // was disconnect and connect again. Both connect entry points call addActive()
  // per camera and then connectAll() unconditionally, so any path that fails to
  // add a target reaches this, including a failed xTaskCreate.
  if (m_Targets.empty()) {
    // Deliberately uncovered defence in depth, and recorded as such in plan 170.
    // connectAll() returns STATE_IDLE on a normal empty cycle before this is
    // ever consulted, so the only caller that can reach it with no targets is
    // the STATE_ACTIVE liveness branch below, which needs m_Targets emptied
    // while the machine is already active. Only disconnect() empties it and it
    // publishes STATE_DISCONNECTING first, leaving a window a few instructions
    // wide that no test can hit without a sync point.
    return false;
  }

  for (const auto &target : m_Targets) {
    if (target->getCamera()->pairingCancelled()) {
      continue;
    }
    if (!target->getCamera()->isConnected()) {
      return false;
    }
  }

  return std::any_of(m_Targets.begin(), m_Targets.end(),
                     [](const auto &target) { return !target->getCamera()->pairingCancelled(); });
}

std::vector<Control::Target *> Control::getTargets(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);

  std::vector<Target *> targets;
  targets.reserve(m_Targets.size());
  for (const auto &target : m_Targets) {
    targets.push_back(target.get());
  }
  return targets;
}

std::vector<std::shared_ptr<Camera>> Control::getTargetCameras(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);

  std::vector<std::shared_ptr<Camera>> cameras;
  cameras.reserve(m_Targets.size());
  for (const auto &target : m_Targets) {
    cameras.push_back(target->getCamera());
  }
  return cameras;
}

std::vector<Control::target_status_t> Control::getTargetStatus(void) {
  std::vector<std::shared_ptr<Camera>> cameras;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    cameras.reserve(m_Targets.size());
    for (const auto &target : m_Targets) {
      cameras.push_back(target->getCamera());
    }
  }

  std::vector<target_status_t> status;
  status.reserve(cameras.size());

  for (const auto &camera : cameras) {
    status.push_back({getCameraID(*camera), camera->getName(), camera->getType(),
                      camera->isConnected(), camera->getConnectProgress(),
                      static_cast<int16_t>(camera->getRSSI())});
  }

  return status;
}

Camera::Capability Control::getActiveCapability(void) {
  std::vector<std::shared_ptr<Camera>> cameras;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    cameras.reserve(m_Targets.size());
    for (const auto &target : m_Targets) {
      cameras.push_back(target->getCamera());
    }
  }

  // No session: report every control so the idle UI is unchanged.
  if (cameras.empty()) {
    return Camera::Capability {};
  }

  Camera::Capability merged {};
  bool first = true;
  for (const auto &camera : cameras) {
    const Camera::Capability capability = camera->capabilities();
    if (first) {
      merged = capability;
      first = false;
      continue;
    }
    merged.focus = merged.focus && capability.focus;
    merged.bulb = merged.bulb && capability.bulb;
    merged.movie = merged.movie && capability.movie;
  }
  return merged;
}

BaseType_t Control::sendTargetCommand(const std::string &id, cmd_t cmd) {
  const std::lock_guard<std::mutex> lock(m_Mutex);

  for (const auto &target : m_Targets) {
    if ((getCameraID(*target->getCamera()) == id) && target->getCamera()->isConnected()) {
      return target->sendCommand(cmd);
    }
  }

  return pdFALSE;
}

std::string Control::getCameraID(const Camera &camera) {
  char id[32];
  snprintf(id, sizeof(id), "cam-%012llx-%lu",
           static_cast<unsigned long long>(static_cast<uint64_t>(camera.getAddress())),
           static_cast<unsigned long>(camera.getType()));
  return std::string(id);
}

void Control::connectAll(bool infiniteReconnect, uint32_t boundedRetryGapMs) {
  {
    // A new user connect cycle re-arms every target camera, but not here.
    //
    // This runs on the UI task and on the console task, and a camera can have an
    // attempt still in flight: a teardown that reached its cap drained the
    // target while its attempt held Camera::m_Mutex, and connectAll() works from
    // a snapshot taken before that move. Clearing the token here cleared it out
    // from under that attempt, which is what made it uncancellable for the rest
    // of its vendor timeout, with its target task blocked on the same mutex so
    // the drained target never published m_Stopped and teardownDraining() held
    // the connect gate shut.
    //
    // Request the re-arm instead and let connectAll() do it at the top of the
    // cycle. What makes that safe is where it is consumed, not who requested it:
    // Camera::connect() has exactly one caller, connectAll() on the control
    // task, and the consume sits at the top of that same function, so a clear
    // cannot land inside a live attempt whatever set the request. Restricting
    // the request to user cycles is a refinement on top, so an automatic
    // reconnect does not discard a cancel that landed mid-reconnect; it is not
    // what carries the safety argument, which matters because a request can go
    // stale when its CMD_CONNECT is dropped.
    //
    // Set under m_Mutex, with the same lifetime rule as every other field the
    // control task reads: the flag is written off the control task and read and
    // cleared on it.
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ClearConnectCancel = true;
    m_ConnectFailReason.clear();
  }

  m_InfiniteReconnect.store(infiniteReconnect, std::memory_order_release);
  m_ReconnectBackoff.store(Settings::reconBackoffEffective(), std::memory_order_release);
  m_ReconnectAttempt.store(0, std::memory_order_release);
  m_BoundedRetryGapMs.store(boundedRetryGapMs, std::memory_order_release);
  m_ReconnectHintLogged.store(false, std::memory_order_release);
  m_ConnectAbort.store(false, std::memory_order_release);

  this->sendCommand(CMD_CONNECT);
}

bool Control::disconnectComplete(void) {
  std::vector<std::shared_ptr<Camera>> cameras;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto &target : m_Targets) {
      if (!target->m_Stopped.load(std::memory_order_acquire)) {
        return false;
      }
      cameras.push_back(target->getCamera());
    }
  }

  if (m_ConnectInProgress.load(std::memory_order_acquire)) {
    return false;
  }

  for (const auto &camera : cameras) {
    if (camera->isConnected()) {
      return false;
    }
  }

  return true;
}

bool Control::Target::idle(void) const {
  return (m_InFlight.load(std::memory_order_acquire) == 0)
         && ((m_Queue == NULL) || (uxQueueMessagesWaiting(m_Queue) == 0));
}

bool Control::waitForCameraCommands(uint32_t timeout_ms) {
  const TickType_t start = xTaskGetTickCount();
  const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
  while ((xTaskGetTickCount() - start) < timeout) {
    bool idle = true;
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      for (const auto &target : m_Targets) {
        if (!target->idle()) {
          idle = false;
          break;
        }
      }
    }
    if (idle) {
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return false;
}

bool Control::targetTasksStopped(void) {
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto &target : m_Targets) {
      if (!target->m_Stopped.load(std::memory_order_acquire)) {
        return false;
      }
    }
  }

  // A connect in progress runs on the control task and dereferences the same
  // Camera and its link, so it must also have unwound before we return. This is
  // disconnectComplete() minus the isConnected() check, so it settles as soon as
  // the teardown tasks finish, never waiting out a dead peer's supervision
  // timeout.
  return !m_ConnectInProgress.load(std::memory_order_acquire);
}

bool Control::disconnect(uint32_t timeout_ms, bool forRestart) {
  m_ConnectAbort.store(true, std::memory_order_release);
  FURBLE_TEST_SYNC_POINT("disconnect_abort_armed");
  setState(STATE_DISCONNECTING);
  m_ReconnectAttempt.store(0, std::memory_order_release);

  // Force cancel any active connection attempts
  ble_gap_conn_cancel();

  // Cameras whose in-flight connect has to be woken after the mutex below is
  // released. Strong references so a camera cannot be freed in between.
  std::vector<std::shared_ptr<Camera>> cancelling;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);

    // State only, no radio calls under m_Mutex.
    resetAdaptiveState();

    // Cancel the in-flight connect on every camera this session still owns,
    // then send the teardown to the live targets.
    //
    // Walking m_Targets alone is not enough. A camera can be mid-connect while
    // its target is no longer in m_Targets: a previous teardown that hit its
    // cap moved it to m_ZombieTargets, and connectAll() runs from a snapshot
    // taken before that move, so the attempt outlives the target. Its cancel
    // token then depends entirely on that earlier call, and connectAll(bool)
    // clears the token for any camera that has since been given a fresh target.
    // Cancelling the drain set and the attempt in flight makes the teardown
    // self-sufficient instead of relying on a token set by an earlier call.
    // A teardown supersedes any connect cycle that has been requested but not
    // yet started, so the re-arm request does not outlive it. Without this a
    // request whose CMD_CONNECT was dropped, dequeued while disconnecting or in
    // STATE_ACTIVE where it hits the invalid-command default, would still be
    // pending for whatever cycle consumes next.
    m_ClearConnectCancel = false;

    for (const auto &target : m_ZombieTargets) {
      const auto camera = target->getCamera();
      camera->cancelConnect();
      cancelling.push_back(camera);
    }
    if (m_ConnectCamera != nullptr) {
      m_ConnectCamera->cancelConnect();
      cancelling.push_back(m_ConnectCamera);
    }

    // send disconnect
    for (const auto &target : m_Targets) {
      // Abort any in-flight connect attempt on this camera first. The long
      // vendor waits inside Camera::connect() (Fujifilm registration, the
      // Secure saved-camera scan) poll this token and unwind within one poll,
      // releasing Camera::m_Mutex so the target task's Camera::disconnect()
      // below cannot block behind the attempt. Without it a stale-session
      // camera that holds the link up but withholds registration pinned the
      // whole teardown for the full registration timeout per attempt: the
      // target task never stopped, the drained target could never be reaped,
      // and the connect gate stayed closed, the plan 148 wedge.
      target->getCamera()->cancelConnect();
      cancelling.push_back(target->getCamera());
      target->sendCommand(CMD_DISCONNECT);
    }
  }

  // Every target of this session now holds its teardown and m_Mutex is
  // released. The point marks the edge a test needs to tell "refused because
  // the target is disconnecting" from "refused because its queue is full": the
  // teardown is on the queue and the queue is otherwise drained, so only the
  // disconnect rule can turn a later command away.
  FURBLE_TEST_SYNC_POINT("disconnect_teardown_queued");

  // Now that m_Mutex is released, wake any attempt that is blocked inside
  // NimBLE. The token above is what the vendor waits poll; this is what
  // unblocks a call that is not polling at all, such as the ~30 s
  // secureConnection() on a stale-bond reconnect. It is a radio call, so it
  // cannot run in the block above.
  for (const auto &camera : cancelling) {
    camera->abortBlockingConnect();
  }

  if (!forRestart) {
    // Interactive disconnect. Do not spin on the caller (the LVGL/UI task) for
    // the link to actually go down: a powered-off camera clears isConnected()
    // only when onDisconnect fires at the supervision timeout, seconds away or
    // never within the interactive window, which is the old ~30 s freeze.
    //
    // Wait only for the per-target teardown tasks to stop. Each target task runs
    // Camera::disconnect(), which just issues the asynchronous ble_gap_terminate
    // and returns, so it stops in a few ms even for a dead peer. This bounded
    // wait, not the isConnected() spin, is what guarantees no target task is
    // still inside Camera::disconnect() dereferencing the link when we return, so
    // a caller that tears down BLE state right after (on device the peer just
    // persists; in host tests the virtual peer is freed) never races the
    // teardown. The watchdog is fed each slice and no mutex is held across it.
    // Honour the caller's bound. This path used to ignore timeout_ms and always
    // wait DISCONNECT_WAIT_MAX_MS, which is also the parameter's default, so
    // every existing caller is unchanged; a caller that asks for a shorter cap
    // now gets one.
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    bool settled = true;
    while (!targetTasksStopped()) {
      if (xTaskGetTickCount() - start >= timeout) {
        settled = false;
        break;
      }
      Platform::getInstance().watchdogFeed();
      vTaskDelay(pdMS_TO_TICKS(DISCONNECT_WAIT_SLICE_MS));
    }

    // Breaking out here used to be silent, which is how a vendor wait that
    // ignores the cancel token stayed invisible: the teardown burned its whole
    // cap on every attempt and nothing said so. Say it, and say which targets,
    // because a count alone does not tell you whether an attempt is still in
    // flight or a teardown task is merely stalled. targetTasksStopped() is
    // "every target stopped and no connect in progress", so the break-out also
    // fires with every target stopped, which is why the line does not claim an
    // attempt is running.
    if (!settled) {
      std::string unstopped;
      size_t draining = 0;
      {
        const std::lock_guard<std::mutex> lock(m_Mutex);
        draining = m_Targets.size();
        for (const auto &target : m_Targets) {
          if (target->m_Stopped.load(std::memory_order_acquire)) {
            continue;
          }
          if (!unstopped.empty()) {
            unstopped += ", ";
          }
          unstopped += target->getCamera()->getName();
        }
      }
      ESP_LOGW(LOG_TAG, "Camera teardown did not settle within %lu ms; draining %u target(s)%s%s.",
               static_cast<unsigned long>(timeout_ms), static_cast<unsigned>(draining),
               unstopped.empty() ? "" : ", still running: ", unstopped.c_str());
    }

    // Hand the stopped targets to the drain set and return at once: getState() is
    // idle and getTargets() is empty the moment this returns. The control task's
    // reapZombieTargets() frees a drained target only once the link is really
    // down (isConnected() false, so the self-deleting NimBLE client has been
    // freed), or, for a dead peer whose terminate stalls, once it reclaims the
    // orphaned client at m_ZombieDeadline. teardownDraining() gates STATE_CONNECT
    // until then, so a follow-up connect never races a client still being freed:
    // the reconnect use-after-free guard, now off the UI task and with no freeze.
    //
    // This is deliberately a separate path from the restart force-complete below:
    // sharing one force-complete for both is the pattern that crashed hardware.
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      m_ZombieDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(DISCONNECT_DRAIN_RECLAIM_MS);
      // Move every target into the drain set (no destructor runs, so a task still
      // inside Camera::disconnect() keeps writing m_Stopped through a live
      // `this`), then clear the moved-from slots.
      for (auto &target : m_Targets) {
        m_ZombieTargets.push_back(std::move(target));
      }
      if (!m_Targets.empty()) {
        m_SessionGeneration++;
      }
      m_Targets.clear();
      m_ConnectCamera = nullptr;  // caller holds m_Mutex
    }
    setState(STATE_IDLE);
    // Wake the control task so it reaps the drain now. Its queue wait is the
    // 250 ms idle tick, and nothing else wakes it after a cancel, so without
    // this every cancel held the connect gate for up to one extra tick.
    // CMD_ERROR carries no work and is ignored in every state. A failed send
    // loses nothing: it fails only when the queue is full, and then the next
    // receive returns at once and the task reaps on that pass anyway.
    cmd_t wake = CMD_ERROR;
    (void)xQueueSend(m_Queue, &wake, 0);
    return true;
  }

  // Restart path. esp_restart() runs immediately after, killing any in-flight
  // teardown, so this may force-complete on the timeout without a later connect
  // racing the force-freed client. It stays synchronous because the caller
  // wants the teardown attempted before it resets the device.
  const TickType_t start = xTaskGetTickCount();
  const uint32_t waitMs = timeout_ms;
  const TickType_t timeout = pdMS_TO_TICKS(waitMs);
  bool completed = true;
  while (!disconnectComplete()) {
    if ((timeout == 0) || (xTaskGetTickCount() - start >= timeout)) {
      ESP_LOGW(LOG_TAG, "Camera disconnect timed out after %lu ms, forcing completion.", waitMs);
      completed = false;
      break;
    }
    Platform::getInstance().watchdogFeed();
    vTaskDelay(pdMS_TO_TICKS(DISCONNECT_WAIT_SLICE_MS));
  }

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);

    // A target with m_Stopped == false has not finished: its task dequeued the
    // undroppable CMD_DISCONNECT and is still inside Camera::disconnect(), and it
    // will write m_Stopped = true through its own `this` when it returns, so
    // freeing the object now is a use-after-free. Move those to m_ZombieTargets
    // (no destructor runs). ~Target() calls m_Camera->disconnect() only when
    // m_Stopped is false, and we never destroy such a target here, so no
    // destructor makes a radio call under m_Mutex.
    if (!completed) {
      m_ZombieDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(DISCONNECT_DRAIN_RECLAIM_MS);
      for (auto &target : m_Targets) {
        if (!target->m_Stopped.load(std::memory_order_acquire)) {
          m_ZombieTargets.push_back(std::move(target));
        }
      }
    }

    if (!m_Targets.empty()) {
      m_SessionGeneration++;
    }
    m_Targets.clear();
    m_ConnectCamera = nullptr;  // caller holds m_Mutex
  }
  setState(STATE_IDLE);
  return completed;
}

bool Control::teardownDraining(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return !m_ZombieTargets.empty();
}

bool Control::retireCancelledTargetsLocked(void) {
  bool removed = false;
  for (auto it = m_Targets.begin(); it != m_Targets.end();) {
    if (!(*it)->getCamera()->pairingCancelled()) {
      ++it;
      continue;
    }
    // The target task owns radio teardown. Moving it keeps that task and any
    // in-flight camera snapshot alive until the existing drain can reap it.
    (*it)->sendCommand(CMD_DISCONNECT);
    m_ZombieTargets.push_back(std::move(*it));
    it = m_Targets.erase(it);
    removed = true;
  }
  if (removed) {
    m_ZombieDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(DISCONNECT_DRAIN_RECLAIM_MS);
  }
  if (removed && m_Targets.empty()) {
    m_ReconnectAttempt = 0;
    m_ConnectFailCount = 0;
    // The session ended with the last cancelled target. Advance the generation
    // so a later connect cannot accept commands or releases addressed to it.
    m_SessionGeneration++;
    resetAdaptiveState();
    return true;
  }
  return false;
}

void Control::reapZombieTargets(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);

  // A drained target's task writes m_Stopped = true on exit and then only calls
  // vTaskDelete(NULL), which touches the task handle, not the Target object.
  // Once m_Stopped reads true the task can no longer touch `this`, so the object
  // is safe to free and ~Target() skips its radio call because m_Stopped is set.
  // A target still tearing down (m_Stopped false) is never freed here.
  //
  // A stopped target is held in the drain, and STATE_CONNECT stays gated by
  // teardownDraining(), until the link is really down (isConnected() false, so
  // the self-deleting NimBLE client has been freed). That is what keeps a
  // reconnect from allocating a fresh client while NimBLE is still freeing the
  // old one. A gone peer whose ble_gap_terminate stalls never fires onDisconnect,
  // so the link would never read down; past the drain bound the client is
  // reclaimed here so the gate still releases promptly.
  const bool pastDeadline = static_cast<int32_t>(xTaskGetTickCount() - m_ZombieDeadline) >= 0;
  const size_t before = m_ZombieTargets.size();
  m_ZombieTargets.erase(std::remove_if(m_ZombieTargets.begin(), m_ZombieTargets.end(),
                                       [pastDeadline](const std::unique_ptr<Target> &target) {
                                         if (!target->m_Stopped.load(std::memory_order_acquire)) {
                                           return false;
                                         }
                                         auto camera = target->getCamera();
                                         if (!camera->isConnected()) {
                                           // Link really down, client freed. Reap.
                                           return true;
                                         }
                                         if (pastDeadline) {
                                           // Gone peer: reclaim the orphaned
                                           // client (no-op if it already
                                           // self-deleted) so the gate releases
                                           // in a couple of seconds, not 30 s.
                                           // The task has stopped, so no one else
                                           // touches the client and a following
                                           // connect races no free in flight.
                                           camera->reclaimClient();
                                           return true;
                                         }
                                         return false;
                                       }),
                        m_ZombieTargets.end());
  const size_t reaped = before - m_ZombieTargets.size();
  if (reaped > 0) {
    ESP_LOGD(LOG_TAG, "Reaped %u zombie target(s), %u still draining.",
             static_cast<unsigned>(reaped), static_cast<unsigned>(m_ZombieTargets.size()));
  }
}

void Control::setAdmitHook(admit_hook_t hook) {
  s_AdmitHook.store(hook, std::memory_order_release);
}

void Control::addActive(std::shared_ptr<Camera> camera) {
  const std::lock_guard<std::mutex> lock(m_Mutex);

  // Deduplicate: never stack a second target on a camera that is already active.
  // Repeated connect requests (the console `connect <index>` path, a double tap)
  // otherwise add a duplicate Target for the same physical camera. That stacks
  // another per-target task and queue until the device runs out of memory and
  // reboots, and it would run resetConnectionState() below on a live link,
  // clearing the connected guard so connectAll() re-runs connect() and orphans
  // the still-live NimBLE client. Skip both by returning here.
  //
  // Key on the BLE address, not the Camera pointer. Every connect runs
  // CameraList::load(), which rebuilds the saved cameras as fresh shared_ptrs, so
  // the same physical camera has a different pointer on each connect and a
  // pointer compare never matches across reloads (the duplicate would slip
  // through). The address comes from the saved index entry and is stable across
  // the reload. getAddress() returns the cached m_Address member and never
  // touches m_Client, so there is no deref of a freed client. A legitimate
  // reconnect still works: disconnect() clears m_Targets, so the address is no
  // longer present and the connect is allowed. Distinct cameras in a multi-select
  // have distinct addresses and are all added.
  for (const auto &target : m_Targets) {
    if (target->getCamera()->getAddress() == camera->getAddress()) {
      const bool connected = target->getCamera()->isConnected();
      ESP_LOGW(LOG_TAG, "Camera '%s' already %s, ignoring duplicate connect.",
               camera->getName().c_str(), connected ? "active" : "connecting");
      return;
    }
  }

  // Clear any stale connected flag before this camera joins a fresh connect.
  // The camera comes from the persistent CameraList and may carry a stale-true
  // flag from a prior session whose onDisconnect never fired (camera powered
  // off, or a link that came up but failed registration). Without this,
  // connectAll() would see isConnected() true, skip the real connect, and jump
  // straight to active with no BLE work done. The dedup check above guarantees
  // the camera is not an active target here, so clearing the flag cannot race a
  // live session.
  camera->clearPairingCancelled();
  camera->resetConnectionState();

  // Admit the whole target before allocating any of it: the Target object and
  // its command queue, one heap block each, plus the task stack and TCB. Each
  // block is charged MQTTMemory::BLOCK_OVERHEAD_BYTES, which also covers the
  // queue's 84-byte control block. This runs under m_Mutex after the
  // duplicate check, so a duplicate admits nothing and two connecting tasks
  // never admit against the same heap reading.
  constexpr size_t TARGET_BYTES = sizeof(Control::Target) + (Target::m_QueueLength * sizeof(cmd_t))
                                  + (2 * MQTTMemory::BLOCK_OVERHEAD_BYTES)
                                  + MemoryPressure::CONNECT_TARGET_BYTES;
  const admit_hook_t admit = s_AdmitHook.load(std::memory_order_acquire);
  if (admit != nullptr) {
    admit(TARGET_BYTES);
  }

  auto target = std::make_unique<Control::Target>(camera);

  // Create per-target task that will self-delete on disconnect
  BaseType_t ret = xTaskCreate(
      [](void *param) {
        auto *target = static_cast<Furble::Control::Target *>(param);
        target->task();
      },
      camera->getName().c_str(), TaskMemory::CAMERA_TARGET_STACK_BYTES, target.get(), 3, NULL);
  if (ret != pdPASS) {
    ESP_LOGE(LOG_TAG, "Failed to create task for '%s'.", camera->getName().c_str());
  } else {
    m_Targets.push_back(std::move(target));
  }
}

void Control::setConnectCamera(std::shared_ptr<Camera> camera) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  setConnectCameraLocked(std::move(camera));
}

void Control::setConnectCameraLocked(std::shared_ptr<Camera> camera) {
  // Caller holds m_Mutex.
  m_ConnectCamera = std::move(camera);
  m_ConnectCameraGeneration.fetch_add(1, std::memory_order_release);
}

uint32_t Control::getConnectingCameraGeneration(void) const {
  return m_ConnectCameraGeneration.load(std::memory_order_acquire);
}

std::shared_ptr<Camera> Control::getConnectingCamera(void) const {
  // m_ConnectCamera is written by the control task and read by the UI task, so
  // every access takes m_Mutex. It used to be published unlocked from
  // connectAll() and read unlocked here while disconnect() read it under the
  // mutex, which is a data race on a shared_ptr: a torn read hands out a
  // control block that is being replaced.
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_ConnectCamera;
}

Control::state_t Control::getState(void) const {
  return m_State.load(std::memory_order_acquire);
}

#if defined(FURBLE_CONSOLE) || defined(FURBLE_SIM)
Control::debug_state_t Control::getDebugState(void) const {
  debug_state_t snapshot = {};

  // m_State and the atomic abort/progress flags are read without m_StateMutex.
  // Taking m_StateMutex here would risk a lock ordering hazard against setState();
  // the snapshot is not a claim of whole-structure coherence.
  snapshot.state = m_State.load(std::memory_order_acquire);
  snapshot.connectInProgress = m_ConnectInProgress.load(std::memory_order_acquire);
  snapshot.connectAbort = m_ConnectAbort.load(std::memory_order_acquire);
  snapshot.sleepLockHeld = m_SleepLockHeld.load(std::memory_order_acquire);
  snapshot.infiniteReconnect = m_InfiniteReconnect.load(std::memory_order_acquire);
  snapshot.reconnectBackoff = m_ReconnectBackoff.load(std::memory_order_acquire);
  snapshot.reconnectAttempt = m_ReconnectAttempt.load(std::memory_order_acquire);

  const std::lock_guard<std::mutex> lock(m_Mutex);
  snapshot.targetCount = m_Targets.size();
  snapshot.zombieCount = m_ZombieTargets.size();
  snapshot.adaptiveActive = m_AdaptiveActive;
  snapshot.userPowerLevel = static_cast<int>(m_Power);
  snapshot.adaptivePowerLevel = static_cast<int>(m_AdaptivePower);
  snapshot.rssiStrongSamples = m_RssiStrongSamples;
  snapshot.rssiWeakSamples = m_RssiWeakSamples;
  snapshot.connectFailReason = m_ConnectFailReason;

  size_t connected = 0;
  for (const auto &target : m_Targets) {
    if (target->getCamera()->isConnected()) {
      connected++;
    }
  }
  snapshot.connectedCount = connected;

  if (m_ConnectCamera != nullptr) {
    snapshot.connectingCamera = m_ConnectCamera->getName();
  }

  return snapshot;
}
#endif  // FURBLE_CONSOLE || FURBLE_SIM

std::string Control::getConnectFailReason(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_ConnectFailReason;
}

size_t Control::getTargetCount(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_Targets.size();
}

bool Control::getTargetState(const Camera *camera, int8_t &rssi) const {
  rssi = 0;
  if (camera == nullptr) {
    return false;
  }

  const std::lock_guard<std::mutex> lock(m_Mutex);
  for (const auto &target : m_Targets) {
    if (target->getCamera().get() != camera) {
      continue;
    }
    if (target->m_HasRssi) {
      rssi = static_cast<int8_t>(target->m_RssiAverage);
    }
    return true;
  }

  return false;
}

size_t Control::getConnectedTargetCount(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  size_t connected = 0;
  for (const auto &target : m_Targets) {
    if (target->getCamera()->isConnected()) {
      connected++;
    }
  }
  return connected;
}

std::string Control::getDisconnectedName(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  for (const auto &target : m_Targets) {
    if (!target->getCamera()->isConnected()) {
      return target->getCamera()->getName();
    }
  }
  return std::string();
}

void Control::setState(state_t state) {
  const std::lock_guard<std::mutex> lock(m_StateMutex);

  const state_t previous = m_State.load(std::memory_order_acquire);
  if (state == previous) {
    return;
  }

  // State transitions are the backbone of a connect/disconnect trace. Logged at
  // DEBUG so a release build compiles the line out and never spams the monitor.
  ESP_LOGD(LOG_TAG, "state %s -> %s", stateName(previous), stateName(state));

  // The setting is read once per connect, on the transition into STATE_ACTIVE.
  // Holding the lock keeps the device awake for the whole connection, which is
  // what furble did before the controller could modem sleep.
  const bool hold = (state == STATE_ACTIVE) && !Settings::sleepConnEffective();

  // getState() reads m_State without m_StateMutex. Acquire before publishing
  // the state so a reader never observes STATE_ACTIVE without the sleep lock.
  // The release stays after the store: every path to STATE_IDLE passes through
  // STATE_DISCONNECTING first, so idle is never published with the lock held.
  auto &power = Power::getInstance();
  if (hold && !m_SleepLockHeld.load(std::memory_order_acquire)) {
    power.acquire(Power::LockType::NO_LIGHT_SLEEP, POWER_LOCK_OWNER);
  }

  m_State.store(state, std::memory_order_release);

#if defined(FURBLE_SIM)
  // The power model charges a connected-radio floor while any camera link is
  // up. Multi-Connect recovery leaves one camera connected while Control is in
  // CONNECT/CONNECTING, so STATE_ACTIVE alone would drop the floor during the
  // retry.
  Sim::profilerSetRadioConnected(getConnectedTargetCount() > 0);
#endif

  if (!hold && m_SleepLockHeld.load(std::memory_order_acquire)) {
    power.release(Power::LockType::NO_LIGHT_SLEEP, POWER_LOCK_OWNER);
  }

  m_SleepLockHeld.store(hold, std::memory_order_release);
}

void Control::sampleAdaptivePower(void) {
  struct sample_t {
    Camera *camera;
    int8_t rssi;
  };

  std::vector<std::shared_ptr<Camera>> cameras;
  esp_power_level_t cap;
  bool restoreCap = false;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    const uint32_t now = xTaskGetTickCount();
    if ((now - m_LastRssiSample) < pdMS_TO_TICKS(RSSI_SAMPLE_INTERVAL_MS)) {
      return;
    }
    m_LastRssiSample = now;
  }

  // NVS read, keep it off m_Mutex.
  const bool enabled = Settings::load<Settings::TX_ADAPTIVE>();

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    cap = m_Power;
    if (!enabled) {
      if (m_AdaptiveActive) {
        restoreCap = (m_AdaptivePower != m_Power);
        resetAdaptiveState();
      }
    } else {
      m_AdaptiveActive = true;
      // Snapshot cameras so the RSSI reads below run without the mutex.
      cameras.reserve(m_Targets.size());
      for (const auto &target : m_Targets) {
        cameras.push_back(target->getCamera());
      }
    }
  }

  if (!enabled) {
    if (restoreCap) {
      applyPower(cap);
    }
    return;
  }

  // Each getRssi() is a synchronous HCI round trip, keep m_Mutex released.
  std::vector<sample_t> samples;
  samples.reserve(cameras.size());
  for (const auto &camera : cameras) {
    const int8_t rssi = camera->getRssi();
    if (rssi != 0) {
      samples.push_back({camera.get(), rssi});
    }
  }

  bool step = false;
  int nextIndex = 0;
  esp_power_level_t next = cap;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);

    bool haveRssi = false;
    float weakestRssi = 0.0f;
    for (const auto &target : m_Targets) {
      auto *camera = target->getCamera().get();
      for (const auto &sample : samples) {
        if (sample.camera != camera) {
          continue;
        }

        if (target->m_HasRssi) {
          target->m_RssiAverage += RSSI_FILTER_ALPHA * (sample.rssi - target->m_RssiAverage);
        } else {
          target->m_RssiAverage = sample.rssi;
          target->m_HasRssi = true;
        }

        if (!haveRssi || (target->m_RssiAverage < weakestRssi)) {
          weakestRssi = target->m_RssiAverage;
          haveRssi = true;
        }
        break;
      }
    }

    if (!haveRssi) {
      ESP_LOGD(LOG_TAG, "Adaptive transmit power skipped, no RSSI sample");
      return;
    }

    ESP_LOGD(LOG_TAG, "Adaptive RSSI %.1f dBm", weakestRssi);

    int capIndex = powerIndex(m_Power);
    if (capIndex < 0) {
      capIndex = 0;
    }
    int current = powerIndex(m_AdaptivePower);
    if ((current < 0) || (current > capIndex)) {
      current = capIndex;
    }

    // The policy's floor. BLE and WiFi share one 2.4 GHz front end, so while
    // the station is connected a step to the bottom of the range buys a
    // retry on a busy channel rather than an energy saving: the floor moves up
    // one step but never above the user's own cap (plans/96 D2, W-18 in
    // docs/power/wifi-coex.md). The probe is read once per sample, so a station
    // that comes up mid-session takes effect on the next one.
    const int floorIndex = std::min(wifiConnected() ? 1 : 0, capIndex);

    if (current < floorIndex) {
      // Already below a raised floor. A strong RSSI never asks for a step up,
      // so waiting for the RSSI decision would leave the link at the bottom for
      // the rest of the session. This is the safety clamp, not a signal
      // decision, so it skips the hysteresis.
      m_RssiStrongSamples = 0;
      m_RssiWeakSamples = 0;
      m_AdaptivePower = POWER_LEVELS[floorIndex];
      nextIndex = floorIndex;
      next = POWER_LEVELS[floorIndex];
      step = true;
    } else if (weakestRssi > RSSI_STEP_DOWN_DBM) {
      m_RssiWeakSamples = 0;
      if (m_RssiStrongSamples < UINT8_MAX) {
        m_RssiStrongSamples++;
      }
      if (m_RssiStrongSamples < RSSI_STEP_DOWN_SAMPLES) {
        return;
      }

      m_RssiStrongSamples = 0;
      if (current > floorIndex) {
        nextIndex = current - 1;
        next = POWER_LEVELS[nextIndex];
        m_AdaptivePower = next;
        step = true;
      }
    } else if (weakestRssi < RSSI_STEP_UP_DBM) {
      m_RssiStrongSamples = 0;
      if (m_RssiWeakSamples < UINT8_MAX) {
        m_RssiWeakSamples++;
      }
      if (m_RssiWeakSamples < RSSI_STEP_UP_SAMPLES) {
        return;
      }

      m_RssiWeakSamples = 0;
      if (current < capIndex) {
        nextIndex = current + 1;
        next = POWER_LEVELS[nextIndex];
        m_AdaptivePower = next;
        step = true;
      }
    } else {
      m_RssiStrongSamples = 0;
      m_RssiWeakSamples = 0;
    }
  }

  if (step) {
    // Radio call, outside m_Mutex.
    applyPower(next);
    ESP_LOGI(LOG_TAG, "Adaptive transmit power stepped to level %d", nextIndex);
  }
}

void Control::resetAdaptiveState(void) {
  m_LastRssiSample = xTaskGetTickCount();
  m_RssiStrongSamples = 0;
  m_RssiWeakSamples = 0;
  m_AdaptiveActive = false;
  m_AdaptivePower = m_Power;

  for (const auto &target : m_Targets) {
    target->m_RssiAverage = 0.0f;
    target->m_HasRssi = false;
  }
}

TxPower Control::savedTxPower(void) {
  return txPower(Settings::load<esp_power_level_t>(Settings::TX_POWER));
}

void Control::setWifiConnectedProbe(bool (*probe)(void)) {
  g_WifiConnectedProbe.store(probe, std::memory_order_release);
}

void Control::applyPower(esp_power_level_t power) {
  // NimBLETxPowerType::Connection maps to the shared default connection power,
  // so one call covers every link. The controller offers no clean
  // per-connection readback, log the request only.
  const int8_t dbm = Device::powerLevelToDbm(txPower(power));
  const bool set = NimBLEDevice::setPower(dbm, NimBLETxPowerType::Connection);
  ESP_LOGI(LOG_TAG, "Transmit power requested %d dBm (level %d), set %s", dbm,
           static_cast<int>(power), set ? "ok" : "failed");
}

void Control::setPower(esp_power_level_t power) {
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_Power = power;
    resetAdaptiveState();
  }

  // Radio call, outside m_Mutex.
  applyPower(power);
}

void Control::setConnSaver(bool enabled) {
  // Publish the request instead of applying it here. setConnSaverEnabled() on a
  // connected camera enters NimBLE and can block on the HCI transport for up to
  // two seconds, and the caller is the LVGL task for the UI toggle: the whole
  // screen, and the M5PM1 watchdog fed from that task, stall behind it. The
  // control task owns every other radio fan-out, so it applies this one too.
  m_ConnSaverWanted.store(enabled, std::memory_order_release);
  m_ConnSaverPending.store(true, std::memory_order_release);

  // Wake the control task so the setting applies on its next pass rather than
  // on the 250 ms idle tick. CMD_ERROR carries no work and is ignored in every
  // state. A failed send loses nothing: a full queue means the task is about to
  // run anyway.
  cmd_t wake = CMD_ERROR;
  (void)xQueueSend(m_Queue, &wake, 0);
}

void Control::applyPendingConnSaver(void) {
  if (!m_ConnSaverPending.load(std::memory_order_acquire)) {
    return;
  }
  // Claim the request before reading the value. A call that lands after this
  // re-arms the pending flag, so it is applied on the next pass and no request
  // is lost or applied twice.
  m_ConnSaverPending.store(false, std::memory_order_release);
  const bool enabled = m_ConnSaverWanted.load(std::memory_order_acquire);

  std::vector<std::shared_ptr<Camera>> cameras;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    cameras.reserve(m_Targets.size());
    for (const auto &target : m_Targets) {
      cameras.push_back(target->getCamera());
    }
  }

  // Radio call, outside the mutex.
  for (const auto &camera : cameras) {
    camera->setConnSaverEnabled(enabled);
  }
}

#if defined(FURBLE_HOST_CONTROL_TEST)
void Control::resetForTest(void) {
  // A reboot loses the pending command queue. Drop it first: disconnect()
  // below publishes STATE_IDLE the moment the teardown is handed to the drain,
  // which reopens the control task to a queued CMD_CONNECT. That connect would
  // run against a machine with no targets left, where allConnected() is
  // vacuously true, publish STATE_ACTIVE, and race the fresh IDLE this reset
  // ends with.
  //
  // Not airtight, and does not need to be: a command enqueued in the microsecond
  // window between disconnect()'s own STATE_IDLE publish and the
  // STATE_DISCONNECTING hold below could still be taken. Nothing enqueues there.
  // The only writers are the UI and console tasks, and the reset models a reboot
  // the whole device takes, so there is no concurrent user of the queue left to
  // race with.
  xQueueReset(m_Queue);

  // Quiesce through the production teardown: a host thread cannot be killed
  // mid-flight the way a reboot kills a FreeRTOS task, so every per-target task
  // must have left Camera::disconnect() before this reset frees the objects
  // those tasks write through. disconnect() waits for exactly that, hands the
  // stopped targets to the zombie drain, and returns in IDLE.
  disconnect();

  // Hold the machine in the terminal DISCONNECTING state for the rest of the
  // reset. Together with the queue reset above it means no command, queued
  // before or during the reset, can start a connect against half-reset state.
  setState(STATE_DISCONNECTING);
  xQueueReset(m_Queue);

  // Reap the drain here rather than waiting for the control task to do it.
  // reapZombieTargets() is what knows a stopped target whose link still reads
  // up belongs to a gone peer and needs reclaimClient() before it is freed;
  // freeing such a target directly would leave the orphaned client pointing at
  // a destroyed owner. Expiring the drain deadline first selects that reclaim
  // path, which is right for a reboot: the device is going down, so there is
  // nothing left to wait for the peer's supervision timeout for.
  const TickType_t start = xTaskGetTickCount();
  for (;;) {
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      m_ZombieDeadline = xTaskGetTickCount();
    }
    reapZombieTargets();
    // Anything left is a target whose task has not stopped, so it is still
    // writing through its own object. Give it the teardown budget, then leave
    // it quarantined for the control task exactly as a real boot would leave
    // nothing at all: never freed from here.
    if (!teardownDraining()
        || (xTaskGetTickCount() - start) >= pdMS_TO_TICKS(DISCONNECT_WAIT_MAX_MS)) {
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(DISCONNECT_WAIT_SLICE_MS));
  }

  // Park the control task before returning, so the caller really does get the
  // fresh-boot task state this reset promises. disconnect() waits out
  // m_ConnectInProgress, but connectAll() clears that flag before its
  // interruptible retry wait, so the task can still be sleeping out a reconnect
  // backoff. STATE_DISCONNECTING (held above) is what breaks that wait; this
  // probe waits for the proof. A command is only ever dequeued at the top of
  // the task loop, so the queue going empty means the task has left
  // connectAll() and has come back round through xQueueReceive(). It may still
  // be finishing that iteration, but the iteration can no longer do anything:
  // the state it reads is the terminal STATE_DISCONNECTING and CMD_GPS_UPDATE
  // is dropped there. That is the fresh-boot parked task, one tick early.
  cmd_t probe = CMD_GPS_UPDATE;
  if (xQueueSend(m_Queue, &probe, 0) == pdTRUE) {
    const TickType_t probeStart = xTaskGetTickCount();
    while (uxQueueMessagesWaiting(m_Queue) > 0
           && (xTaskGetTickCount() - probeStart) < pdMS_TO_TICKS(DISCONNECT_WAIT_MAX_MS)) {
      vTaskDelay(pdMS_TO_TICKS(DISCONNECT_WAIT_SLICE_MS));
    }
  }

  // A reboot reloads the transmit power cap from NVS. Read it outside the
  // mutex like every other settings read.
  const esp_power_level_t bootPower = Settings::load<esp_power_level_t>(Settings::TX_POWER);

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_Targets.empty()) {
      m_SessionGeneration++;
    }
    m_Targets.clear();
    m_ConnectCamera = nullptr;  // caller holds m_Mutex
    m_Power = bootPower;
    resetAdaptiveState();
  }

  // Wipe the session flags a reboot clears, then publish the fresh IDLE last.
  m_InfiniteReconnect.store(false, std::memory_order_release);
  m_ReconnectBackoff.store(false, std::memory_order_release);
  m_ReconnectAttempt.store(0, std::memory_order_release);
  m_ReconnectHintLogged.store(false, std::memory_order_release);
  m_ConnectFailCount = 0;
  m_BoundedRetryGapMs.store(0, std::memory_order_release);
  m_ConnectAbort.store(false, std::memory_order_release);
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ConnectFailReason.clear();
  }
  setState(STATE_IDLE);
}
#endif

};  // namespace Furble

void control_task(void *param) {
  Furble::Control *control = static_cast<Furble::Control *>(param);

  control->task();
}
