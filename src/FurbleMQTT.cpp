#include "FurbleMQTT.h"

#if defined(FURBLE_MQTT) && FURBLE_MQTT

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <utility>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>

#if defined(CONFIG_SPIRAM) && defined(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM) \
    && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
#include <freertos/idf_additions.h>
#endif

// M5PM1.h (pulled in transitively via FurblePlatform.h) leaks the Arduino GPIO
// macros LOW and HIGH, which collide with the Scan::Mode enumerators. furble is
// ESP-IDF and does not use them, so drop them before the NimBLE headers.
#undef LOW
#undef HIGH

#include "CameraList.h"
#include "Device.h"
#include "Scan.h"

#include "FurbleBootTimeline.h"
#include "FurbleGPS.h"
#include "FurbleMQTTMemory.h"
#include "FurbleMemoryPressure.h"
#include "FurbleOTACommand.h"
#include "FurbleOTAStatus.h"
#include "FurbleSettings.h"
#include "FurbleTaskWatchdog.h"
#include "FurbleTypes.h"
#include "FurbleUI.h"
#include "protocol/CameraListProtocol.h"

namespace Furble {

struct MQTTInstance final: MQTT {
  MQTTInstance() = default;
};

namespace {

constexpr const char *MQTT_LOG_TAG = "mqtt";
constexpr const char *HOME_ASSISTANT_STATUS = "homeassistant/status";

uint64_t nowMs(void) {
  return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

std::string trimWhitespace(const std::string &value) {
  size_t first = 0;
  size_t last = value.size();

  while ((first < last) && std::isspace(static_cast<unsigned char>(value[first]))) {
    first++;
  }
  while ((last > first) && std::isspace(static_cast<unsigned char>(value[last - 1]))) {
    last--;
  }

  return value.substr(first, last - first);
}

bool startsWith(const std::string &value, const std::string &prefix) {
  return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool parseUnsigned(const std::string &text, uint32_t &value) {
  const std::string trimmed = trimWhitespace(text);
  if (trimmed.empty()) {
    return false;
  }

  char *end = nullptr;
  const unsigned long parsed = std::strtoul(trimmed.c_str(), &end, 10);
  if ((end == trimmed.c_str()) || (*end != '\0') || (parsed > UINT32_MAX)) {
    return false;
  }

  value = static_cast<uint32_t>(parsed);
  return true;
}

bool parseNumber(const cJSON *object, const char *name, double &value) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
  if ((item == nullptr) || !cJSON_IsNumber(item) || !std::isfinite(item->valuedouble)) {
    return false;
  }

  value = item->valuedouble;
  return true;
}

void addAvailability(cJSON *component, const std::string &topic) {
  if (component == nullptr) {
    return;
  }
  cJSON_AddStringToObject(component, "availability_topic", topic.c_str());
  cJSON_AddStringToObject(component, "payload_available", "online");
  cJSON_AddStringToObject(component, "payload_not_available", "offline");
}

void addCameraAvailability(cJSON *component,
                           const std::string &hub_topic,
                           const std::string &camera_topic) {
  if (component == nullptr) {
    return;
  }
  cJSON *availability = cJSON_AddArrayToObject(component, "availability");
  if (availability == nullptr) {
    return;
  }

  cJSON *hub = cJSON_CreateObject();
  if (hub != nullptr) {
    cJSON_AddStringToObject(hub, "topic", hub_topic.c_str());
    cJSON_AddStringToObject(hub, "payload_available", "online");
    cJSON_AddStringToObject(hub, "payload_not_available", "offline");
    cJSON_AddItemToArray(availability, hub);
  }

  cJSON *camera = cJSON_CreateObject();
  if (camera != nullptr) {
    cJSON_AddStringToObject(camera, "topic", camera_topic.c_str());
    cJSON_AddStringToObject(camera, "value_template",
                            "{{ 'online' if value_json.connected else 'offline' }}");
    cJSON_AddStringToObject(camera, "payload_available", "online");
    cJSON_AddStringToObject(camera, "payload_not_available", "offline");
    cJSON_AddItemToArray(availability, camera);
  }

  cJSON_AddStringToObject(component, "availability_mode", "all");
}

void addDevice(cJSON *root,
               const std::string &id,
               const std::string &name,
               const std::string &via_device) {
  if (root == nullptr) {
    return;
  }
  cJSON *device = cJSON_AddObjectToObject(root, "dev");
  if (device == nullptr) {
    return;
  }
  cJSON *identifiers = cJSON_AddArrayToObject(device, "identifiers");
  if (identifiers != nullptr) {
    cJSON_AddItemToArray(identifiers, cJSON_CreateString(id.c_str()));
  }
  cJSON_AddStringToObject(device, "name", name.c_str());
  cJSON_AddStringToObject(device, "manufacturer", "furble");
  cJSON_AddStringToObject(device, "model", "BLE camera shutter remote");
  cJSON_AddStringToObject(device, "sw_version", FURBLE_VERSION);
  if (!via_device.empty()) {
    cJSON_AddStringToObject(device, "via_device", via_device.c_str());
  }
}

void addOrigin(cJSON *root) {
  if (root == nullptr) {
    return;
  }
  cJSON *origin = cJSON_AddObjectToObject(root, "o");
  if (origin == nullptr) {
    return;
  }
  cJSON_AddStringToObject(origin, "name", "furble");
  cJSON_AddStringToObject(origin, "sw_version", FURBLE_VERSION);
}

void addUniqueID(cJSON *component, const std::string &device_id, const char *entity) {
  if (component == nullptr) {
    return;
  }
  cJSON_AddStringToObject(component, "unique_id", (device_id + "_" + entity).c_str());
}

uint32_t intervalMilliseconds(const SpinValue::nvs_t &value) {
  uint64_t multiplier = 0;
  switch (value.unit) {
    case SpinValue::UNIT_MS:
      multiplier = 1;
      break;
    case SpinValue::UNIT_SEC:
      multiplier = 1000;
      break;
    case SpinValue::UNIT_MIN:
      multiplier = 60 * 1000;
      break;
    case SpinValue::UNIT_NIL:
    case SpinValue::UNIT_INF:
      return 0;
  }

  const uint64_t milliseconds = static_cast<uint64_t>(value.value) * multiplier;
  return milliseconds > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(milliseconds);
}

uint32_t addMilliseconds(uint32_t first, uint32_t second) {
  const uint64_t total = static_cast<uint64_t>(first) + second;
  return total > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(total);
}

int16_t rssiBucket(int rssi) {
  if ((rssi <= -127) || (rssi >= 0)) {
    return -127;
  }

  const int bucket = static_cast<int>(std::lround(static_cast<double>(rssi) / 5.0)) * 5;
  return static_cast<int16_t>(std::clamp(bucket, -125, -5));
}

// Compare the copied identity before using any event-owned client pointer.
// A stopped client may still deliver a callback after stop/destroy returns.
bool acceptsEvent(esp_mqtt_client_handle_t client,
                  esp_mqtt_client_handle_t current,
                  bool offline_stop_pending,
                  int32_t event_id) {
  if ((client == nullptr) || (client != current)) {
    return false;
  }
  return !offline_stop_pending || (event_id == MQTT_EVENT_PUBLISHED);
}

// Why an attempt failed, in the one class a retry can fix and the two it
// cannot. Mirrors classifyDisconnect() in FurbleWiFi.cpp: only a confirmed
// rejection stops the client, so an outage never silences the hub.
enum class ConnectClass : uint8_t {
  TRANSIENT,
  AUTH,
  CONFIG,
};

ConnectClass classifyFailure(int32_t error_type, int32_t connect_return_code) {
  if (error_type != MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
    // DNS, socket, TLS or timeout, or no reported cause at all: the broker, the
    // router or the link is out. The WiFi classifier reports the same shapes as
    // retryable, so a returning broker or a fixed trust store recovers without
    // a reboot.
    return ConnectClass::TRANSIENT;
  }

  switch (connect_return_code) {
    case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
    case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
      // A confirmed credential failure. Retrying cannot fix it; the operator
      // must change the setting and run `mqtt connect`.
      return ConnectClass::AUTH;
    case MQTT_CONNECTION_REFUSE_PROTOCOL:
    case MQTT_CONNECTION_REFUSE_ID_REJECTED:
      // The client id and MQTT 3.1.1 are firmware constants, so a broker that
      // rejects them rejects every attempt.
      return ConnectClass::CONFIG;
    case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
      // A broker restart, a maintenance window or an overloaded broker.
      // Bounded retries cover it.
      return ConnectClass::TRANSIENT;
    default:
      return ConnectClass::TRANSIENT;
  }
}

}  // namespace

MQTT &MQTT::getInstance(void) {
  // The singleton is created in MQTT::init() at app_main. Keeping it in the
  // heap returns its static DRAM to the boot heap on every MQTT profile; the
  // allocation happens before the owner gate, so that gate sees the same free
  // bytes it saw when the object lived in .bss.
  static std::unique_ptr<MQTTInstance> instance = std::make_unique<MQTTInstance>();
  return *instance;
}

MQTT::~MQTT() {
  if (m_HoldTimer != nullptr) {
    esp_timer_stop(m_HoldTimer);
    esp_timer_delete(m_HoldTimer);
    m_HoldTimer = nullptr;
  }
  if (m_IntervalTimer != nullptr) {
    esp_timer_stop(m_IntervalTimer);
    esp_timer_delete(m_IntervalTimer);
    m_IntervalTimer = nullptr;
  }
  if (m_EventQueue != nullptr) {
#if defined(CONFIG_SPIRAM) && defined(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM) \
    && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    if (m_EventQueueWithCaps) {
      vQueueDeleteWithCaps(m_EventQueue);
    } else
#endif
    {
      vQueueDelete(m_EventQueue);
    }
    m_EventQueue = nullptr;
  }
  if (m_Incoming != nullptr) {
    heap_caps_free(m_Incoming);
    m_Incoming = nullptr;
    m_Received = nullptr;
  }
  // The client itself belongs to esp-mqtt and is destroyed by stopClient().
  // The process is exiting here and a host double may already have recycled
  // the handle, so the destructor does not touch it.
}

void MQTT::init(void) {
  // Create the OTA status record here, before the owner gate measures free
  // bytes. The record moved from .bss to the heap, so this keeps the gate's
  // view of free RAM unchanged and keeps the allocation out of the command and
  // publish paths.
  (void)OTA::StatusStore::getInstance();

  // The saved camera list is loaded on demand by publishCameras() and
  // publishDiscovery(). Loading it here made MQTT take about 5 KiB even when
  // the start gate then refused the client.
  getInstance().reloadSetting();
}

void MQTT::reloadSetting(void) {
  const bool enabled = Settings::load<Settings::MQTT>();
  const bool homeAssistant = Settings::load<Settings::MQTT_HA>();
  const std::string baseSetting = Settings::load<Settings::MQTT_BASE>();
  const std::string uriSetting = Settings::load<Settings::MQTT_URI>();
  const std::string userSetting = Settings::load<Settings::MQTT_USER>();
  const std::string passwordSetting = Settings::load<Settings::MQTT_PASS>();

  // app_main owns the single esp_netif_init and esp_event_loop_create_default,
  // and the network module (WiFi now, Ethernet later) creates the interface.
  // MQTT only rides on top, so it never touches the shared network stack init.

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_EnabledCached = enabled;
    m_HomeAssistantCached.store(homeAssistant);
    m_BaseSetting = baseSetting;
    m_URISetting = uriSetting;
    m_UserSetting = userSetting;
    m_PasswordSetting = passwordSetting;
    m_Reload = true;
    m_ManualDisconnect = false;
    m_Blocked = false;
    m_StopClient = false;
    m_ConnectFailures = 0;
    m_RetryDelayMs = 0;
    m_NextAttemptMs = 0;
  }

