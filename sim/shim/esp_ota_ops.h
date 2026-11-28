#ifndef FURBLE_SIM_ESP_OTA_OPS_H
#define FURBLE_SIM_ESP_OTA_OPS_H

// The four app_update calls the OTA boot health check makes, answered by the
// OTA slot model in sim/hardware_model.cpp. The values match
// components/app_update/include/esp_ota_ops.h and esp_flash_partitions.h of
// the pinned ESP-IDF 5.5.3, so src/FurbleOTA.cpp maps them unchanged.

#include <cstdint>

#include "esp_err.h"

#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_OTA_BASE 0x1500
#define ESP_ERR_OTA_ROLLBACK_FAILED (ESP_ERR_OTA_BASE + 0x05)

typedef enum {
  ESP_OTA_IMG_NEW = 0x0U,
  ESP_OTA_IMG_PENDING_VERIFY = 0x1U,
  ESP_OTA_IMG_VALID = 0x2U,
  ESP_OTA_IMG_INVALID = 0x3U,
  ESP_OTA_IMG_ABORTED = 0x4U,
  ESP_OTA_IMG_UNDEFINED = 0xFFFFFFFFU,
} esp_ota_img_states_t;

/** Opaque here: the model has one running partition. */
typedef struct esp_partition_t {
  int unused;
} esp_partition_t;

extern "C" {
const esp_partition_t *esp_ota_get_running_partition(void);
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition,
                                      esp_ota_img_states_t *ota_state);
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void);
esp_err_t esp_ota_mark_app_invalid_rollback(void);
}

#endif
