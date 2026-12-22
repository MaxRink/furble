#include "FurbleOTABoot.h"

#include <cstdint>

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>

#include <NimBLEDevice.h>
#include <Preferences.h>

#include "FurbleControl.h"
#include "FurbleMemoryPressure.h"
#include "FurbleOTA.h"
#include "FurblePlatform.h"
#include "FurbleTypes.h"

#if defined(ESP_PLATFORM)
#include <sdkconfig.h>
// The policy reads a NEW running image as unexpected. That holds only while the
// bootloader moves NEW to PENDING_VERIFY on the first boot, so a profile that
// turns rollback off must also revisit the policy.
#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)
#error "OTA boot health expects CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE"
#endif
#endif

namespace Furble {
namespace OTABoot {

namespace {

constexpr const char *LOG_TAG = "ota_boot";

// The 60 s window outlives the 45 s StickS3 PM1 watchdog on purpose. The
// watchdog is fed by Platform::update() in the same loop pass that calls
// service(), so it never fires on a boot that can still pass the check, and a
// wedged loop it does reset is a reset of a pending image, which the
// bootloader rolls back (bootloader_utility.c, PENDING_VERIFY to ABORTED).

// Main task only: app_main arms it and the UI or headless loop polls it.
OTA::BootMonitor s_Monitor;
OTA::BootHealth s_Probes;
uint32_t s_ControlBeat = 0;
uint32_t s_LastControlProgressMs = 0;

uint32_t elapsedMs(void) {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

OTA::SlotRead readRunningSlot(uint32_t &state) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t raw = ESP_OTA_IMG_UNDEFINED;
  const esp_err_t err =
      (running == nullptr) ? ESP_ERR_INVALID_ARG : esp_ota_get_state_partition(running, &raw);
  state = static_cast<uint32_t>(raw);
  switch (err) {
    case ESP_OK:
      return OTA::SlotRead::Ok;
    case ESP_ERR_NOT_SUPPORTED:
      return OTA::SlotRead::NotOta;
    case ESP_ERR_NOT_FOUND:
      return OTA::SlotRead::NoRecord;
    default:
      return OTA::SlotRead::Failed;
  }
}

void act(const OTA::BootDecision &decision) {
  switch (decision.action) {
    case OTA::BootAction::NoAction:
      if (decision.failure == OTA::BootFailure::NotPending) {
        ESP_LOGI(LOG_TAG, "running image is not pending verification");
      } else {
        ESP_LOGW(LOG_TAG, "rollback state unusable (%s), leaving otadata untouched",
                 OTA::bootFailureName(decision.failure));
      }
      return;
    case OTA::BootAction::WaitForHealth:
      return;
    case OTA::BootAction::MarkValid:
    {
      const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
      if (err == ESP_OK) {
        ESP_LOGI(LOG_TAG, "pending image passed the health check, marked valid");
      } else {
        ESP_LOGE(LOG_TAG, "mark valid failed: %s (0x%x), the next reset rolls back",
                 esp_err_to_name(err), static_cast<unsigned>(err));
      }
      return;
    }
    case OTA::BootAction::MarkInvalidRollbackAndReboot:
    {
      // Log the gate first so the reason reaches the console before the reset.
      ESP_LOGE(LOG_TAG, "pending image failed the %s gate, rolling back",
               OTA::bootFailureName(decision.failure));
      const esp_err_t err = esp_ota_mark_app_invalid_rollback();
      if (err != ESP_OK) {
        // The image stays PENDING_VERIFY. The next reset marks it ABORTED and
        // the bootloader falls back to the other slot if it holds an image.
        ESP_LOGE(LOG_TAG,
                 "rollback refused: %s (0x%x), image stays pending until the next reset aborts it",
                 esp_err_to_name(err), static_cast<unsigned>(err));
        return;
      }
      // esp_ota_mark_app_invalid_rollback() selects the previous slot without
      // rebooting, so the restart keeps the camera teardown and the watchdog
      // disarm that every furble restart takes.
      Platform::getInstance().restart();
      return;
    }
  }
}

}  // namespace

void arm(void) {
  uint32_t raw = 0;
  const OTA::SlotRead read = readRunningSlot(raw);
  s_Monitor = OTA::BootMonitor(OTA::rollbackStateFromSlotRead(read, raw));

  // Settings::init() aborts when NVS cannot open, so this proves the furble
  // namespace still reads back after the rest of boot.
  Preferences prefs;
  s_Probes.nvsReady = prefs.begin(FURBLE_STR, true);
  prefs.end();
  // Platform::init() returns only after getInstance() finished M5.begin().
  s_Probes.platformReady = true;
  // The governor's RED floor keeps room for one camera connect (plan 314).
  s_Probes.heapFloor = MemoryPressure::ENTER[MemoryPressure::RED].freeBytes;
  s_Probes.largestBlockFloor = MemoryPressure::ENTER[MemoryPressure::RED].largestBlock;
  s_ControlBeat = Control::getInstance().heartbeat();
  s_LastControlProgressMs = elapsedMs();
}

void service(void) {
  if (s_Monitor.settled()) {
    return;
  }
  s_Monitor.countServiceTick();
  OTA::BootHealth probes = s_Probes;
  probes.bleReady = NimBLEDevice::isInitialized();
  // The beat has to move recently, not merely once since arm(): a control task
  // that ran a pass and then wedged must not pass the gate at the 20 s soak.
  const uint32_t now = elapsedMs();
  const uint32_t controlBeat = Control::getInstance().heartbeat();
  if (controlBeat != s_ControlBeat) {
    s_ControlBeat = controlBeat;
    s_LastControlProgressMs = now;
  }
  // A Camera::connect() attempt blocks the control pass for its bounded
  // timeout, so the task being inside one is liveness, not a stall.
  probes.controlReady = OTA::BootHealth::controlProgressRecent(now, s_LastControlProgressMs)
                        || Control::getInstance().connectInProgress();
  probes.freeHeap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  probes.largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  act(s_Monitor.poll(probes, elapsedMs()));
}

}  // namespace OTABoot
}  // namespace Furble