  if (!enabled && (m_Task == nullptr)) {
    return;
  }

  if (m_Task == nullptr) {
    const std::string uri = trimWhitespace(uriSetting);
    const bool secure = (uri.rfind("mqtts://", 0) == 0) || (uri.rfind("wss://", 0) == 0);
    const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const auto gate = MQTTMemory::ownerGate(freeBytes, largest, secure);
    if (!gate.open) {
      // Do not create a 10 KiB owner that cannot start a client. The service
      // stays off until a later reload sees enough internal RAM.
      ESP_LOGW(MQTT_LOG_TAG, FURBLE_MQTT_OWNER_GATE_LOG, static_cast<unsigned>(gate.freeBytes),
               static_cast<unsigned>(gate.largestBlock), static_cast<unsigned>(gate.freeFloor),
               static_cast<unsigned>(gate.largestFloor));
      return;
    }

    const BaseType_t result =
        xTaskCreate(taskEntry, "mqtt", MQTTMemory::OWNER_STACK_BYTES, this, 2, &m_Task);
    if (result != pdPASS) {
      m_Task = nullptr;
      ESP_LOGE(MQTT_LOG_TAG, "Failed to create MQTT task.");
    }
  }
}

void MQTT::disconnect(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  m_ManualDisconnect = true;
  m_Reload = true;
  m_StopClient = true;
}

#if defined(FURBLE_SIM_MQTT)
bool MQTT::shutdownForSimulator(uint32_t timeout_ms) {
  m_SimulatorShutdownComplete.store(false);
  m_SimulatorShutdownDeadlineReached.store(false);
  m_SimulatorShutdownRequested.store(true);
  disconnect();
  if (m_Task == nullptr) {
    m_SimulatorShutdownRequested.store(false);
    m_SimulatorShutdownDeadlineReached.store(false);
    m_SimulatorShutdownComplete.store(true);
    return true;
  }
  xTaskNotifyGive(m_Task);

  const auto started = std::chrono::steady_clock::now();
  const auto grace = std::chrono::milliseconds(std::min(timeout_ms, OFFLINE_ACK_TIMEOUT_MS));
  const auto grace_deadline = started + grace;
  const auto timeout_deadline = started + std::chrono::milliseconds(timeout_ms);
  std::unique_lock<std::mutex> lock(m_Mutex);
  for (;;) {
    if (m_SimulatorShutdownComplete.load()) {
      return true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= timeout_deadline) {
      return false;
    }
    if (!m_SimulatorShutdownDeadlineReached.load() && (now >= grace_deadline)) {
      // The owner normally wakes on the broker's PUBACK. If the virtual clock
      // is no longer advancing because UI teardown has begun, this real-time
      // notification still lets it apply the bounded graceful-stop timeout.
      lock.unlock();
      m_SimulatorShutdownDeadlineReached.store(true);
      xTaskNotifyGive(m_Task);
      lock.lock();
      continue;
    }
    const auto wake_at = m_SimulatorShutdownDeadlineReached.load()
                             ? timeout_deadline
                             : std::min(grace_deadline, timeout_deadline);
    m_SimulatorShutdownCondition.wait_until(lock, wake_at);
  }
}

bool MQTT::simTaskCreated(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_Task != nullptr;
}

uint32_t MQTT::simConnectFailures(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_ConnectFailures;
}

uint32_t MQTT::simRetryDelayMs(void) const {
  return retryDelayMs();
}

bool MQTT::simBlocked(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_Blocked;
}
#endif

void MQTT::clearDiscovery(void) {
  bool connected = false;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_ClearDiscovery = true;
    connected = m_Connected.load();
  }

  if (!connected) {
    ESP_LOGW(MQTT_LOG_TAG, "MQTT is not connected, discovery clear is queued.");
  }
}

bool MQTT::isConfigured(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_EnabledCached && Settings::validMQTTString(Settings::MQTT_URI, m_URISetting)
         && Settings::validMQTTString(Settings::MQTT_USER, m_UserSetting)
         && Settings::validMQTTString(Settings::MQTT_PASS, m_PasswordSetting)
         && Settings::validMQTTString(Settings::MQTT_BASE, m_BaseSetting);
}

void MQTT::taskEntry(void *param) {
  static_cast<MQTT *>(param)->task();
}

void MQTT::task(void) {
  TaskWatchdog::subscribe();
  while (true) {
    TaskWatchdog::feed();
    taskStep();
    ulTaskNotifyTake(pdTRUE, taskWaitTicks());
  }
}

TickType_t MQTT::taskWaitTicks(void) const {
  const uint64_t now = nowMs();
  uint64_t wait_ms = TASK_PERIOD_MS;
  if (m_ShutterReleasePending || m_FocusReleasePending) {
    wait_ms = std::min<uint64_t>(wait_ms, RELEASE_RETRY_MS);
  }
  if (m_HoldActive && (m_HoldDeadlineMs != 0)) {
    if (m_HoldDeadlineMs <= now) {
      return 0;
    }
    wait_ms = std::min(wait_ms, m_HoldDeadlineMs - now);
  }
  if (m_IntervalRunning && (m_IntervalNextMs != 0)) {
    if (m_IntervalNextMs <= now) {
      return 0;
    }
    wait_ms = std::min(wait_ms, m_IntervalNextMs - now);
  }
  if (m_OfflineStopPending && (m_OfflineDeadlineMs != 0)) {
    if (m_OfflineDeadlineMs <= now) {
      return 0;
    }
    wait_ms = std::min(wait_ms, m_OfflineDeadlineMs - now);
  }
  return pdMS_TO_TICKS(static_cast<TickType_t>(std::max<uint64_t>(wait_ms, 1)));
}

MQTT::start_extra_t MQTT::startExtra(void) const {
  const size_t psramLargest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  const bool queueInPsram = psramLargest >= MQTTMemory::EVENT_QUEUE_BLOCK_BYTES;
  // The queue and the event copies survive stopClient(), so reserve only the
  // blocks still missing; a restart must not count them twice. Without PSRAM
  // they are internal allocations and the largest block must hold the bigger
  // of the two, not their sum. Otherwise the gate admits a client that cannot
  // allocate them and burns the retry budget.
  const size_t queueMissing = (m_EventQueue == nullptr) ? MQTTMemory::EVENT_QUEUE_BLOCK_BYTES : 0;
  const size_t copiesMissing = (m_Incoming == nullptr) ? MQTTMemory::EVENT_COPIES_BLOCK_BYTES : 0;
  if (queueInPsram) {
    return {0, SIZE_MAX};
  }
  return {queueMissing + copiesMissing,
          queueMissing > copiesMissing ? queueMissing : copiesMissing};
}

uint32_t MQTT::retryDelayMs(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_RetryDelayMs;
}

bool MQTT::retryDue(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return (m_NextAttemptMs == 0) || (nowMs() >= m_NextAttemptMs);
}

void MQTT::scheduleRetry(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  m_ConnectFailures++;
  // Double the gap up to the cap and never stop trying. The owner task, the
  // event queue and the incoming copies all survive, so a retry rebuilds only
  // the client and the admission gates are re-run for it.
  m_RetryDelayMs =
      (m_RetryDelayMs == 0) ? RETRY_INITIAL_MS : std::min(m_RetryDelayMs * 2, RETRY_MAX_MS);
  m_NextAttemptMs = nowMs() + m_RetryDelayMs;
  ESP_LOGW(MQTT_LOG_TAG, "MQTT attempt %lu failed, retrying in %lu ms.",
           static_cast<unsigned long>(m_ConnectFailures),
           static_cast<unsigned long>(m_RetryDelayMs));
}

void MQTT::clearRetry(void) {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  m_ConnectFailures = 0;
  m_RetryDelayMs = 0;
  m_NextAttemptMs = 0;
}

void MQTT::taskStep(void) {
  bool reload = false;
  bool manual_disconnect = false;
  bool blocked = false;
  bool stop_client = false;

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    reload = m_Reload;
    m_Reload = false;
    manual_disconnect = m_ManualDisconnect;
    blocked = m_Blocked;
    stop_client = m_StopClient;
    m_StopClient = false;
  }

  if (reload) {
    // No event copied from the old client may survive into the replacement
    // session. stopClient() may wait for the retained offline PUBACK.
    clearQueuedEvents();
    stopClient();
  }

  processLifecycleEvents();
  servicePendingReleases();
  if (!m_Connected.load() && !m_OfflineStopPending) {
    releaseOwnedActuators();
  }
  // Receive into the preallocated copy: a queued_event_t local would put a
  // 2,400-byte frame on the owner stack. Only this loop writes m_Received.
  if ((m_EventQueue != nullptr) && (m_Received != nullptr)) {
    for (size_t processed = 0; processed < EVENT_QUEUE_LENGTH; processed++) {
      processDueTimers();
      if (xQueueReceive(m_EventQueue, m_Received, 0) != pdTRUE) {
        break;
      }
      processEvent(*m_Received);
    }
  }
  processDueTimers();

  // All stop callers are asynchronous: service a pending graceful stop on
  // every owner iteration before loading replacement topics or starting a
  // new client. Never hold a lifecycle lock across stop/destroy.
  if (m_OfflineStopPending) {
    stopClient();
    if (m_OfflineStopPending) {
      return;
    }
    reload = true;
  }

  if (reload) {
    loadTopics();
    m_LastCamerasPayload.clear();
    m_LastGPSPayload.clear();
    m_LastIntervalPayload.clear();
    m_LastCamerasSampleMs = 0;
    m_LastBatterySampleMs = 0;
    m_LastBatteryMs = 0;
    m_LastGPSMs = 0;
  }

  const bool enabled = [this]() {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    return m_EnabledCached;
  }();
  // A memory pause is not a connect failure; the client restarts through
  // startGate() once the governor clears. Report the storage that start still
  // has to allocate, so the governor leaves RED only when it fits.
  MemoryPressure::setMQTTStartExtra((enabled && (m_Client == nullptr)) ? startExtra().bytes : 0);
  const bool paused = MemoryPressure::pausesMQTT(MemoryPressure::current());
  if (!enabled || manual_disconnect || blocked || paused || !isConfigured()) {
    if (m_Client != nullptr) {
      stopClient();
    }
    return;
  }

  if (stop_client && (m_Client != nullptr)) {
    stopClient();
    return;
  }

  if ((m_Client == nullptr) && networkReady() && retryDue()) {
    if (!startClient()) {
      // A refused admission gate, a failed allocation and a refused start are
      // one failed attempt. The backoff schedules the next one; no path gives
      // up, and the gates are re-run for every attempt.
      scheduleRetry();
    }
  }

  if (m_Connected.load()) {
    if (m_ClearDiscovery) {
      clearDiscoveryRecords();
      const std::lock_guard<std::mutex> lock(m_Mutex);
      m_ClearDiscovery = false;
    } else {
      publishCameras(false);
      publishBattery(false);
      publishGPS(false);
    }
  }

  // The OTA engine has no task of its own. Advance one stage or one download
  // poll per owner iteration whether or not the broker is connected, so a
  // broker outage cannot freeze a running transfer in busy(): no command could
  // reach the handler to abort it, and the staged image would be held until the
  // broker came back. A download link that really died fails the poll instead,
  // which is the documented clean abort. publishOTAStatus() still gates the
  // topic on the broker, so nothing is published while it is down.
  if (m_OTAHandler != nullptr) {
    m_OTAHandler->step();
    publishOTAStatus();
  }
}

