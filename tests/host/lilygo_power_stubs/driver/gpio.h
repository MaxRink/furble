#ifndef FURBLE_LILYGO_POWER_TEST_DRIVER_GPIO_H
#define FURBLE_LILYGO_POWER_TEST_DRIVER_GPIO_H

#include <cstdint>

#include "esp_err.h"

// Minimal GPIO boundary for compiling the production LilyGO device I/O in
// lilygo_power_test. Only the calls src/FurbleLilyGoDevice.cpp makes are named.

using gpio_num_t = int;

constexpr gpio_num_t GPIO_NUM_NC = -1;

enum gpio_mode_t {
  GPIO_MODE_DISABLE = 0,
  GPIO_MODE_INPUT = 1,
  GPIO_MODE_OUTPUT = 2,
};

enum gpio_pullup_en_t {
  GPIO_PULLUP_DISABLE = 0,
  GPIO_PULLUP_ENABLE = 1,
};

enum gpio_pulldown_en_t {
  GPIO_PULLDOWN_DISABLE = 0,
  GPIO_PULLDOWN_ENABLE = 1,
};

int gpio_set_direction(gpio_num_t pin, gpio_mode_t mode);
int gpio_set_level(gpio_num_t pin, int level);
int gpio_get_level(gpio_num_t pin);
int gpio_pullup_en(gpio_num_t pin);

#endif  // FURBLE_LILYGO_POWER_TEST_DRIVER_GPIO_H
