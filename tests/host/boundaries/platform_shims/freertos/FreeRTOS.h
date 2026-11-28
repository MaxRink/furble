// FreeRTOS double for the production src/FurblePlatform.cpp targets. One tick
// is one millisecond, and vTaskDelay() (platform_rail_support.cpp) advances the
// same fake clock esp_timer_get_time() reads, so a bounded wait in the
// platform ends in virtual time.
#ifndef FURBLE_BOUNDARY_PLATFORM_FREERTOS_H
#define FURBLE_BOUNDARY_PLATFORM_FREERTOS_H

#include <cstdint>

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>(ms))

#endif