#if defined(FURBLE_MQTT_HOST_TEST)
uint32_t MQTT::hostTaskWaitMs(void) const {
  return static_cast<uint32_t>(taskWaitTicks());
}

void MQTT::hostTaskStep(void) {
  taskStep();
}

uint32_t MQTT::hostConnectFailures(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_ConnectFailures;
}

uint32_t MQTT::hostRetryDelayMs(void) const {
  return retryDelayMs();
}

bool MQTT::hostBlocked(void) const {
  const std::lock_guard<std::mutex> lock(m_Mutex);
  return m_Blocked;
}
#endif

bool MQTT::enqueueEvent(const queued_event_t &event) {
  if ((m_EventQueue == nullptr) || (xQueueSend(m_EventQueue, &event, 0) != pdTRUE)) {
    ESP_LOGW(MQTT_LOG_TAG, "Dropping MQTT callback event: queue full or unavailable.");
    return false;
  }
  xTaskNotifyGive(m_Task);
  return true;
}

void MQTT::processLifecycleEvents(void) {
  esp_mqtt_client_handle_t client = nullptr;
  int32_t event_id = 0;
  int32_t error_type = 0;
  int32_t connect_return_code = 0;
  {
    const std::lock_guard<std::mutex> lock(m_LifecycleMutex);
    if (!m_LifecyclePending) {
      return;
    }
    client = m_LifecycleClient;
    event_id = m_LifecycleEvent;
    error_type = m_LifecycleErrorType;
    connect_return_code = m_LifecycleConnectReturnCode;
    m_LifecyclePending = false;
  }

  if ((event_id == 0) || !acceptsEvent(client, m_Client, m_OfflineStopPending, event_id)) {
    return;
  }
  handleLifecycleEvent(event_id, error_type, connect_return_code);
}

void MQTT::clearQueuedEvents(void) {
  // The owner is the only receiver and every sender posts without blocking, so
  // a reset drops the queued copies exactly like draining them, without a
  // receive buffer. Like a drain, it cannot reject a later send, so the final
  // clear in stopClient() runs after the client is destroyed.
  if (m_EventQueue != nullptr) {
    xQueueReset(m_EventQueue);
  }
  const std::lock_guard<std::mutex> lock(m_LifecycleMutex);
  m_LifecyclePending = false;
  m_LifecycleClient = nullptr;
  m_LifecycleEvent = 0;
}

void MQTT::processEvent(const queued_event_t &event) {
  if (event.type == queued_event_type_t::MQTT) {
    handleEvent(event);
  }
}

void MQTT::processDueTimers(void) {
  const uint64_t now = nowMs();
  if (m_HoldActive && (m_HoldDeadlineMs != 0) && (now >= m_HoldDeadlineMs)) {
    releaseHold();
  }
  if (m_IntervalRunning && (m_IntervalNextMs != 0) && (now >= m_IntervalNextMs)) {
    intervalStep();
  }
}

void MQTT::servicePendingReleases(void) {
  if (m_ShutterReleasePending && m_ShutterOwned && sendCommand(Control::CMD_SHUTTER_RELEASE)) {
    m_ShutterReleasePending = false;
    m_ShutterOwned = false;
    publishShutter("idle");
  }
  if (m_FocusReleasePending && m_FocusOwned && sendCommand(Control::CMD_FOCUS_RELEASE)) {
    m_FocusReleasePending = false;
    m_FocusOwned = false;
  }
}

bool MQTT::networkReady(void) const {
  // Key on the generic network-up seam: any interface that is up and holds an
  // assigned IPv4 address. This tracks the IP_EVENT_*_GOT_IP outcome without
  // binding to WiFi, so a wired Ethernet interface satisfies it just as well.
  for (esp_netif_t *netif = esp_netif_next_unsafe(nullptr); netif != nullptr;
       netif = esp_netif_next_unsafe(netif)) {
    if (!esp_netif_is_netif_up(netif)) {
      continue;
    }
    esp_netif_ip_info_t info = {};
    if ((esp_netif_get_ip_info(netif, &info) == ESP_OK) && (info.ip.addr != 0)) {
      return true;
    }
  }

  const uint32_t now = static_cast<uint32_t>(nowMs());
  if ((now - m_LastNetworkLogMs) > 10000) {
    m_LastNetworkLogMs = now;
    ESP_LOGI(MQTT_LOG_TAG, "Waiting for a network interface with an assigned IP.");
  }
  return false;
}

void MQTT::loadTopics(void) {
  std::string baseSetting;
  std::string uriSetting;
  std::string userSetting;
  std::string passwordSetting;
  {
    // reloadSetting() may run on another task while this one applies a reload.
    const std::lock_guard<std::mutex> lock(m_Mutex);
    baseSetting = m_BaseSetting;
    uriSetting = m_URISetting;
    userSetting = m_UserSetting;
    passwordSetting = m_PasswordSetting;
  }

  m_Base = trimTopic(baseSetting);
  if (m_Base.empty()) {
    m_Base = "furble";
  }

  m_ID = Device::getStringID();
  m_URI = trimWhitespace(uriSetting);
  m_User = userSetting;
  m_Password = passwordSetting;
  m_RootTopic = m_Base + "/" + m_ID;
  m_StatusTopic = m_RootTopic + "/status";
  m_CamerasTopic = m_RootTopic + "/state/cameras";
  m_BatteryTopic = m_RootTopic + "/state/battery";
  m_GPSTopic = m_RootTopic + "/state/gps";
  m_IntervalTopic = m_RootTopic + "/state/interval";
  m_ShutterTopic = m_RootTopic + "/state/shutter";
  m_ErrorTopic = m_RootTopic + "/state/error";
  m_ShutterCommandTopic = m_RootTopic + "/cmd/shutter";
  m_FocusCommandTopic = m_RootTopic + "/cmd/focus";
  m_IntervalCommandTopic = m_RootTopic + "/cmd/interval";
  m_ConnectCommandTopic = m_RootTopic + "/cmd/connect";
  m_DisconnectCommandTopic = m_RootTopic + "/cmd/disconnect";
  m_LocationCommandTopic = m_RootTopic + "/cmd/location";
  m_OTACommandTopic = m_RootTopic + "/cmd/ota";
  m_OTAStatusTopic = m_RootTopic + "/state/ota";
  m_HomeAssistantTopic = "homeassistant/device/furble_" + m_ID + "/config";
}

bool MQTT::startClient(void) {
  if (m_Client != nullptr) {
    return true;
  }

  loadTopics();
  if (m_URI.empty()) {
    return false;
  }

  // The validator accepts only mqtt:// and mqtts://; the WebSocket transport is
  // not enabled in any firmware sdkconfig.
  const bool secure = (m_URI.rfind("mqtts://", 0) == 0);
  const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t copiesMissing = (m_Incoming == nullptr) ? MQTTMemory::EVENT_COPIES_BLOCK_BYTES : 0;
  const start_extra_t extra = startExtra();
  const auto gate =
      MQTTMemory::startGate(freeBytes, largest, secure, extra.bytes, extra.largestBlock);
  if (!gate.open) {
    // Defer instead of letting esp-mqtt allocate its task and buffers into a
    // pool that cannot hold them. The owner counts this as a failed attempt, so
    // the backoff paces the next one instead of retrying every task period.
    ESP_LOGW(MQTT_LOG_TAG, FURBLE_MQTT_START_GATE_LOG, static_cast<unsigned>(gate.freeBytes),
             static_cast<unsigned>(gate.largestBlock), static_cast<unsigned>(gate.freeFloor),
             static_cast<unsigned>(gate.largestFloor));
    return false;
  }

  // Every board aborts on a failed allocation
  // (CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS), so a failed PSRAM attempt never
  // returns to fall back. Choose the memory from a fresh largest-block reading
  // before allocating instead, and re-run the start gate whenever the choice
  // is internal: the admission above reserved nothing internal when PSRAM
  // looked large enough.
  const auto inPsram = [](size_t bytes) {
#if defined(CONFIG_SPIRAM)
    return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) >= bytes;
#else
    (void)bytes;
    return false;
#endif
  };
  const auto internalAdmits = [secure](size_t extraBytes, size_t extraLargest) {
    const auto fallback = MQTTMemory::startGate(
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), secure, extraBytes,
        extraLargest);
    if (!fallback.open) {
      ESP_LOGW(MQTT_LOG_TAG, FURBLE_MQTT_START_GATE_LOG, static_cast<unsigned>(fallback.freeBytes),
               static_cast<unsigned>(fallback.largestBlock),
               static_cast<unsigned>(fallback.freeFloor),
               static_cast<unsigned>(fallback.largestFloor));
    }
    return fallback.open;
  };

  // The queue holds copied topic and payload bytes, not flash or NVS
  // pointers. On boards with PSRAM it belongs there: the owner only touches
  // it with the cache enabled, and no code writes NVS from the MQTT path.
