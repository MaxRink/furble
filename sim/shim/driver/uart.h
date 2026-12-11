#ifndef FURBLE_SIM_DRIVER_UART_H
#define FURBLE_SIM_DRIVER_UART_H

#include <cstddef>
#include <cstdint>

#include <esp_err.h>
#include <freertos/FreeRTOS.h>

typedef int uart_port_t;

typedef enum {
  UART_DATA = 0,
  UART_FIFO_OVF,
  UART_BUFFER_FULL,
  UART_BREAK,
  UART_PARITY_ERR,
  UART_FRAME_ERR,
  UART_PATTERN_DET,
} uart_event_type_t;

typedef struct {
  uart_event_type_t type;
  size_t size;
} uart_event_t;

typedef struct {
  int baud_rate;
  int data_bits;
  int parity;
  int stop_bits;
  int flow_ctrl;
  uint8_t rx_flow_ctrl_thresh;
  int source_clk;
  uint32_t flags;
} uart_config_t;

#define UART_NUM_2 2
#define UART_DATA_8_BITS 8
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 1
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT 0
#define UART_SCLK_REF_TICK 1
#define UART_SCLK_XTAL 2
#define UART_PIN_NO_CHANGE (-1)

esp_err_t uart_driver_install(uart_port_t uart_num,
                              int rx_buffer_size,
                              int tx_buffer_size,
                              int queue_size,
                              QueueHandle_t *uart_queue,
                              int interrupt_flags);
esp_err_t uart_param_config(uart_port_t uart_num, const uart_config_t *config);
esp_err_t uart_set_pin(uart_port_t uart_num, int tx, int rx, int rts, int cts);
esp_err_t uart_enable_pattern_det_baud_intr(uart_port_t uart_num,
                                            char pattern,
                                            int pattern_chr_num,
                                            int chr_tout,
                                            int post_idle,
                                            int pre_idle);
esp_err_t uart_pattern_queue_reset(uart_port_t uart_num, int queue_size);
esp_err_t uart_flush(uart_port_t uart_num);
esp_err_t uart_set_baudrate(uart_port_t uart_num, uint32_t baudrate);
int uart_read_bytes(uart_port_t uart_num,
                    uint8_t *buffer,
                    uint32_t length,
                    TickType_t ticks_to_wait);
int uart_write_bytes(uart_port_t uart_num, const void *buffer, size_t length);
esp_err_t uart_wait_tx_done(uart_port_t uart_num, TickType_t ticks_to_wait);

void furble_sim_uart_update(void);

#ifdef __cplusplus
#include <string>
#include <vector>

// Simulator test hooks, not part of the ESP-IDF API. The fake UART captures
// every uart_write_bytes payload so scripts can assert on $PCAS sends.
std::vector<std::string> furble_sim_uart_writes_snapshot(void);
std::vector<std::string> furble_sim_uart_take_writes(void);
void furble_sim_uart_clear_writes(void);
void furble_sim_uart_set_mode(const char *mode);
// Make uart_driver_install() fail with ESP_FAIL and hand back no queue, which
// is the boot path where the firmware has no receiver at all.
void furble_sim_uart_set_install_failure(bool fail);

/** Select the stationary canned NMEA track instead of the moving one. */
void furble_sim_uart_set_stationary(bool stationary);
void furble_sim_uart_inject_event(const char *event);

// The modelled receiver. baud 0 answers whatever rate the driver programmed,
// which is the default; a specific rate makes it mute until the autobaud ladder
// reaches it, and present false models an empty Grove port.
void furble_sim_uart_set_receiver(uint32_t baud, bool present);
void furble_sim_uart_set_satellite_fixture(const char *name);
void furble_sim_uart_set_monhw_short(bool shortFrame);
void furble_sim_uart_set_fix_date(const char *name);
void furble_sim_uart_set_fix_chunk(size_t bytes);
void furble_sim_uart_set_noise(bool enabled);
uint32_t furble_sim_uart_fix_second(void);
uint32_t furble_sim_uart_baud(void);
uint32_t furble_sim_uart_eph_replay_frames(void);
uint32_t furble_sim_uart_monhw_polls(void);

// The receiver on the port: casic (default), m10, m10-mia or nmea. The M10
// options select a backup supply, an external flash, a hot first start and a
// configuration key the receiver firmware does not know.
void furble_sim_uart_set_model(const char *model,
                               bool vbckp,
                               bool flash,
                               bool hot,
                               uint32_t unknownKey,
                               bool unresolved);
// The modelled board keeps the receiver's V_BCKP supplied.
bool furble_sim_uart_gps_backup(void);
// Whether the GPS supply rail is on, which is what getExtOutput() reads.
bool furble_sim_uart_rail_on(void);
// The rail read-back the hardware model returned for the receiver's view.
// `seed gps_rail_fixed` and `seed gps_rail_refused` are decided in the model.
void furble_sim_uart_set_rail(bool on);
// Virtual M10 observability, see furble_sim_m10_query in sim/fake_uart.cpp.
std::string furble_sim_m10_query(const std::string &key);
// The documented gaps of the virtual vendor text parts: LC76G (PA) refuses
// PAIR050, LC29H (BA) and friends refuse PAIR066, a flashless Unicore product
// refuses CFGSAVE, and a silent Unicore part answers nothing at all. Two fault
// models follow: a PAIR067 that always reports QZSS on, and a CFGSAVE that
// does not keep the system mask.
void furble_sim_uart_set_text_variant(bool noFixRate,
                                      bool noSearch,
                                      bool lc76g,
                                      bool noFlash,
                                      bool silent,
                                      bool qzssStuck,
                                      bool saveDropsSys);
// Virtual Quectel and Unicore observability, see furble_sim_text_query.
std::string furble_sim_text_query(const std::string &key);
// Virtual Quectel and Unicore faults: gps-text-mute/unmute, deaf/hear, reboot
// and swap. False when no text receiver is on the port.
bool furble_sim_text_action(const std::string &name);
/** Are receiver bytes or a receive event still waiting for the GPS task? */
bool furble_sim_uart_rx_pending(void);
#endif

#endif
