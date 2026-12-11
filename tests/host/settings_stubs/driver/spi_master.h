#ifndef FURBLE_HOST_SETTINGS_SPI_MASTER_H
#define FURBLE_HOST_SETTINGS_SPI_MASTER_H

#include "nvs.h"
#include "sdmmc_cmd.h"

#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif

// The SPI bus surface FurbleSD's own-bus mount names. The settings tests never
// mount a card, so the bus never starts.
constexpr int SPI_DMA_CH_AUTO = 3;

struct spi_bus_config_t {
  int mosi_io_num = -1;
  int miso_io_num = -1;
  int sclk_io_num = -1;
  int quadwp_io_num = -1;
  int quadhd_io_num = -1;
  int max_transfer_sz = 0;
};

inline esp_err_t spi_bus_initialize(spi_host_device_t, const spi_bus_config_t *, int) {
  return ESP_FAIL;
}

#endif