#if defined(CONFIG_SPIRAM) && defined(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM) \
    && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
  if ((m_EventQueue == nullptr) && inPsram(MQTTMemory::EVENT_QUEUE_BLOCK_BYTES)) {
    m_EventQueue = xQueueCreateWithCaps(EVENT_QUEUE_LENGTH, sizeof(queued_event_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    m_EventQueueWithCaps = m_EventQueue != nullptr;
  }
#endif
  if (m_EventQueue == nullptr) {
    // Reserve the event copies too when they are still missing.
    if (!internalAdmits(MQTTMemory::EVENT_QUEUE_BLOCK_BYTES + copiesMissing,
                        MQTTMemory::EVENT_QUEUE_BLOCK_BYTES)) {
      return false;
    }
    m_EventQueue = xQueueCreate(EVENT_QUEUE_LENGTH, sizeof(queued_event_t));
    if (m_EventQueue == nullptr) {
      ESP_LOGE(MQTT_LOG_TAG, "Failed to create MQTT event queue.");
      return false;
    }
  }

  // The gate reserves EVENT_COPY_BYTES per copy on the 32-bit target.
  static_assert((sizeof(void *) != 4) || (sizeof(queued_event_t) == MQTTMemory::EVENT_COPY_BYTES),
                "EVENT_COPY_BYTES must match queued_event_t on the target");
  if (m_Incoming == nullptr) {
    constexpr size_t copiesBytes = MQTTMemory::EVENT_COPIES * sizeof(queued_event_t);
    void *copies = nullptr;
    if (inPsram(MQTTMemory::EVENT_COPIES_BLOCK_BYTES)) {
      copies = heap_caps_malloc(copiesBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else if (internalAdmits(MQTTMemory::EVENT_COPIES_BLOCK_BYTES,
                              MQTTMemory::EVENT_COPIES_BLOCK_BYTES)) {
      copies = heap_caps_malloc(copiesBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (copies == nullptr) {
      return false;
    }
    // Placement new into the heap_caps block above. It is retained for the
    // process lifetime and released by the destructor.
    auto *events = static_cast<queued_event_t *>(copies);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    m_Received = new (events + 1) queued_event_t();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    m_Incoming = new (events) queued_event_t();
  }

  esp_mqtt_client_config_t config = {};
  config.broker.address.uri = m_URI.c_str();
  config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
  config.credentials.client_id = m_ID.c_str();
  config.credentials.username = m_User.empty() ? nullptr : m_User.c_str();
  config.credentials.authentication.password = m_Password.empty() ? nullptr : m_Password.c_str();
  config.session.last_will.topic = m_StatusTopic.c_str();
  config.session.last_will.msg = "offline";
  config.session.last_will.msg_len = 7;
  config.session.last_will.qos = 1;
  config.session.last_will.retain = 1;
  config.session.keepalive = 60;
  config.session.disable_clean_session = false;
  config.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  // The owner owns the retry cadence: it retires the client on the first
  // retryable disconnect and starts a new one off the backoff deadline. This
  // period is only the component's own backstop if that teardown is ever
  // starved, so it stays short rather than following the backoff: the value
  // also bounds the reconnect poll a stop has to wait out.
  config.network.reconnect_timeout_ms = 10000;
  config.network.timeout_ms = 10000;
  config.buffer.size = MQTTMemory::BUFFER_SIZE;
  config.buffer.out_size = MQTTMemory::BUFFER_SIZE;
  config.task.stack_size =
      secure ? MQTTMemory::TLS_WORKER_STACK_BYTES : MQTTMemory::PLAIN_WORKER_STACK_BYTES;

  esp_mqtt_client_handle_t client = esp_mqtt_client_init(&config);
  if (client == nullptr) {
    return false;
  }

  esp_err_t err = esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, eventHandler, this);
  if (err == ESP_OK) {
    m_Client = client;
    if (m_HoldTimer == nullptr) {
      const esp_timer_create_args_t args = {
          .callback = holdTimerCallback,
          .arg = this,
          .dispatch_method = ESP_TIMER_TASK,
          .name = "mqtt_hold",
          .skip_unhandled_events = false,
      };
      // A failure leaves the handle null. Every hold user refuses a null
      // timer, and the owner loop wakes on its own deadlines.
      const esp_err_t timerErr = esp_timer_create(&args, &m_HoldTimer);
      if (timerErr != ESP_OK) {
        ESP_LOGW(MQTT_LOG_TAG, "MQTT hold timer unavailable: %s (0x%x)", esp_err_to_name(timerErr),
                 static_cast<unsigned>(timerErr));
      }
    }
    if (m_IntervalTimer == nullptr) {
      const esp_timer_create_args_t args = {
          .callback = intervalTimerCallback,
          .arg = this,
          .dispatch_method = ESP_TIMER_TASK,
          .name = "mqtt_interval",
          .skip_unhandled_events = false,
      };
      // A failure leaves the handle null. Every interval user refuses a null
      // timer, and the owner loop wakes on its own deadlines.
      const esp_err_t timerErr = esp_timer_create(&args, &m_IntervalTimer);
      if (timerErr != ESP_OK) {
        ESP_LOGW(MQTT_LOG_TAG, "MQTT interval timer unavailable: %s (0x%x)",
                 esp_err_to_name(timerErr), static_cast<unsigned>(timerErr));
      }
    }
    err = esp_mqtt_client_start(client);
  }
  if (err != ESP_OK) {
    m_Client = nullptr;
    esp_mqtt_client_destroy(client);
    ESP_LOGW(MQTT_LOG_TAG, "MQTT start failed: %s (0x%x)", esp_err_to_name(err),
             static_cast<unsigned>(err));
    return false;
  }
  return true;
}

void MQTT::stopClient(void) {
  releaseOwnedActuators();

  esp_mqtt_client_handle_t client = m_Client;
  if (client == nullptr) {
    m_Connected.store(false);
    m_OfflineStopPending = false;
    m_OfflineAcked = false;
    m_OfflineMessageId = -1;
    m_OfflineDeadlineMs = 0;
#if defined(FURBLE_SIM_MQTT)
    if (m_SimulatorShutdownRequested.exchange(false)) {
      m_SimulatorShutdownDeadlineReached.store(false);
      m_SimulatorShutdownComplete.store(true);
      m_SimulatorShutdownCondition.notify_all();
    }
#endif
    return;
  }

  if (m_OfflineStopPending) {
    const bool simulator_shutdown =
#if defined(FURBLE_SIM_MQTT)
        m_SimulatorShutdownRequested.load() && m_SimulatorShutdownDeadlineReached.load();
#else
        false;
#endif
    if (!simulator_shutdown && !m_OfflineAcked && (nowMs() < m_OfflineDeadlineMs)) {
      return;
    }
  } else if (m_Connected.load()) {
    int message_id = -1;
    if (publish(m_StatusTopic, "offline", 1, true, &message_id)) {
      m_OfflineStopPending = true;
      m_OfflineAcked = false;
      m_OfflineMessageId = message_id;
      m_OfflineDeadlineMs = nowMs() + OFFLINE_ACK_TIMEOUT_MS;
      return;
    } else {
      ESP_LOGW(MQTT_LOG_TAG, "MQTT graceful offline enqueue failed.");
    }
  }

  m_Client = nullptr;
  m_Connected.store(false);
  esp_mqtt_client_stop(client);
  // Clear after destroy as defence in depth. The client task is the only
  // caller of eventHandler(), and a successful stop has already joined it.
  // A stop that fails to build DISCONNECT leaves the task running, and the
  // stop inside destroy most likely fails the same way, so no clear order
  // closes that path. Clearing last keeps any event queued before destroy
  // from reaching the next client, which may reuse this handle's address.
  esp_mqtt_client_destroy(client);
  clearQueuedEvents();
  m_OfflineStopPending = false;
  m_OfflineAcked = false;
  m_OfflineMessageId = -1;
  m_OfflineDeadlineMs = 0;
#if defined(FURBLE_SIM_MQTT)
  if (m_SimulatorShutdownRequested.exchange(false)) {
    m_SimulatorShutdownDeadlineReached.store(false);
    m_SimulatorShutdownComplete.store(true);
    m_SimulatorShutdownCondition.notify_all();
  }
#endif
}

void MQTT::eventHandler(void *handler_arg,
                        esp_event_base_t event_base,
                        int32_t event_id,
                        void *event_data) {
  (void)event_base;
  (void)event_id;
  auto *mqtt = static_cast<MQTT *>(handler_arg);
  const auto *source = static_cast<const esp_mqtt_event_t *>(event_data);
  if (source == nullptr) {
    return;
  }

  if ((source->event_id == MQTT_EVENT_CONNECTED) || (source->event_id == MQTT_EVENT_DISCONNECTED)) {
    {
      const std::lock_guard<std::mutex> lock(mqtt->m_LifecycleMutex);
      mqtt->m_LifecycleClient = source->client;
      mqtt->m_LifecycleEvent = source->event_id;
      // esp-mqtt reports a refused or aborted connection in the error handle
      // and leaves it readable on the disconnect that follows. Copy the two
      // fields the owner's classifier reads; nothing else is valid once this
      // callback returns.
      mqtt->m_LifecycleErrorType =
          (source->error_handle != nullptr) ? source->error_handle->error_type : 0;
      mqtt->m_LifecycleConnectReturnCode =
          (source->error_handle != nullptr) ? source->error_handle->connect_return_code : 0;
      mqtt->m_LifecyclePending = true;
    }
    xTaskNotifyGive(mqtt->m_Task);
    return;
  }

  // This runs on the esp-mqtt client task. A queued_event_t is 2,348 bytes
  // and the plain client stack is 3 KiB, so the event is built in the owner's
  // preallocated copy, never on this stack. Every field is assigned: a
  // whole-struct reset could materialize a temporary here.
  const std::lock_guard<std::mutex> lock(mqtt->m_IncomingMutex);
  if (mqtt->m_Incoming == nullptr) {
    return;
  }
  MQTT::queued_event_t &event = *mqtt->m_Incoming;
  event.type = MQTT::queued_event_type_t::MQTT;
  event.client = source->client;
  event.event_id = source->event_id;
  event.current_data_offset = 0;
  event.total_data_len = 0;
  event.topic_len = 0;
  event.data_len = 0;
  event.error_type = (source->error_handle != nullptr) ? source->error_handle->error_type : 0;
  event.message_id = source->msg_id;
  event.qos = source->qos;
  event.retain = source->retain;
  event.dup = source->dup;
  event.topic[0] = '\0';
  event.data[0] = '\0';

  if (source->event_id == MQTT_EVENT_DATA) {
    if ((source->topic == nullptr) || (source->data == nullptr) || (source->topic_len <= 0)
        || (source->data_len < 0) || (source->total_data_len < 0)
        || (source->topic_len > static_cast<int>(MQTT::MAX_COMMAND_TOPIC_LENGTH))
        || (source->data_len > static_cast<int>(MQTT::MAX_COMMAND_PAYLOAD_LENGTH))
        || (source->total_data_len > static_cast<int>(MQTT::MAX_COMMAND_PAYLOAD_LENGTH))) {
      ESP_LOGW(MQTT_LOG_TAG, "Ignoring invalid or oversized MQTT command.");
      return;
    }
    event.current_data_offset = source->current_data_offset;
    event.total_data_len = source->total_data_len;
    event.topic_len = source->topic_len;
    event.data_len = source->data_len;
    std::memcpy(event.topic, source->topic, static_cast<size_t>(source->topic_len));
    std::memcpy(event.data, source->data, static_cast<size_t>(source->data_len));
    event.topic[source->topic_len] = '\0';
    event.data[source->data_len] = '\0';
  }

  mqtt->enqueueEvent(event);
}

void MQTT::handleLifecycleEvent(int32_t event_id, int32_t error_type, int32_t connect_return_code) {
  // processLifecycleEvents() matched the event to m_Client, which only the
  // owner task's startClient() and stopClient() change.
  const esp_mqtt_client_handle_t client = m_Client;
  switch (event_id) {
    case MQTT_EVENT_CONNECTED:
      m_Connected.store(true);
      clearRetry();
      BootTimeline::mark(BootTimeline::MQTT_CONNECTED);
      ESP_LOGI(MQTT_LOG_TAG, "MQTT connected.");
      publish(m_StatusTopic, "online", 1, true);
      publishState(true);
      if (m_HomeAssistantCached.load()) {
        publishDiscovery();
      }
      esp_mqtt_client_subscribe(client, (m_RootTopic + "/cmd/#").c_str(), 1);
      if (m_HomeAssistantCached.load()) {
        esp_mqtt_client_subscribe(client, HOME_ASSISTANT_STATUS, 0);
      }
      break;

    case MQTT_EVENT_DISCONNECTED:
    {
      m_Connected.store(false);
      releaseOwnedActuators();
      bool manual_disconnect = false;
      bool stop_client = false;
      {
        const std::lock_guard<std::mutex> lock(m_Mutex);
        manual_disconnect = m_ManualDisconnect;
        stop_client = m_StopClient;
      }
      if (manual_disconnect || stop_client) {
        break;
      }

      const ConnectClass reason = classifyFailure(error_type, connect_return_code);
      // Retire the client before scheduling the next attempt. This is the only
      // place a retryable failure tears the client down, so esp-mqtt's own
      // fixed reconnect period cannot outrun the owner's backoff, and the
      // owner task, event queue and incoming copies stay where they are.
      stopClient();

      if (reason == ConnectClass::TRANSIENT) {
        // A broker, router or link outage: retry forever with a growing gap.
        scheduleRetry();
        break;
      }

      {
        const std::lock_guard<std::mutex> lock(m_Mutex);
        m_ConnectFailures++;
        m_Blocked = true;
      }
      ESP_LOGE(MQTT_LOG_TAG,
               "MQTT %s rejected, retry stopped. Fix the setting and run mqtt connect.",
               (reason == ConnectClass::AUTH) ? "credentials" : "protocol or client id");
      break;
    }

    default:
      break;
  }
}

void MQTT::handleEvent(const queued_event_t &event) {
  if (!acceptsEvent(event.client, m_Client, m_OfflineStopPending, event.event_id)) {
    return;
  }

  // Connected and disconnected never reach the queue: eventHandler() routes
  // them through the lifecycle slot to handleLifecycleEvent().
  switch (event.event_id) {
    case MQTT_EVENT_DATA:
      handleData(event);
      break;

    case MQTT_EVENT_ERROR:
      ESP_LOGW(MQTT_LOG_TAG, "MQTT error type %d.", static_cast<int>(event.error_type));
      break;

    case MQTT_EVENT_PUBLISHED:
      if (m_OfflineStopPending && (event.message_id == m_OfflineMessageId)) {
        m_OfflineAcked = true;
#if defined(FURBLE_SIM_MQTT)
        ESP_LOGI(MQTT_LOG_TAG, "MQTT simulator offline PUBACK received.");
#endif
      }
      break;

    default:
      break;
  }
}

void MQTT::handleData(const queued_event_t &event) {
  if (!m_Connected.load()) {
    return;
  }
  if ((event.topic_len <= 0) || (event.data_len < 0) || (event.total_data_len < 0)
      || (event.topic_len > static_cast<int>(MAX_COMMAND_TOPIC_LENGTH))
      || (event.data_len > static_cast<int>(MAX_COMMAND_PAYLOAD_LENGTH))
      || (event.total_data_len > static_cast<int>(MAX_COMMAND_PAYLOAD_LENGTH))) {
    ESP_LOGW(MQTT_LOG_TAG, "Ignoring invalid or oversized MQTT command.");
    return;
  }

  if ((event.current_data_offset != 0) || (event.data_len != event.total_data_len)) {
    ESP_LOGW(MQTT_LOG_TAG, "Ignoring fragmented MQTT command.");
    return;
  }

  if ((std::memchr(event.topic, '\0', static_cast<size_t>(event.topic_len)) != nullptr)
      || (std::memchr(event.data, '\0', static_cast<size_t>(event.data_len)) != nullptr)) {
    ESP_LOGW(MQTT_LOG_TAG, "Ignoring MQTT command containing NUL.");
    return;
  }
  const std::string topic(event.topic, static_cast<size_t>(event.topic_len));
  const std::string payload(event.data, static_cast<size_t>(event.data_len));
  if (event.retain && startsWith(topic, m_RootTopic + "/cmd/")) {
    publishError("retained MQTT command rejected");
    return;
  }
  if (topic == m_OTACommandTopic) {
    handleOTA(event);
    return;
  }
  handleCommand(topic, payload);
}

void MQTT::handleCommand(const std::string &topic, const std::string &payload) {
  const std::string value = trimWhitespace(payload);

  if ((topic == HOME_ASSISTANT_STATUS) && (value == "online")) {
    if (m_HomeAssistantCached.load()) {
      publishDiscovery();
    }
    return;
  }

  if (topic == m_ShutterCommandTopic) {
    if (value == "press") {
      if (m_ShutterReleasePending || m_FocusReleasePending) {
        publishError("shutter press rejected: actuator release pending");
        return;
      }
      releaseHold();
      if (m_ShutterReleasePending || m_FocusReleasePending
          || !sendCommand(Control::CMD_SHUTTER_PRESS)) {
        publishError("shutter press rejected");
      } else {
        m_ShutterOwned = true;
        publishShutter("held");
      }
    } else if (value == "release") {
      releaseHold();
      if (!sendCommand(Control::CMD_SHUTTER_RELEASE)) {
        if (m_ShutterOwned) {
          m_ShutterReleasePending = true;
        }
        publishError("shutter release rejected");
      } else {
        m_ShutterReleasePending = false;
        m_ShutterOwned = false;
        publishShutter("idle");
      }
    } else if (startsWith(value, "hold ")) {
      uint32_t duration = 0;
      if (!parseUnsigned(value.substr(5), duration) || (duration > MAX_HOLD_MS)) {
        publishError("shutter hold must be 0-60000 ms");
      } else if (!sendHold(duration)) {
        publishError("shutter hold rejected");
      }
    } else {
      publishError("unknown shutter command");
    }
    return;
  }

  if (topic == m_FocusCommandTopic) {
    Control::cmd_t command;
    if (value == "press") {
      command = Control::CMD_FOCUS_PRESS;
    } else if (value == "release") {
      command = Control::CMD_FOCUS_RELEASE;
    } else {
      publishError("unknown focus command");
      return;
    }

    if ((command == Control::CMD_FOCUS_PRESS)
        && (m_ShutterReleasePending || m_FocusReleasePending)) {
      publishError("focus press rejected: actuator release pending");
      return;
    }

    if (!sendCommand(command)) {
      if ((command == Control::CMD_FOCUS_RELEASE) && m_FocusOwned) {
        m_FocusReleasePending = true;
      }
      publishError("focus command rejected");
    } else if (command == Control::CMD_FOCUS_PRESS) {
      m_FocusOwned = true;
    } else {
      m_FocusReleasePending = false;
      m_FocusOwned = false;
    }
    return;
  }

  if (topic == m_IntervalCommandTopic) {
    if (value == "start") {
      startInterval();
    } else if (value == "stop") {
      stopInterval();
    } else {
      publishError("unknown interval command");
    }
    return;
  }

  if (topic == m_ConnectCommandTopic) {
    uint8_t cameraId = CameraListProtocol::INDEX_ID_ALL;
    if (!value.empty() && (value != "all")) {
      uint32_t parsed = 0;
      if (!parseUnsigned(value, parsed) || (parsed > UINT8_MAX)
          || (parsed == CameraListProtocol::INDEX_ID_INVALID)
          || (parsed == CameraListProtocol::INDEX_ID_ALL)) {
        publishError("camera id is invalid");
        return;
      }
      cameraId = static_cast<uint8_t>(parsed);
    }
    if (!UI::sendRequest(UI::Request::CONNECT_SAVED, cameraId)) {
      publishError("connect request rejected");
      return;
    }
    publishCameras(true);
    return;
  }

  if (topic == m_DisconnectCommandTopic) {
    if (!UI::sendRequest(UI::Request::DISCONNECT, 0)) {
      publishError("disconnect request rejected");
      return;
    }
    publishCameras(true);
    return;
  }

  if (topic == m_LocationCommandTopic) {
    handleLocation(payload);
    return;
  }
}

void MQTT::handleLocation(const std::string &payload) {
  cJSON *root = cJSON_ParseWithLength(payload.c_str(), payload.size());
  if (root == nullptr) {
    publishError("location payload is not JSON");
    return;
  }

  double latitude = 0;
  double longitude = 0;
  double timestamp = 0;
  if (!parseNumber(root, "latitude", latitude) || !parseNumber(root, "longitude", longitude)
      || !parseNumber(root, "timestamp", timestamp) || (timestamp <= 0)) {
    cJSON_Delete(root);
    publishError("location needs latitude, longitude and timestamp");
    return;
  }

  if ((latitude < -90.0) || (latitude > 90.0) || (longitude < -180.0) || (longitude > 180.0)) {
    cJSON_Delete(root);
    publishError("location coordinates are out of range");
    return;
  }

  if (timestamp > 20000000000.0) {
    timestamp /= 1000.0;
  }
  if ((timestamp < 1.0) || (timestamp > static_cast<double>(std::numeric_limits<time_t>::max()))) {
    cJSON_Delete(root);
    publishError("location timestamp is invalid");
    return;
  }

  const time_t seconds = static_cast<time_t>(timestamp);
  struct tm utc = {};
  if (gmtime_r(&seconds, &utc) == nullptr) {
    cJSON_Delete(root);
    publishError("location timestamp is invalid");
    return;
  }

  GPS::external_fix_t fix = {};
  fix.gps.latitude = latitude;
  fix.gps.longitude = longitude;
  fix.position_valid = true;
  fix.timesync.year = static_cast<unsigned int>(utc.tm_year + 1900);
  fix.timesync.month = static_cast<unsigned int>(utc.tm_mon + 1);
  fix.timesync.day = static_cast<unsigned int>(utc.tm_mday);
  fix.timesync.hour = static_cast<unsigned int>(utc.tm_hour);
  fix.timesync.minute = static_cast<unsigned int>(utc.tm_min);
  fix.timesync.second = static_cast<unsigned int>(utc.tm_sec);
  fix.timesync.centisecond = 0;
  fix.time_valid = true;

  double number = 0;
  if (parseNumber(root, "altitude", number)) {
    fix.gps.altitude = number;
    fix.altitude_valid = true;
  }
  if (parseNumber(root, "accuracy", number)) {
    if ((number < 0) || (number > static_cast<double>(FLT_MAX))) {
      cJSON_Delete(root);
      publishError("location accuracy is invalid");
      return;
    }
    fix.accuracy_m = static_cast<float>(number);
    fix.accuracy_valid = true;
  }
  if (parseNumber(root, "satellites", number)) {
    fix.gps.satellites = static_cast<unsigned int>(std::clamp(number, 0.0, 255.0));
  }

  cJSON_Delete(root);
  if (!GPS::getInstance().setExternalFix(fix)) {
    publishError("location fix rejected");
    return;
  }

  m_HaveExternalLocation = true;
  ESP_LOGI(MQTT_LOG_TAG, "Accepted external GPS fix.");
}

void MQTT::attachOTAHandler(OTA::Command::Handler *handler) {
  m_OTAHandler = handler;
  m_OTAStatusPayload.clear();
  m_OTAStatusRevision = 0;
}

void MQTT::setOTABootReport(const OTA::BootReport &report) {
  m_OTABootReport = report;
}

void MQTT::handleOTA(const queued_event_t &event) {
  if (m_OTAHandler == nullptr) {
    publishOTAUnavailable(event);
    return;
  }

  OTA::Command::Meta meta;
  meta.retained = event.retain;
  meta.duplicate = event.dup;

  const OTA::Command::Handler::Result result =
      m_OTAHandler->onMessage(meta, event.data, static_cast<size_t>(event.data_len));
  if (result.refusal != OTA::Refusal::None) {
    const std::string message = std::string("ota ")
                                + OTA::actionName(m_OTAHandler->status().command)
                                + " refused: " + OTA::refusalName(result.refusal);
    publishError(message);
  }
  publishOTAStatus();
}

void MQTT::publishOTAStatus(void) {
  if (m_OTAHandler == nullptr) {
    return;
  }

  const OTA::Status status = m_OTAHandler->status();
  // Keep the console's copy current even with the broker down, so `ota status`
  // can report a transfer that continued through an outage.
  OTA::StatusStore::getInstance().set(status);

  if (!m_Connected.load()) {
    return;
  }

  const std::string payload = OTA::statusJson(status);
  const uint32_t revision = m_OTAHandler->revision();
  if ((payload == m_OTAStatusPayload) && (revision == m_OTAStatusRevision)) {
    return;
  }

  // A final result is retained; live progress is not. The handler also marks
  // the first checking record of a new update retained, which replaces the
  // previous retained result instead of leaving it on the broker.
  if (!publish(m_OTAStatusTopic, payload, 1, m_OTAHandler->statusRetained())) {
    return;
  }
  m_OTAStatusPayload = payload;
  m_OTAStatusRevision = revision;
}

void MQTT::publishOTAUnavailable(const queued_event_t &event) {
  // Name the command that was refused, the same way the handler path does, so
  // a `status` or `abort` is not reported as a refused update.
  OTA::Command::Request request;
  const OTA::Action action =
      OTA::Command::parseRequest(event.data, static_cast<size_t>(event.data_len), request)
          ? request.action
          : OTA::Action::None;
  OTA::Status status;
  status.reason = OTA::Refusal::TransportUnavailable;
  status.outcome = OTA::Outcome::Refused;
  status.command = action;
  std::snprintf(status.installedVersion, sizeof(status.installedVersion), "%s", FURBLE_VERSION);
  status.boot = m_OTABootReport;
  OTA::StatusStore::getInstance().set(status);

  const std::string payload = OTA::statusJson(status);
  if (payload == m_OTAStatusPayload) {
    return;
  }
  if (publish(m_OTAStatusTopic, payload, 1, false)) {
    m_OTAStatusPayload = payload;
    m_OTAStatusRevision = 0;
  }
  publishError(std::string("ota ") + OTA::actionName(action)
               + " refused: " + OTA::refusalName(OTA::Refusal::TransportUnavailable));
}

OTA::Conditions MQTT::OTAContext::conditions(void) {
  OTA::Conditions conditions;

  const Control &control = Control::getInstance();
  conditions.cameraSessionActive = control.getState() != Control::STATE_IDLE;
  conditions.intervalometerRunning = UI::getIntervalometerState() != 0;
  conditions.linkReady = m_Owner.m_Connected.load() && m_Owner.networkReady();

  auto &platform = Platform::getInstance();
  const Platform::battery_caps_t caps = platform.getBatteryCaps();
  conditions.batteryKnown = caps.level;
  conditions.batteryPercent = platform.readBattery().level;

  // External power from a VBUS measurement, never from `caps.charging`. That
  // field is the board's *capability*, true on every board that can report a
  // charge state, so reading it here exempted the 30 percent floor on the
  // StickS3, the Core2 and the Tough. The charge flag is no better: M5Unified
  // maps a failed charge-status read to "charging". `getBatteryStatus()` reports
  // 0 where the board cannot sense VBUS, so those boards keep the floor.
  int16_t vbus = platform.getBatteryStatus().vbus;
  if (vbus == 0) {
    // The first transaction after the PMIC idle sleep only wakes it, so a zero
    // reading is retried once. A zero that survives the retry reads as battery
    // power, which is the safe direction for a multi-megabyte flash write.
    vbus = platform.getBatteryStatus().vbus;
  }
  conditions.charging = OTA::externalPowerPresent(vbus);

  // No partition read is linked in this build. The HTTPS adapter checks the
  // real inactive slot capacity when it opens the image, so this stays true
  // until the composition supplies a partition-backed answer.
  conditions.slotAvailable = true;
  return conditions;
}

const char *MQTT::OTAContext::installedVersion(void) {
  return FURBLE_VERSION;
}

OTA::BootReport MQTT::OTAContext::bootReport(void) {
  return m_Owner.m_OTABootReport;
}

bool MQTT::sendCommand(Control::cmd_t command) {
  auto &control = Control::getInstance();
  if (control.getState() != Control::STATE_ACTIVE) {
    return false;
  }

  return control.sendCommand(command) == pdTRUE;
}

bool MQTT::sendHold(uint32_t duration_ms) {
  if (m_ShutterReleasePending || m_FocusReleasePending) {
    return false;
  }
  releaseHold();
  if (m_ShutterReleasePending || m_FocusReleasePending
      || !sendCommand(Control::CMD_SHUTTER_PRESS)) {
    return false;
  }

  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_HoldActive = true;
    m_HoldDeadlineMs = nowMs() + std::max<uint32_t>(duration_ms, 1);
  }
  m_ShutterOwned = true;

  if (m_HoldTimer == nullptr) {
    releaseHold();
    return false;
  }

  esp_timer_stop(m_HoldTimer);
  const esp_err_t err =
      esp_timer_start_once(m_HoldTimer, std::max<uint32_t>(duration_ms, 1) * 1000ULL);
  if (err != ESP_OK) {
    releaseHold();
    return false;
  }

  publishShutter("held");
  return true;
}

void MQTT::holdTimerCallback(void *arg) {
  // Timer callbacks do not touch MQTT state. The owner checks the deadline;
  // no callback event is queued, so a full MQTT queue cannot strand a hold.
  auto *mqtt = static_cast<MQTT *>(arg);
  if (mqtt != nullptr) {
    xTaskNotifyGive(mqtt->m_Task);
  }
}

void MQTT::releaseHold(void) {
  bool active = false;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    active = m_HoldActive;
    m_HoldActive = false;
    m_HoldDeadlineMs = 0;
  }

  if (m_HoldTimer != nullptr) {
    esp_timer_stop(m_HoldTimer);
  }
  if (active) {
    if (sendCommand(Control::CMD_SHUTTER_RELEASE)) {
      m_ShutterReleasePending = false;
      m_ShutterOwned = false;
      publishShutter("idle");
    } else {
      m_ShutterReleasePending = true;
    }
  }
}

void MQTT::releaseOwnedActuators(void) {
  releaseHold();
  stopInterval();
  if (m_ShutterOwned) {
    if (sendCommand(Control::CMD_SHUTTER_RELEASE)) {
      m_ShutterReleasePending = false;
      m_ShutterOwned = false;
    } else {
      m_ShutterReleasePending = true;
    }
  }
  if (m_FocusOwned) {
    if (sendCommand(Control::CMD_FOCUS_RELEASE)) {
      m_FocusReleasePending = false;
      m_FocusOwned = false;
    } else {
      m_FocusReleasePending = true;
    }
  }
}

void MQTT::startInterval(void) {
  if (m_ShutterReleasePending || m_FocusReleasePending) {
    publishError("interval start rejected: actuator release pending");
    return;
  }
  auto &control = Control::getInstance();
  if (control.getState() != Control::STATE_ACTIVE) {
    publishError("interval start rejected: no camera connected");
    return;
  }

  interval_t settings = Settings::load<Settings::INTERVAL>();
  const uint32_t total =
      settings.count.unit == SpinValue::UNIT_INF ? UINT32_MAX : settings.count.value;
  if (total == 0) {
    publishError("interval count is zero");
    return;
  }
  if (m_IntervalTimer == nullptr) {
    publishError("interval timer unavailable");
    return;
  }

  stopInterval();
  if (m_ShutterReleasePending || m_FocusReleasePending) {
    publishError("interval start rejected: actuator release pending");
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_IntervalRunning = true;
    m_IntervalPhase = interval_phase_t::WAIT;
    m_IntervalRemaining = total;
    m_IntervalTotal = total;
  }

  scheduleInterval(intervalMilliseconds(settings.wait));
  publishInterval(true);
}

void MQTT::stopInterval(void) {
  bool was_running = false;
  bool shutter_open = false;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    was_running = m_IntervalRunning;
    shutter_open = m_IntervalPhase == interval_phase_t::SHUTTER;
    m_IntervalRunning = false;
    m_IntervalPhase = interval_phase_t::WAIT;
    m_IntervalRemaining = 0;
    m_IntervalTotal = 0;
    m_IntervalNextMs = 0;
  }

  if (m_IntervalTimer != nullptr) {
    esp_timer_stop(m_IntervalTimer);
  }
  if (was_running && shutter_open) {
    if (sendCommand(Control::CMD_SHUTTER_RELEASE)) {
      m_ShutterReleasePending = false;
      m_ShutterOwned = false;
    } else {
      m_ShutterReleasePending = true;
    }
  }
  if (was_running) {
    publishInterval(true);
  }
}

void MQTT::scheduleInterval(uint32_t delay_ms) {
  if (m_IntervalTimer == nullptr) {
    return;
  }

  const uint32_t delay = std::max<uint32_t>(delay_ms, 1);
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    m_IntervalNextMs = nowMs() + delay;
  }
  esp_timer_stop(m_IntervalTimer);
  // Only the wake is lost on failure: the owner loop waits for
  // m_IntervalNextMs itself.
  (void)esp_timer_start_once(m_IntervalTimer, static_cast<uint64_t>(delay) * 1000ULL);
}

void MQTT::intervalTimerCallback(void *arg) {
  // Timer callbacks do not touch MQTT state. Interval state is deadline driven
  // in processDueTimers(), avoiding dropped timer queue events.
  auto *mqtt = static_cast<MQTT *>(arg);
  if (mqtt != nullptr) {
    xTaskNotifyGive(mqtt->m_Task);
  }
}

void MQTT::intervalStep(void) {
  interval_phase_t phase;
  uint32_t remaining;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_IntervalRunning) {
      return;
    }
    phase = m_IntervalPhase;
    remaining = m_IntervalRemaining;
  }

  interval_t settings = Settings::load<Settings::INTERVAL>();

  if (phase == interval_phase_t::WAIT) {
    if (!sendCommand(Control::CMD_SHUTTER_PRESS)) {
      publishError("interval shutter press rejected");
      stopInterval();
      return;
    }
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      m_IntervalPhase = interval_phase_t::SHUTTER;
    }
    m_ShutterOwned = true;
    scheduleInterval(intervalMilliseconds(settings.shutter));
  } else {
    if (!sendCommand(Control::CMD_SHUTTER_RELEASE)) {
      publishError("interval shutter release rejected");
      stopInterval();
      return;
    }
    m_ShutterOwned = false;
    {
      const std::lock_guard<std::mutex> lock(m_Mutex);
      m_IntervalPhase = interval_phase_t::WAIT;
    }
    if ((remaining != UINT32_MAX) && (remaining <= 1)) {
      stopInterval();
    } else {
      {
        const std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_IntervalRemaining != UINT32_MAX) {
          m_IntervalRemaining--;
        }
        m_IntervalPhase = interval_phase_t::WAIT;
      }
      scheduleInterval(addMilliseconds(intervalMilliseconds(settings.delay),
                                       intervalMilliseconds(settings.wait)));
    }
  }
  publishInterval(true);
}

bool MQTT::publish(const std::string &topic,
                   const std::string &payload,
                   int qos,
                   bool retain,
                   int *message_id) {
  if (!m_Connected.load()) {
    return false;
  }

  esp_mqtt_client_handle_t client = m_Client;
  if (client == nullptr) {
    return false;
  }

  const int queued_message_id = esp_mqtt_client_enqueue(
      client, topic.c_str(), payload.c_str(), static_cast<int>(payload.size()), qos, retain, true);
  if (queued_message_id < 0) {
    ESP_LOGW(MQTT_LOG_TAG, "MQTT enqueue failed for %s.", topic.c_str());
    return false;
  }
  if (message_id != nullptr) {
    *message_id = queued_message_id;
  }
  return true;
}

void MQTT::publishError(const std::string &message) {
  publish(m_ErrorTopic, message, 1, false);
  ESP_LOGW(MQTT_LOG_TAG, "%s", message.c_str());
}

void MQTT::publishState(bool force) {
  (void)force;
  publishCameras(true);
  publishBattery(true);
  publishGPS(true);
  publishInterval(true);
}

void MQTT::publishCameras(bool force) {
  const uint64_t now = nowMs();
  if (!force && ((now - m_LastCamerasSampleMs) < CAMERAS_PERIOD_MS)) {
    return;
  }
  m_LastCamerasSampleMs = now;

  const auto cameras = CameraList::savedSnapshot();
  const std::string payload = makeCamerasPayload(cameras);
  const bool changed = force || (payload != m_LastCamerasPayload);
  if (changed) {
    if (publish(m_CamerasTopic, payload, 1, true)) {
      m_LastCamerasPayload = payload;
    }
  }

  if (!changed) {
    return;
  }

  auto &control = Control::getInstance();
  for (const auto &camera : cameras) {
    const uint8_t cameraId = CameraList::getCameraId(camera.get());
    if (cameraId == CameraListProtocol::INDEX_ID_INVALID) {
      continue;
    }
    int8_t cachedRssi = 0;
    const bool target = control.getTargetState(camera.get(), cachedRssi);
    Control::target_status_t status = {
        std::to_string(cameraId),
        camera->getName(),
        camera->getType(),
        target && camera->isConnected(),
        static_cast<uint8_t>(target ? camera->getConnectProgress() : 0),
        static_cast<int16_t>(cachedRssi)};
    publish(m_RootTopic + "/camera/" + status.id + "/state",
            makeCameraStatePayload(status, camera.get()), 1, true);
  }
}

void MQTT::publishBattery(bool force) {
  const uint64_t now = nowMs();
  if (!force && ((now - m_LastBatterySampleMs) < 1000)) {
    return;
  }

  const Platform::battery_t battery = Platform::getInstance().readBattery();
  const std::string payload = makeBatteryPayload(battery);
  const bool charging_changed = !m_HaveBatterySample || (battery.charging != m_LastCharging);
  const bool due = (now - m_LastBatteryMs) >= BATTERY_PERIOD_MS;
  if (force || charging_changed || due) {
    if (publish(m_BatteryTopic, payload, 0, true)) {
      m_LastBatteryMs = now;
    }
  }
  m_LastBatterySampleMs = now;
  m_LastCharging = battery.charging;
  m_HaveBatterySample = true;
}

void MQTT::publishGPS(bool force) {
  if (!Settings::load<Settings::GPS>() && !m_HaveExternalLocation) {
    return;
  }

  GPS::external_fix_t fix = {};
  if (!GPS::getInstance().getCurrentFix(fix)) {
    return;
  }

  const uint64_t now = nowMs();
  if (!force && ((now - m_LastGPSMs) < GPS_PERIOD_MS)) {
    return;
  }
  const std::string payload = makeGPSPayload();
  if (payload.empty()) {
    return;
  }
  if (force || (payload != m_LastGPSPayload)) {
    if (publish(m_GPSTopic, payload, 0, false)) {
      m_LastGPSPayload = payload;
      m_LastGPSMs = now;
    }
  } else {
    m_LastGPSMs = now;
  }
}

void MQTT::publishInterval(bool force) {
  const std::string payload = makeIntervalPayload();
  if (force || (payload != m_LastIntervalPayload)) {
    if (publish(m_IntervalTopic, payload, 1, false)) {
      m_LastIntervalPayload = payload;
    }
  }
}

void MQTT::publishShutter(const std::string &state) {
  publish(m_ShutterTopic, state, 1, true);
}

std::string MQTT::makeCamerasPayload(const std::vector<std::shared_ptr<Camera>> &cameras) const {
  cJSON *root = cJSON_CreateArray();
  if (root == nullptr) {
    return "[]";
  }

  auto &control = Control::getInstance();
  for (const auto &camera : cameras) {
    const uint8_t cameraId = CameraList::getCameraId(camera.get());
    if (cameraId == CameraListProtocol::INDEX_ID_INVALID) {
      continue;
    }
    int8_t cachedRssi = 0;
    const bool target = control.getTargetState(camera.get(), cachedRssi);
    const bool connected = target && camera->isConnected();
    const uint8_t progress = target ? camera->getConnectProgress() : 0;
    const std::string id = std::to_string(cameraId);

    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "id", id.c_str());
    cJSON_AddStringToObject(item, "name", camera->getName().c_str());
    cJSON_AddStringToObject(item, "type", typeName(camera->getType()).c_str());
    cJSON_AddBoolToObject(item, "connected", connected);
    cJSON_AddNumberToObject(item, "progress", progress);
    cJSON_AddNumberToObject(item, "rssi", rssiBucket(cachedRssi));
    cJSON_AddItemToArray(root, item);
  }

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  return payload;
}

std::string MQTT::makeCameraStatePayload(const Control::target_status_t &status,
                                         const Camera *camera) const {
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    return "{}";
  }

  cJSON_AddStringToObject(root, "id", status.id.c_str());
  cJSON_AddStringToObject(root, "name", status.name.c_str());
  cJSON_AddStringToObject(root, "type", typeName(status.type).c_str());
  cJSON_AddBoolToObject(root, "connected", status.connected);
  cJSON_AddNumberToObject(root, "progress", status.progress);
  cJSON_AddStringToObject(
      root, "state",
      status.connected ? "connected" : (status.progress > 0 ? "connecting" : "disconnected"));
  cJSON_AddNumberToObject(root, "rssi", rssiBucket(status.rssi));
  if (camera != nullptr) {
    cJSON_AddBoolToObject(root, "active", camera->isActive());
  }

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  return payload;
}

std::string MQTT::makeBatteryPayload(const Platform::battery_t &battery) const {
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    return "{}";
  }

  cJSON_AddNumberToObject(root, "level", battery.level);
  cJSON_AddNumberToObject(root, "voltage", battery.voltage);
  cJSON_AddNumberToObject(root, "current", battery.current);
  cJSON_AddBoolToObject(root, "charging", battery.charging);

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  return payload;
}

std::string MQTT::makeGPSPayload(void) const {
  GPS::external_fix_t fix = {};
  if (!GPS::getInstance().getCurrentFix(fix)) {
    return {};
  }

  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    return "{}";
  }

  const GPS::source_t source = GPS::getInstance().getSource();
  cJSON_AddBoolToObject(root, "fix", fix.position_valid);
  cJSON_AddStringToObject(root, "source", source == GPS::SOURCE_COMPANION ? "external" : "uart");
  cJSON_AddNumberToObject(root, "satellites", fix.gps.satellites);
  cJSON_AddNumberToObject(root, "latitude", fix.gps.latitude);
  cJSON_AddNumberToObject(root, "longitude", fix.gps.longitude);
  cJSON_AddNumberToObject(root, "age", fix.age_ms);
  if (fix.altitude_valid) {
    cJSON_AddNumberToObject(root, "altitude", fix.gps.altitude);
  }
  if (fix.accuracy_valid) {
    cJSON_AddNumberToObject(root, "accuracy", fix.accuracy_m);
  }

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  return payload;
}

std::string MQTT::makeIntervalPayload(void) const {
  bool running;
  uint32_t remaining;
  uint32_t total;
  uint64_t next;
  {
    const std::lock_guard<std::mutex> lock(m_Mutex);
    running = m_IntervalRunning;
    remaining = m_IntervalRemaining;
    total = m_IntervalTotal;
    next = m_IntervalNextMs;
  }

  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    return "{}";
  }

  const uint64_t now = nowMs();
  const uint64_t next_ms = (next > now) ? (next - now) : 0;
  cJSON_AddBoolToObject(root, "running", running);
  cJSON_AddNumberToObject(root, "remaining", remaining);
  cJSON_AddNumberToObject(root, "total", total);
  cJSON_AddNumberToObject(root, "next_ms", next_ms);

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  return payload;
}

std::string MQTT::jsonString(const void *object) {
  const auto *json = static_cast<const cJSON *>(object);
  char *text = cJSON_PrintUnformatted(json);
  if (text == nullptr) {
    return {};
  }

  std::string result(text);
  cJSON_free(text);
  return result;
}

std::string MQTT::trimTopic(const std::string &topic) {
  std::string value = trimWhitespace(topic);
  while (!value.empty() && (value.front() == '/')) {
    value.erase(value.begin());
  }
  while (!value.empty() && (value.back() == '/')) {
    value.pop_back();
  }
  return value;
}

std::string MQTT::typeName(Camera::Type type) {
  switch (type) {
    case Camera::Type::FUJIFILM_BASIC:
      return "fujifilm_basic";
    case Camera::Type::CANON_EOS_SMART:
      return "canon_eos_smart";
    case Camera::Type::CANON_EOS_REMOTE:
      return "canon_eos_remote";
    case Camera::Type::MOBILE_DEVICE:
      return "mobile_device";
    case Camera::Type::FAUXNY:
      return "fauxny";
    case Camera::Type::NIKON:
      return "nikon";
    case Camera::Type::SONY:
      return "sony";
    case Camera::Type::FUJIFILM_SECURE:
      return "fujifilm_secure";
    case Camera::Type::RICOH:
      return "ricoh";
    case Camera::Type::PANASONIC_LUMIX:
      return "panasonic_lumix";
    case Camera::Type::DJI_OSMO:
      return "dji_osmo";
  }
  return "unknown";
}

void MQTT::publishDiscoveryDevice(const std::string &topic,
                                  const std::string &device_id,
                                  const std::string &name,
                                  const std::string &via_device,
                                  cJSON *components) {
  if (components == nullptr) {
    return;
  }

  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    cJSON_Delete(components);
    return;
  }

  addDevice(root, device_id, name, via_device);
  addOrigin(root);
  // The root owns the component object now. This avoids serialising the
  // components and parsing them back into a second tree, which was the largest
  // transient allocation on the Home Assistant discovery path.
  cJSON_AddItemToObject(root, "cmps", components);

  const std::string payload = jsonString(root);
  cJSON_Delete(root);
  publish(topic, payload, 1, true);
}

void MQTT::publishDiscovery(void) {
  if (!m_HomeAssistantCached.load()) {
    return;
  }

  const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const auto gate = MQTTMemory::discoveryGate(freeBytes, largest);
  if (!gate.open) {
    // Discovery is optional. Keep the broker session and the command path
    // alive, and skip only the retained Home Assistant records.
    ESP_LOGW(MQTT_LOG_TAG, FURBLE_MQTT_DISCOVERY_GATE_LOG, static_cast<unsigned>(gate.freeBytes),
             static_cast<unsigned>(gate.largestBlock), static_cast<unsigned>(gate.freeFloor),
             static_cast<unsigned>(gate.largestFloor));
    return;
  }

  const std::string hub_id = "furble_" + m_ID;
  cJSON *hub_components = cJSON_CreateObject();
  if (hub_components == nullptr) {
    return;
  }

  auto addHubButton = [&](const char *key, const char *name, const std::string &command_topic,
                          const char *payload_press) {
    cJSON *component = cJSON_AddObjectToObject(hub_components, key);
    cJSON_AddStringToObject(component, "p", "button");
    cJSON_AddStringToObject(component, "name", name);
    addUniqueID(component, hub_id, key);
    cJSON_AddStringToObject(component, "command_topic", command_topic.c_str());
    cJSON_AddStringToObject(component, "payload_press", payload_press);
    addAvailability(component, m_StatusTopic);
  };

  addHubButton("shutter", "Shutter", m_ShutterCommandTopic, "hold 200");
  addHubButton("focus", "Focus", m_FocusCommandTopic, "press");

  cJSON *interval = cJSON_AddObjectToObject(hub_components, "interval");
  cJSON_AddStringToObject(interval, "p", "switch");
  cJSON_AddStringToObject(interval, "name", "Intervalometer");
  addUniqueID(interval, hub_id, "interval");
  cJSON_AddStringToObject(interval, "command_topic", m_IntervalCommandTopic.c_str());
  cJSON_AddStringToObject(interval, "state_topic", m_IntervalTopic.c_str());
  cJSON_AddStringToObject(interval, "payload_on", "start");
  cJSON_AddStringToObject(interval, "payload_off", "stop");
  cJSON_AddStringToObject(interval, "state_on", "true");
  cJSON_AddStringToObject(interval, "state_off", "false");
  cJSON_AddStringToObject(interval, "value_template", "{{ value_json.running }}");
  addAvailability(interval, m_StatusTopic);

  cJSON *battery = cJSON_AddObjectToObject(hub_components, "battery");
  cJSON_AddStringToObject(battery, "p", "sensor");
  cJSON_AddStringToObject(battery, "name", "Battery");
  addUniqueID(battery, hub_id, "battery");
  cJSON_AddStringToObject(battery, "state_topic", m_BatteryTopic.c_str());
  cJSON_AddStringToObject(battery, "value_template", "{{ value_json.level }}");
  cJSON_AddStringToObject(battery, "device_class", "battery");
  cJSON_AddStringToObject(battery, "unit_of_measurement", "%");
  cJSON_AddStringToObject(battery, "state_class", "measurement");
  addAvailability(battery, m_StatusTopic);

  cJSON *camera_count = cJSON_AddObjectToObject(hub_components, "cameras");
  cJSON_AddStringToObject(camera_count, "p", "sensor");
  cJSON_AddStringToObject(camera_count, "name", "Connected cameras");
  addUniqueID(camera_count, hub_id, "cameras");
  cJSON_AddStringToObject(camera_count, "state_topic", m_CamerasTopic.c_str());
  cJSON_AddStringToObject(
      camera_count, "value_template",
      "{{ value_json | selectattr('connected', 'equalto', true) | list | count }}");
  cJSON_AddStringToObject(camera_count, "state_class", "measurement");
  addAvailability(camera_count, m_StatusTopic);

  cJSON *camera_connected = cJSON_AddObjectToObject(hub_components, "camera_connected");
  cJSON_AddStringToObject(camera_connected, "p", "binary_sensor");
  cJSON_AddStringToObject(camera_connected, "name", "Camera connected");
  addUniqueID(camera_connected, hub_id, "camera_connected");
  cJSON_AddStringToObject(camera_connected, "state_topic", m_CamerasTopic.c_str());
  cJSON_AddStringToObject(camera_connected, "value_template",
                          "{{ 'ON' if (value_json | selectattr('connected', 'equalto', true) | "
                          "list | count) > 0 else 'OFF' }}");
  cJSON_AddStringToObject(camera_connected, "payload_on", "ON");
  cJSON_AddStringToObject(camera_connected, "payload_off", "OFF");
  cJSON_AddStringToObject(camera_connected, "device_class", "connectivity");
  addAvailability(camera_connected, m_StatusTopic);

  cJSON *voltage = cJSON_AddObjectToObject(hub_components, "voltage");
  cJSON_AddStringToObject(voltage, "p", "sensor");
  cJSON_AddStringToObject(voltage, "name", "Battery voltage");
  addUniqueID(voltage, hub_id, "voltage");
  cJSON_AddStringToObject(voltage, "state_topic", m_BatteryTopic.c_str());
  cJSON_AddStringToObject(voltage, "value_template", "{{ value_json.voltage }}");
  cJSON_AddStringToObject(voltage, "unit_of_measurement", "mV");
  cJSON_AddStringToObject(voltage, "state_class", "measurement");
  cJSON_AddStringToObject(voltage, "entity_category", "diagnostic");
  addAvailability(voltage, m_StatusTopic);

  cJSON *gps = cJSON_AddObjectToObject(hub_components, "gps");
  cJSON_AddStringToObject(gps, "p", "device_tracker");
  cJSON_AddStringToObject(gps, "name", "GPS");
  addUniqueID(gps, hub_id, "gps");
  cJSON_AddStringToObject(gps, "state_topic", m_GPSTopic.c_str());
  cJSON_AddStringToObject(gps, "value_template",
                          "{{ value_json.latitude }},{{ value_json.longitude }}");
  cJSON_AddStringToObject(gps, "json_attributes_topic", m_GPSTopic.c_str());
  cJSON_AddStringToObject(gps, "source_type", "gps");
  addAvailability(gps, m_StatusTopic);

  publishDiscoveryDevice(m_HomeAssistantTopic, hub_id, "furble " + m_ID, {}, hub_components);

  std::vector<std::string> current_ids;
  const auto cameras = CameraList::savedSnapshot();
  for (const auto &camera : cameras) {
    const uint8_t cameraId = CameraList::getCameraId(camera.get());
    if (cameraId == CameraListProtocol::INDEX_ID_INVALID) {
      continue;
    }
    const std::string camera_id = std::to_string(cameraId);
    std::string device_id = hub_id;
    device_id.append("_").append(camera_id);
    cJSON *components = cJSON_CreateObject();
    if (components == nullptr) {
      continue;
    }

    const std::string camera_state_topic = m_RootTopic + "/camera/" + camera_id + "/state";
    cJSON *connect = cJSON_AddObjectToObject(components, "connect");
    cJSON_AddStringToObject(connect, "p", "button");
    cJSON_AddStringToObject(connect, "name", "Connect");
    addUniqueID(connect, device_id, "connect");
    cJSON_AddStringToObject(connect, "command_topic", m_ConnectCommandTopic.c_str());
    cJSON_AddStringToObject(connect, "payload_press", camera_id.c_str());
    addCameraAvailability(connect, m_StatusTopic, camera_state_topic);

    cJSON *connected = cJSON_AddObjectToObject(components, "connected");
    cJSON_AddStringToObject(connected, "p", "binary_sensor");
    cJSON_AddStringToObject(connected, "name", "Connected");
    addUniqueID(connected, device_id, "connected");
    cJSON_AddStringToObject(connected, "state_topic", camera_state_topic.c_str());
    cJSON_AddStringToObject(connected, "value_template",
                            "{{ 'ON' if value_json.connected else 'OFF' }}");
    cJSON_AddStringToObject(connected, "payload_on", "ON");
    cJSON_AddStringToObject(connected, "payload_off", "OFF");
    cJSON_AddStringToObject(connected, "device_class", "connectivity");
    addCameraAvailability(connected, m_StatusTopic, camera_state_topic);

    cJSON *rssi = cJSON_AddObjectToObject(components, "rssi");
    cJSON_AddStringToObject(rssi, "p", "sensor");
    cJSON_AddStringToObject(rssi, "name", "Link RSSI");
    addUniqueID(rssi, device_id, "rssi");
    cJSON_AddStringToObject(rssi, "state_topic", camera_state_topic.c_str());
    cJSON_AddStringToObject(rssi, "value_template", "{{ value_json.rssi }}");
    cJSON_AddStringToObject(rssi, "device_class", "signal_strength");
    cJSON_AddStringToObject(rssi, "unit_of_measurement", "dBm");
    cJSON_AddStringToObject(rssi, "state_class", "measurement");
    cJSON_AddStringToObject(rssi, "entity_category", "diagnostic");
    addCameraAvailability(rssi, m_StatusTopic, camera_state_topic);

    const std::string topic = "homeassistant/device/" + device_id + "/config";
    publishDiscoveryDevice(topic, device_id, camera->getName(), hub_id, components);
    current_ids.push_back(device_id);
  }

  for (const auto &old_id : m_DiscoveredCameraIDs) {
    if (std::find(current_ids.begin(), current_ids.end(), old_id) == current_ids.end()) {
      publish("homeassistant/device/" + old_id + "/config", {}, 1, true);
    }
  }
  m_DiscoveredCameraIDs = std::move(current_ids);
}

void MQTT::clearDiscoveryRecords(void) {
  publish(m_HomeAssistantTopic, {}, 1, true);
  for (const auto &camera_id : m_DiscoveredCameraIDs) {
    publish("homeassistant/device/" + camera_id + "/config", {}, 1, true);
  }
  m_DiscoveredCameraIDs.clear();
}

}  // namespace Furble

#endif  // defined(FURBLE_MQTT) && FURBLE_MQTT
