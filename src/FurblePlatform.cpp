#include <algorithm>
#include <cmath>

#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <M5Unified.h>
#include <driver/gpio.h>
#include <esp_sleep.h>

#include <M5PM1.h>

#include "FurbleBatteryStatus.h"
#include "FurbleBoard.h"
#include "FurbleBoardCaps.h"
#include "FurbleBootTimeline.h"
#include "FurbleControl.h"
#if FURBLE_HAS_OWN_PANEL
#include "FurbleDisplay.h"
#endif
#include "FurbleFeedback.h"
#include "FurbleIP5306.h"
#if FURBLE_LILYGO_BOARD
// The LilyGO facts pull in the lib/hal headers, which the host targets that
// compile this file for an M5 board do not put on their include path.
#include "FurbleLilyGo.h"
#endif
#if FURBLE_HAS_BATTERY_ADC
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>

#include "FurbleBatteryAdc.h"
#endif
#include "FurblePlatform.h"
#include "FurblePlatformPolicy.h"
#include "FurblePmicIrq.h"
#include "FurblePower.h"
#include "FurblePowerPolicy.h"
#include "FurbleRtcCountdown.h"
#include "FurbleSD.h"
#include "FurbleSettings.h"
#include "FurbleTimeKeeper.h"
#include "FurbleTypes.h"
#include "FurbleWatchdog.h"

#if FURBLE_HAS_AXP2101_HAL
#include "AXP2101.h"
#include "FurbleAxpPower.h"
#include "FurbleI2c.h"
#endif

namespace Furble {

bool Platform::m_Ip5306BoostHeld = true;

#if FURBLE_HAS_BATTERY_ADC
namespace {

/*
 * The T-Deck's battery divider on GPIO4, read through the ESP-IDF 5.5 ADC
 * oneshot driver and the curve-fitting calibration scheme. The pin comes from
 * the facts row (LilyGo::Facts::batteryAdc), never a literal here, and the
 * 2:1 ratio is the vendor example's (UNVERIFIED until a bench check; see
 * include/FurbleBatteryAdc.h). The attenuation covers the 4.2 V cell through
 * the divider (2.1 V at the pin) with headroom. One unit is claimed for the
 * session; a failed calibration leaves the port unready so the board reports
 * no voltage rather than an uncalibrated guess.
 */
class EspAdcPort final: public BatteryAdc::Port {
 public:
  EspAdcPort(void) {
    const int pin = LilyGo::facts().batteryAdc;
    if (pin < 0) {
      return;
    }
    adc_unit_t unit = ADC_UNIT_1;
    adc_channel_t channel = ADC_CHANNEL_0;
    if (adc_oneshot_io_to_channel(pin, &unit, &channel) != ESP_OK) {
      ESP_LOGW(LOG_TAG, "battery ADC pin %d has no channel", pin);
      return;
    }
    adc_oneshot_unit_init_cfg_t unitConfig = {};
    unitConfig.unit_id = unit;
    unitConfig.ulp_mode = ADC_ULP_MODE_DISABLE;
    if (adc_oneshot_new_unit(&unitConfig, &m_Unit) != ESP_OK || m_Unit == nullptr) {
      m_Unit = nullptr;
      ESP_LOGW(LOG_TAG, "battery ADC unit did not start");
      return;
    }
    adc_oneshot_chan_cfg_t channelConfig = {};
    channelConfig.atten = ADC_ATTEN_DB_12;
    channelConfig.bitwidth = ADC_BITWIDTH_12;
    if (adc_oneshot_config_channel(m_Unit, channel, &channelConfig) != ESP_OK) {
      (void)adc_oneshot_del_unit(m_Unit);
      m_Unit = nullptr;
      ESP_LOGW(LOG_TAG, "battery ADC channel did not configure");
      return;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t caliConfig = {};
    caliConfig.unit_id = unit;
    caliConfig.chan = channel;
    caliConfig.atten = ADC_ATTEN_DB_12;
    caliConfig.bitwidth = ADC_BITWIDTH_12;
    if (adc_cali_create_scheme_curve_fitting(&caliConfig, &m_Cali) != ESP_OK
        || m_Cali == nullptr) {
      m_Cali = nullptr;
      (void)adc_oneshot_del_unit(m_Unit);
      m_Unit = nullptr;
      ESP_LOGW(LOG_TAG, "battery ADC calibration unavailable");
      return;
    }
    m_Channel = channel;
    m_Ready = true;
#else
    (void)adc_oneshot_del_unit(m_Unit);
    m_Unit = nullptr;
    ESP_LOGW(LOG_TAG, "battery ADC has no curve-fitting calibration on this target");
#endif
  }

  ~EspAdcPort(void) override {
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (m_Cali != nullptr) {
      (void)adc_cali_delete_scheme_curve_fitting(m_Cali);
    }
#endif
    if (m_Unit != nullptr) {
      (void)adc_oneshot_del_unit(m_Unit);
    }
  }

  bool readMillivolts(uint16_t &millivolts) override {
    if (!m_Ready) {
      return false;
    }
    int raw = 0;
    if (adc_oneshot_read(m_Unit, m_Channel, &raw) != ESP_OK) {
      return false;
    }
    int pinMillivolts = 0;
    if (adc_cali_raw_to_voltage(m_Cali, raw, &pinMillivolts) != ESP_OK
        || pinMillivolts < 0 || pinMillivolts > 0xFFFF) {
      return false;
    }
    millivolts = static_cast<uint16_t>(pinMillivolts);
    return true;
  }

 private:
  adc_oneshot_unit_handle_t m_Unit = nullptr;
  adc_cali_handle_t m_Cali = nullptr;
  adc_channel_t m_Channel = ADC_CHANNEL_0;
  bool m_Ready = false;
};

BatteryAdc::Port &batteryAdcPort(void) {
  static EspAdcPort port;
  return port;
}

}  // namespace
#endif

#if FURBLE_HAS_AXP2101_HAL
namespace {

/*
 * The AXP2101 power backend, for every LilyGO row with a PMIC: the T-Watch
 * Ultra and the T-Beam Supreme. The bus, the rail plan, the charger and TS
 * options and the GPS rail are the row's (LilyGo::Facts::pmic, with the vendor
 * citations in src/FurbleLilyGo.cpp), and the sequencer and the battery decode
 * are src/FurbleAxpPower.cpp, so this file owns only the instance, its
 * readiness and the key poll. M5Unified's In_I2C is not used: these images
 * report a display-less M5 name to M5Unified, which opens no bus of its own.
 */
constexpr uint32_t PMIC_I2C_FREQ = 400000;

const AxpPower::Plan &axpPlan(void) {
  return *LilyGo::facts().pmic.plan;
}

struct AxpBackend {
  AxpBackend(void)
      : bus(LilyGo::facts().pmic.bus, LilyGo::facts().pmic.address, PMIC_I2C_FREQ),
        pmic(bus, axpPlan().protectedRails) {}

  I2c::Device bus;
  HAL::AXP2101 pmic;
};

AxpBackend &axp(void) {
  static AxpBackend backend;
  return backend;
}

bool g_AxpReady = false;
// False until the plan's panel step ran and read back (AxpPower::panelRailUp()).
bool g_AxpPanelRail = false;
uint32_t g_AxpPollMs = 0;

void axpDelay(uint32_t ms) {
  vTaskDelay(pdMS_TO_TICKS(ms));
}

bool axpSwitch(HAL::AXP2101::Rail rail, bool on) {
  return g_AxpReady && AxpPower::switchRail(axp().pmic, rail, on);
}

bool axpBringUp(void) {
  if ((LilyGo::facts().pmic.plan == nullptr) || !axp().bus.open()) {
    ESP_LOGE(LOG_TAG, "AXP2101 bus did not start");
    return false;
  }
  const bool coldBoot = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED;
  const AxpPower::Result result = AxpPower::bringUp(axp().pmic, axpPlan(), coldBoot, axpDelay);
  g_AxpPanelRail = AxpPower::panelRailUp(axpPlan(), result);
  if (!result.identified) {
    ESP_LOGE(LOG_TAG, "AXP2101 did not answer at 0x%02x", LilyGo::facts().pmic.address);
    return false;
  }
  // Ready once identified, even when a step failed: the rails that did come up
  // are the plan's, and the battery, the key and power off still work.
  g_AxpReady = true;
  if (result.failedSteps != 0) {
    ESP_LOGW(LOG_TAG, "AXP2101 rail plan incomplete, failed steps 0x%08lx",
             static_cast<unsigned long>(result.failedSteps));
  }
  if (!result.optionsApplied) {
    ESP_LOGW(LOG_TAG, "AXP2101 charger, monitor or key setup was incomplete");
  }
  const AxpPower::Battery battery = AxpPower::readBattery(axp().pmic);
  ESP_LOGI(LOG_TAG, "AXP2101 ready, gauge %s, %u mV",
           battery.levelValid ? "readable" : "unreadable",
           battery.voltageValid ? static_cast<unsigned>(battery.millivolts) : 0U);
  return true;
}
}  // namespace
#endif

#if FURBLE_HAS_M5PM1
namespace {
using Watchdog::PM1_FEED_PERIOD_MS;
using Watchdog::PM1_TIMEOUT_S;
constexpr uint32_t TIMED_WAKE_MARKER = 0x49564c31;

// M5PM1 1.0.6, src/M5PM1.h m5pm1_pwr_cfg_t: PWR_CFG 0x06 bit 3 is
// BOOST_EN, the BOOST/GROVE (5VINOUT) enable that is the StickS3 EXT_5V port,
// and bit 4 is LED_CTRL, the status LED level. Both live in one byte, so both
// writes go through Platform::updatePowerConfig().
constexpr uint8_t PWR_CFG_EXT_5V = static_cast<uint8_t>(M5PM1_PWR_CFG_BOOST_EN);
constexpr uint8_t PWR_CFG_LED = static_cast<uint8_t>(M5PM1_PWR_CFG_LED_CTRL);

// Two write-and-read-back attempts: the first access after an I2C idle period
// only wakes the PMIC, and m5pm1Access() already retries once per transaction.
constexpr uint8_t RAIL_ATTEMPTS = 2;

// The interlock maps the vendor PWR_SRC enumeration onto the host-tested policy
// enum, so a vendor renumbering is a compile error rather than a silent
// reinterpretation. PWR_SRC is M5PM1_REG_PWR_SRC 0x04; 0x07 is HOLD_CFG, the
// power-hold configuration, so a "fix" that changed the constant would read the
// hold register, always see its low bits as USB_5V and silently disable this
// interlock while every test stayed green.
static_assert(static_cast<uint8_t>(PlatformPolicy::RailSupply::USB_5V)
                  == static_cast<uint8_t>(M5PM1_PWR_SRC_5VIN),
              "RailSupply::USB_5V must follow the M5PM1 PWR_SRC enumeration");
static_assert(static_cast<uint8_t>(PlatformPolicy::RailSupply::PORT_5V)
                  == static_cast<uint8_t>(M5PM1_PWR_SRC_5VINOUT),
              "RailSupply::PORT_5V must follow the M5PM1 PWR_SRC enumeration");
static_assert(static_cast<uint8_t>(PlatformPolicy::RailSupply::BATTERY)
                  == static_cast<uint8_t>(M5PM1_PWR_SRC_BAT),
              "RailSupply::BATTERY must follow the M5PM1 PWR_SRC enumeration");
static_assert(static_cast<uint8_t>(PlatformPolicy::RailSupply::UNKNOWN)
                  == static_cast<uint8_t>(M5PM1_PWR_SRC_UNKNOWN),
              "RailSupply::UNKNOWN must follow the M5PM1 PWR_SRC enumeration");

// The 32-byte RTC buffer holds the four byte wake marker and, after it, the
// wall-clock prediction TimeKeeper builds for the wake instant. The PM1 keeps
// the buffer while the ESP32 is off, so the prediction costs no flash write.
constexpr uint8_t TIMED_WAKE_RECORD_OFFSET = sizeof(TIMED_WAKE_MARKER);
constexpr uint8_t TIMED_WAKE_BUFFER_BYTES = 32;
static_assert(TIMED_WAKE_RECORD_OFFSET + TimeKeeperPolicy::RECORD_BYTES <= TIMED_WAKE_BUFFER_BYTES,
              "the timed wake prediction does not fit the M5PM1 RTC buffer");
// The marker and the prediction are cleared as one buffer: no later boot may
// pair one with the other's absence.
constexpr uint8_t TIMED_WAKE_CLEAR[TIMED_WAKE_BUFFER_BYTES] = {};
}  // namespace
#endif

namespace {
// BM8563 registers used to prove the timer was actually armed. M5Unified's
// setTimerIRQ() returns the duration its own arithmetic selected even when the
// underlying register writes fail, so the value alone is not evidence.
constexpr uint8_t PCF8563_ADDRESS = 0x51;
constexpr uint8_t PCF8563_CONTROL2 = 0x01;
constexpr uint8_t PCF8563_TIMER_CONTROL = 0x0E;
constexpr uint8_t PCF8563_TIMER_COUNT = 0x0F;
constexpr uint32_t PCF8563_I2C_FREQ = 400000;

void clearBm8563Timer(void) {
  // Timer control 0x03 disables the countdown. Clearing it prevents a failed
  // setup from waking the device after a later manual power off.
  (void)M5.In_I2C.writeRegister8(PCF8563_ADDRESS, PCF8563_TIMER_CONTROL, 0x03, PCF8563_I2C_FREQ);
}

bool verifyBm8563Timer(int requested_seconds, int programmed_seconds) {
  // RtcCountdown mirrors setTimerIRQ()'s selection: second resolution below
  // 270 s, minute resolution above it, both clamped to the 8-bit countdown
  // register. The simulator models the same selection from that header.
  const auto expected = RtcCountdown::select(requested_seconds);
  const uint8_t expected_count = expected.count;
  const uint8_t expected_control = expected.control;
  const int expected_programmed = expected.programmedSeconds;

  const uint8_t control =
      M5.In_I2C.readRegister8(PCF8563_ADDRESS, PCF8563_TIMER_CONTROL, PCF8563_I2C_FREQ);
  const uint8_t count =
      M5.In_I2C.readRegister8(PCF8563_ADDRESS, PCF8563_TIMER_COUNT, PCF8563_I2C_FREQ);
  const uint8_t control2 =
      M5.In_I2C.readRegister8(PCF8563_ADDRESS, PCF8563_CONTROL2, PCF8563_I2C_FREQ);
  // The countdown can lose its first tick between the write and this read.
  const bool count_ok =
      (count == expected_count) || ((expected_count > 0) && (count + 1 == expected_count));
  return (control == expected_control) && count_ok && ((control2 & 0x01) != 0)
         && (programmed_seconds == expected_programmed);
}
}  // namespace

Platform &Platform::getInstance(void) {
  static Platform instance;

  if (!instance.m_Init) {
    Power::init();
    instance.setCPUMaxFreq(CPU_MAX_FREQ_DEFAULT_MHZ);

    auto cfg = M5.config();
    cfg.clear_display = true;
    cfg.internal_imu = Settings::load<Settings::IMU>();
    cfg.internal_spk = Feedback::outputIncludesSound(
        static_cast<Feedback::output_t>(Settings::load<uint8_t>(Settings::FB_OUTPUT)));
    cfg.internal_mic = false;
    cfg.pmic_button = true;
#if FURBLE_LILYGO_BOARD
    // M5Unified's speaker is built from its per-board pin table, which does not
    // describe a LilyGO board: it would try to start I2S on pins this board does
    // not use. The board's own MAX98357A wiring is configured below instead, and
    // the feedback path keeps using M5.Speaker, so nothing above this point
    // changes.
    cfg.internal_spk = false;
#endif
#if FURBLE_HAS_M5PM1
    // The rail manager owns this board's EXT_5V port. M5Unified's default
    // output_power is true and _begin() calls setExtOutput(cfg.output_power)
    // before any Furble code runs, which would commit the port to output mode
    // with no owner, no accounting and no supply interlock (plans/364). One
    // PWR_CFG 0x06 writer keeps the port in the vendor default of input mode
    // until a holder acquires it.
    //
    // The AXP boards keep M5Unified's own port control on purpose. Their
    // setExtOutput() switches EXTEN or LDOIO0 at begin() and refuses external
    // power on a low battery with no ACIN supply; the Grove 5 V output there has
    // no other owner, so clearing output_power would leave the port unpowered
    // from boot with no client that could switch it back on
    // (plans/364-review-feedback.md, B2).
    cfg.output_power = false;
#endif
    cfg.disable_rtc_irq = false;
#if !FURBLE_HAS_INTERNAL_I2C
    // No internal I2C bus, so M5Unified must not be given one. Its per-board
    // pin table decides that, and it reads the row from the board M5GFX
    // reports: with the M5GFX pin that row is `board_M5StampS3`, whose internal
    // I2C pins are both 255, so In_I2C gets the closed sentinel port and M5GFX
    // rejects every transaction on it. Its RTC and IMU drivers still call
    // begin() on that port, so turn them off here rather than let them ask for
    // a bus that does not exist. The unknown-board row would have put that bus
    // on GPIO 38/39, which are not an I2C bus on this board.
    cfg.internal_rtc = false;
    cfg.internal_imu = false;
#endif
    M5.begin(cfg);

#if FURBLE_LILYGO_BOARD
#if FURBLE_HAS_AXP2101_HAL
    // The row's PMIC plan first: the panel, the card, the speaker and the GNSS
    // hang from its rails. A failure does not abort: a remote with no working
    // PMIC still pairs and fires, and the log is the only place the operator
    // can see which part of the board was missing.
    if (!axpBringUp()) {
      ESP_LOGE(LOG_TAG, "AXP2101 backend unavailable, no battery or rail control");
    }
    // A panel whose rail is not known to be up is never started: it is left
    // unready, as a panel that did not answer its probe is, rather than sent
    // its init stream with no supply behind it.
    const bool panelPowered = g_AxpPanelRail;
    // Record the rail answer in the display seam too: begin() refuses before
    // powerOn() and the panel bus when false, so no caller can enable the
    // XL9555 panel supply into an unpowered panel.
    Display::setPanelRailReady(panelPowered);
    if (!panelPowered) {
      ESP_LOGE(LOG_TAG, "LilyGO panel rail is not up (%s), the panel stays dark.",
               LilyGo::facts().name);
    }
#else
    const bool panelPowered = true;
#endif
    // The board panel. M5.begin() ran M5GFX's autodetect against the pinned
    // display-less name, so nothing has touched the real panel yet; this opens
    // the board's own bus and controller. A failure leaves the UI without a
    // panel rather than drawing into one that did not answer, and the log says
    // which board and which controller.
    if (panelPowered && !Display::begin()) {
      ESP_LOGE(LOG_TAG, "LilyGO panel did not answer (%s).", LilyGo::facts().name);
    }
    if (LilyGo::facts().speaker.dataOut >= 0) {
      // The board's MAX98357A over its own I2S pins. M5Unified's speaker owns
      // the tone generation and the volume curve; only the transport is board
      // specific, so the feedback path is unchanged.
      const LilyGo::SpeakerWiring &spk_pins = LilyGo::facts().speaker;
      auto spk = M5.Speaker.config();
      spk.pin_bck = spk_pins.bck;
      spk.pin_ws = spk_pins.ws;
      spk.pin_data_out = spk_pins.dataOut;
      spk.i2s_port = static_cast<i2s_port_t>(spk_pins.port);
      spk.stereo = false;
      M5.Speaker.config(spk);
    }
#endif

    // A panel-off IP5306 board draws less than 45 mA, which the boost's
    // light-load cut treats as a request to remove power. Hold it on before
    // anything can dim the panel.
    instance.keepIp5306BoostOn();

    const auto &board = Board::profile();
    if (board.powerHoldPin >= 0) {
      const auto hold = static_cast<gpio_num_t>(static_cast<uint8_t>(board.powerHoldPin));
      (void)gpio_set_direction(hold, GPIO_MODE_OUTPUT);
      (void)gpio_set_level(hold, 1);
    }
    // Only a board with an RTC the driver can reach has a stale RTC IRQ to
    // clear, so the write is skipped outright when none is on the bus. On the
    // StickS3 M5Unified's PCF8563 fallback probe at 0x51 is not acknowledged
    // and no RTC is instantiated, which makes this call at best a no-op and,
    // if a future M5Unified stops gating on its probe result, an unneeded
    // NACKing transaction in the boot window. The Plus2 keeps its BM8563 alarm
    // flag for consumeTimedWake(), so it is excluded by the second test.
    if (Board::clearsStaleRtcAlarm(board)) {
      M5.Rtc.disableIRQ();
    }

#if !FURBLE_LILYGO_BOARD
    // M5Unified enables every AXP192 ADC channel at 25 Hz. Trim the unused
    // channels, but only when the detected PMIC really is an AXP192: Core2 v1.1
    // keeps the board ID while carrying an AXP2101, where these registers are
    // regulator controls, not the ADC enable map.
    if (M5.Power.getType() == m5::Power_Class::pmic_axp192) {
      M5.In_I2C.writeRegister8(0x34, 0x82, PlatformPolicy::AXP192_ADC_ENABLE_1, 400000);
      M5.In_I2C.writeRegister8(0x34, 0x83, PlatformPolicy::AXP192_ADC_ENABLE_2, 400000);
    }
#endif
    BootTimeline::mark(BootTimeline::DISPLAY_READY);

    // The IMU keeps the M5Unified default axis order. The spirit level derives
    // roll from atan2(ay, az) to drive screen X and pitch to drive screen Y.
    // That orientation is UNVERIFIED on all boards pending a hardware check.

    instance.m_PMICHack = board.pmicClickStreak;

#if FURBLE_HAS_M5PM1
    instance.m_M5PM1.begin(&M5.In_I2C);
    instance.m_M5PM1.setSingleResetDisable(true);  // disable BtnPWR single-click reset
    instance.m_M5PM1.setDoubleOffDisable(true);    // disable BtnPWR double-click power off
    // Never lock the only recovery path which works when the ESP32 is wedged.
    // The PMIC setting is retained independently of an ESP32 reset, so this
    // must be an explicit write followed by a readback on every boot.
    if (!instance.unlockDownloadRecovery()) {
      ESP_LOGE(LOG_TAG, "M5PM1 download recovery remains unavailable");
    }
#endif

    instance.initBattery();
    BootTimeline::mark(BootTimeline::PMIC_READY);

    instance.m_Init = true;
  }

  return instance;
}

void Platform::init(void) {
  (void)getInstance();
}

void Platform::prepareRestart(void) {
  TimeKeeper::getInstance().flush();
  auto &control = Control::getInstance();
  // forRestart == true: esp_restart() runs immediately after, so a force-
  // complete on timeout is safe here. The reset kills any in-flight BLE
  // teardown, so nothing can reconnect and race the still-freeing client.
  if (!control.disconnect(Control::DISCONNECT_TIMEOUT_MS, true)) {
    ESP_LOGW(LOG_TAG, "Restart continuing after camera disconnect timeout.");
  }

#if FURBLE_HAS_M5PM1
  watchdogEnable(false);
#endif
}

void Platform::restart(void) {
  prepareRestart();
  esp_restart();
}

#if FURBLE_HAS_M5PM1
bool Platform::unlockDownloadRecovery(void) {
  if (!m5pm1Access([this]() { return m_M5PM1.setDownloadLock(false); })) {
    ESP_LOGW(LOG_TAG, "Unable to unlock M5PM1 download recovery");
    return false;
  }

  bool locked = true;
  if (!m5pm1Access([this, &locked]() { return m_M5PM1.getDownloadLock(&locked); })) {
    ESP_LOGW(LOG_TAG, "Unable to verify M5PM1 download recovery");
    return false;
  }

  if (locked) {
    ESP_LOGE(LOG_TAG, "M5PM1 rejected download recovery unlock");
    return false;
  }

  ESP_LOGI(LOG_TAG, "M5PM1 long-press download recovery enabled");
  return true;
}

bool Platform::clearPmicIrqLatches(void) {
  // Both latches are cleared, not just the GPIO one the motion path reads. See
  // include/FurblePmicIrq.h for the register map and why the system status is
  // cleared rather than masked.
  return PmicIrq::clearLatched([this](PmicIrq::Status status) {
    return m5pm1Access([this, status]() {
      return (status == PmicIrq::Status::SYSTEM) ? m_M5PM1.irqClearSysAll()
                                                 : m_M5PM1.irqClearGpioAll();
    });
  });
}

bool Platform::prepareFlash(void) {
  // A serial upload can spend longer than the normal PMIC watchdog window in
  // ROM download mode. The caller must be a deliberate local console user;
  // the regular runtime watchdog is restored on the next application boot.
  if (!watchdogEnable(false)) {
    ESP_LOGE(LOG_TAG, "M5PM1 watchdog disable failed before flash");
    (void)watchdogEnable(true);
    return false;
  }
  uint8_t watchdogCount = 1;
  if (!m5pm1Access([this, &watchdogCount]() { return m_M5PM1.wdtGetCount(&watchdogCount); })
      || watchdogCount != 0) {
    ESP_LOGE(LOG_TAG, "M5PM1 watchdog did not verify disabled for flash");
    (void)watchdogEnable(true);
    return false;
  }

  if (!unlockDownloadRecovery()) {
    if (!watchdogEnable(true)) {
      ESP_LOGE(LOG_TAG, "M5PM1 watchdog restore failed after flash preparation error");
    }
    return false;
  }

  ESP_LOGW(LOG_TAG, "M5PM1 watchdog disabled for flash; upload now, or run 'flash cancel'");
  return true;
}

bool Platform::downloadRecoveryUnlocked(void) {
  bool locked = true;
  if (!m5pm1Access([this, &locked]() { return m_M5PM1.getDownloadLock(&locked); })) {
    return false;
  }
  return !locked;
}

bool Platform::cancelFlashPreparation(void) {
  if (!watchdogEnable(true)) {
    ESP_LOGE(LOG_TAG, "M5PM1 watchdog restore failed after cancelled flash");
    return false;
  }
  ESP_LOGI(LOG_TAG, "M5PM1 watchdog restored after cancelled flash");
  return true;
}

bool Platform::watchdogEnable(bool enable) {
  m_WatchdogEnabled = false;
  m_WatchdogLastFeed = tick();

  const uint8_t timeout = enable ? PM1_TIMEOUT_S : 0;
  if (!m5pm1Access([this, timeout]() { return m_M5PM1.wdtSet(timeout); })) {
    ESP_LOGE(LOG_TAG, "Failed to set M5PM1 watchdog to %u seconds", static_cast<unsigned>(timeout));
    return false;
  }

  uint8_t count = enable ? 0 : 1;
  if (!m5pm1Access([this, &count]() { return m_M5PM1.wdtGetCount(&count); })
      || (enable ? count == 0 : count != 0)) {
    ESP_LOGE(LOG_TAG, "Failed to verify M5PM1 watchdog %s", enable ? "armed" : "disabled");
    return false;
  }

  if (enable) {
    m_WatchdogEnabled = true;
    ESP_LOGI(LOG_TAG, "M5PM1 watchdog armed for %u seconds", static_cast<unsigned>(PM1_TIMEOUT_S));
  } else {
    ESP_LOGI(LOG_TAG, "M5PM1 watchdog disabled");
  }
  return true;
}

void Platform::watchdogFeed(void) {
  if (!m_WatchdogEnabled) {
    return;
  }

  const uint32_t now = tick();
  if (now - m_WatchdogLastFeed < PM1_FEED_PERIOD_MS) {
    return;
  }
  m_WatchdogLastFeed = now;

  if (!m5pm1Access([this]() { return m_M5PM1.wdtFeed(); })) {
    ESP_LOGW(LOG_TAG, "Failed to feed M5PM1 watchdog");
  }
}

void Platform::wakeM5PM1(void) {
  uint16_t mv = 0;
  // The read result is discarded, m5pm1Access retries once so the PMIC is
  // awake when this returns.
  (void)m5pm1Access([this, &mv]() { return m_M5PM1.readVbat(&mv); });
}

void Platform::setDisplayOff(bool off) {
  // LED_CTRL (PWR_CFG 0x06 bit 4) shares its byte with the EXT_5V rail bit, so
  // every LED write goes through updatePowerConfig() as well. Reading the old
  // level and writing the new one used to be two independent driver calls,
  // which is how the rail and the LED could lose each other's update when the
  // GPS task switched the rail between them (plans/364).
  if (off) {
    if (m_StatusLedLevelValid) {
      return;
    }

    uint8_t before = 0;
    if (!updatePowerConfig(PWR_CFG_LED, 0, &before, nullptr)) {
      ESP_LOGW(LOG_TAG, "Unable to turn off StickS3 status LED");
      return;
    }

    m_StatusLedLevel = (before & PWR_CFG_LED) != 0;
    m_StatusLedLevelValid = true;
    return;
  }

  if (!m_StatusLedLevelValid) {
    return;
  }

  const uint8_t ledLevel = m_StatusLedLevel ? PWR_CFG_LED : 0;
  if (!updatePowerConfig(PWR_CFG_LED, ledLevel, nullptr, nullptr)) {
    ESP_LOGW(LOG_TAG, "Unable to restore StickS3 status LED level");
    return;
  }

  m_StatusLedLevelValid = false;
}
#endif

#if !FURBLE_HAS_M5PM1
// Boards without the M5PM1 have no hardware watchdog to feed.
void Platform::watchdogFeed(void) {}
#endif

uint32_t Platform::tick(void) {
  return (esp_timer_get_time() / 1000LL);
}

uint8_t Platform::getPWRClickCount(void) {
  uint8_t count = m_PMICClickCount;

  if (count > 0) {
    m_PMICClickCount = 0;
  }

  return count;
}

bool Platform::isCPUMaxFreqValid(uint8_t mhz) {
  return std::find(CPU_MAX_FREQ_MHZ.begin(), CPU_MAX_FREQ_MHZ.end(), mhz) != CPU_MAX_FREQ_MHZ.end();
}

void Platform::setCPUMaxFreq(uint8_t mhz) {
  uint8_t freq = mhz;

  // NVS may hold anything, never hand an unvetted value to esp_pm_configure()
  if (!isCPUMaxFreqValid(freq)) {
    ESP_LOGW(LOG_TAG, "Unsupported CPU maximum frequency %dMHz, using %dMHz.", freq,
             CPU_MAX_FREQ_DEFAULT_MHZ);
    freq = CPU_MAX_FREQ_DEFAULT_MHZ;
  }

  // The board may still refuse the frequency, fall back rather than abort
  auto &power = Power::getInstance();
  esp_err_t err = power.configure(freq);
  if (err != ESP_OK) {
    // ESP_ERR_NOT_SUPPORTED means this build has no esp_pm at all. That is a
    // configuration fact, not a fault: the board runs at its boot frequency.
    // Every other error is a bad argument or a driver failure and stays fatal
    // after the documented fallback.
    const bool notSupported = (err == ESP_ERR_NOT_SUPPORTED);
    ESP_LOGW(LOG_TAG, "CPU maximum frequency %dMHz rejected (%s, 0x%x), using %dMHz.", freq,
             esp_err_to_name(err), static_cast<unsigned>(err), CPU_MAX_FREQ_DEFAULT_MHZ);
    freq = CPU_MAX_FREQ_DEFAULT_MHZ;
    err = power.configure(freq);
    if (err != ESP_OK) {
      if (notSupported && (err == ESP_ERR_NOT_SUPPORTED)) {
        ESP_LOGW(LOG_TAG,
                 "Power management is not available in this build; running at a fixed "
                 "frequency.");
      } else {
        ESP_ERROR_CHECK(err);
      }
    }
  }

  m_CPUMaxFreqMHz = freq;

  ESP_LOGI(LOG_TAG, "CPU maximum frequency %dMHz.", m_CPUMaxFreqMHz);
}

uint8_t Platform::getCPUMaxFreq(void) const {
  return m_CPUMaxFreqMHz;
}

Platform::pm_config_t Platform::getPMConfig(void) {
  esp_pm_config_t pm_config = {};

  esp_err_t err = esp_pm_get_configuration(&pm_config);
  if (err != ESP_OK) {
    // fall back to the last configuration Power was asked for
    ESP_LOGW(LOG_TAG, "Unable to read power management configuration (%s, 0x%x).",
             esp_err_to_name(err), static_cast<unsigned>(err));
    return {m_CPUMaxFreqMHz, Power::CPU_MIN_FREQ_MHZ, true};
  }

  return {static_cast<uint8_t>(pm_config.max_freq_mhz),
          static_cast<uint8_t>(pm_config.min_freq_mhz), pm_config.light_sleep_enable};
}

void Platform::dumpPMLocks(void) {
  esp_err_t err = esp_pm_dump_locks(stdout);
  if (err != ESP_OK) {
    ESP_LOGW(LOG_TAG, "Unable to dump power management locks (%s, 0x%x).", esp_err_to_name(err),
             static_cast<unsigned>(err));
  }
}

bool Platform::canCutGpsRail(void) {
  return Board::profile().gpsRail;
}

bool Platform::canTurnDisplayOff(void) {
#if defined(CONFIG_IDF_TARGET_ESP32)
  if (M5.Power.getType() == m5::Power_Class::pmic_ip5306) {
    return m_Ip5306BoostHeld;
  }
#endif
  return true;
}

void Platform::keepIp5306BoostOn(void) {
#if defined(CONFIG_IDF_TARGET_ESP32)
  // Only the classic ESP32 M5Unified build carries the IP5306 member. The
  // Core is the only supported board whose PMIC type is pmic_ip5306.
  if (M5.Power.getType() != m5::Power_Class::pmic_ip5306) {
    return;
  }

  // M5Unified 0.2.20 writes SYS_CTL0 = 0b00110001 at M5.begin(), which clears
  // bit 1, the "BOOST output normally open" bit, and writes SYS_CTL2 =
  // 0b01101100, the 64 s light-load window. Without bit 1 the boost is cut
  // after that window whenever the load stays below 45 mA, and a panel-off
  // Core is below it. The IP5306 has no shutdown command, so there is no later
  // power-off path that should clear the bit: hold the boost on for the whole
  // session. Register meanings are from the Injoinic IP5306 register document
  // V1.21 (revision V1.4), SYS_CTL0 bit 1 and SYS_CTL2 bits 3:2.
  // Both log lines are short on purpose: this profile shares a 1,740,800-byte
  // OTA slot with the debug build of the same image, and the boot log is not
  // worth a build failure. The SYS_CTL2 window decode stays pinned by the
  // ip5306-policy host test rather than printed here.
  if (!IP5306::holdBoostOn(M5.Power.Ip5306)) {
    m_Ip5306BoostHeld = false;
    ESP_LOGE(LOG_TAG, "IP5306 keep-on failed, display-off gated to Dim");
    return;
  }
  const uint8_t sysCtl2 = M5.Power.Ip5306.readRegister8(IP5306::REG_SYS_CTL2);
  ESP_LOGI(LOG_TAG, "IP5306 keep-on set (SYS_CTL2=0x%02x)", static_cast<unsigned>(sysCtl2));
#endif
}

bool Platform::hasGpsBackupSupply(void) {
#if defined(FURBLE_GPS_BACKUP_SUPPLY)
  return true;
#else
  return false;
#endif
}

bool Platform::hasTicklessIdle(void) {
#if defined(CONFIG_FREERTOS_USE_TICKLESS_IDLE)
  return true;
#else
  return false;
#endif
}

void Platform::waitGpsRailHold(void) {
  // A GPS receiver is still inside the second a $CFGSAVE is owed (UC 3.3 Table
  // 3-24 page 47). The deadline is at most a second or two out; the cap only
  // keeps a stale or wrapped value from stalling the power off. The GPS task
  // clears the hold itself, so nothing here erases one published meanwhile.
  const uint32_t start = tick();
  for (uint32_t until = s_GpsRailHold.load();
       (until != 0) && (static_cast<int32_t>(tick() - until) < 0)
       && ((tick() - start) < GPS_RAIL_HOLD_MAX_MS);
       until = s_GpsRailHold.load()) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

bool Platform::powerOff(void) {
  // Refuse before any teardown. TimeKeeper::flush() is harmless, but the SD
  // unmount is one way: a caller that must stay alive would be left without its
  // card. See plans/349-waveshare-board-row.md.
  if (PlatformPolicy::powerOffAction(Board::profile().powerOffPath)
      == PlatformPolicy::PowerOffAction::REFUSE) {
    ESP_LOGW(LOG_TAG, "Power off refused, the %s profile has no power-off path",
             Board::profile().name);
    return false;
  }

  // From here no GPS save may start; one that started already is waited out
  // just before the cut.
  const PoweringOff poweringOff;
  TimeKeeper::getInstance().flush();
  // the SD writer task closes the track and unmounts, wait for it to finish
  if (!SD::getInstance().powerOff()) {
    // Cutting the rail with the track still open loses its tail and leaves the
    // filesystem dirty. Leave the watchdog as the user set it and stay alive.
    ESP_LOGW(LOG_TAG, "SD writer did not acknowledge, refusing to power off");
    return false;
  }
  waitGpsRailHold();

#if FURBLE_HAS_M5PM1
  const bool wasArmed = m_WatchdogEnabled;
  watchdogEnable(false);

  // The first M5PM1 access after its idle sleep fails and only wakes it, so
  // go through the retry helper. On success the rail drops mid-call.
  if (m5pm1Access([this]() { return m_M5PM1.shutdown(); })) {
    return true;
  }

  ESP_LOGW(LOG_TAG, "M5PM1 shutdown refused, staying alive");
  if (wasArmed) {
    watchdogEnable(true);
  }
  return false;
#elif FURBLE_HAS_AXP2101_HAL
  // Soft power off keeps VRTC up while VBAT is present (datasheet revision 1.0
  // section 6.5.4), so the GNSS backup supply survives the cut. A return means
  // the PMIC refused the command or the bus failed, and the device stays awake
  // so the user can try again.
  if (!g_AxpReady) {
    ESP_LOGW(LOG_TAG, "AXP2101 unavailable, power off refused");
    return false;
  }
  // The key interrupts off and REG 49 drained first, as the vendor does before
  // it sleeps the PMIC (LilyGo-LoRa-Series LoRaBoards.cpp:372-376, "Clear the
  // PMU interrupt status before sleeping"). A status bit latches only while its
  // enable is set (section 6.12.1), so the release of the press that got here
  // cannot leave the next boot a phantom edge (AXP2101.h, powerOff()).
  HAL::AXP2101::PowerKey drained = {};
  (void)axp().pmic.enablePowerKeyIrq(false);
  (void)axp().pmic.readPowerKey(drained);
  if (axp().pmic.powerOff()) {
    return true;
  }
  // Still awake: the key is an input again.
  (void)axp().pmic.enablePowerKeyIrq(true);
  ESP_LOGW(LOG_TAG, "AXP2101 power off refused, staying alive");
  return false;
#else
  // M5.Power.powerOff() sleeps the panel, clears the IP5306 boost keep-on bit
  // when the PMIC is one, and then deep sleeps. On the Core that clear is the
  // cut: the sleeping load falls under the 45 mA light-load threshold and the
  // charger removes the boost after its SYS_CTL2 window. On an AXP192 board the
  // PMIC cuts the rail outright. Neither returns, so a return here means the
  // PMIC refused.
  M5.Power.powerOff();
  return true;
#endif
}

#if !FURBLE_HAS_M5PM1
void Platform::setDisplayOff(bool off) {
  (void)off;
}
#endif

namespace {

/**
 * The ESP32 pin the IMU interrupt reaches on this board, or GPIO_NUM_NC.
 *
 * M5StickC and M5StickC Plus: GPIO35 carries one open-drain active-low net with
 * three sources: the MPU6886 INT, the BM8563 INT (the RTC alarm and countdown),
 * and the AXP192 IRQ output. M5Unified's AXP192 init leaves the power-key IRQ
 * enabled (IRQ enable 3, reg 0x42 = 0x03), so a power-key press also pulls the
 * net low until its status is read. GPIO35 is input only on the ESP32 and has
 * no internal pull of any kind, so it relies entirely on the board's external
 * pull-up.
 *
 * A low level therefore cannot be attributed to one source. Masking the AXP192
 * source is not an option: the same enable bit produces the power-key status in
 * reg 0x46 that M5Unified reads for M5.BtnPWR, and `Platform::update()` builds
 * the PMIC click streak from that button, so the power key would go dead while
 * motion wake is armed. Every low level is treated as "the device should be
 * awake": correct for motion, and the intended response to a button press as
 * well. That is also why the hardware gate reads the line instead of trusting
 * it as an IMU-only signal.
 *
 * M5StickS3: the BMI270 INT1 does not reach the SoC. It goes to M5PM1 GPIO4,
 * and the PMIC drives PYG1_IRQ into GPIO13. That pin is a normal GPIO and does
 * take an internal pull-up, which is configured below.
 */
// Counted from a latched flag, never from a GPIO interrupt.
//
// The first version of this installed gpio_set_intr_type(GPIO_INTR_ANYEDGE) on
// the wake pin. That silently disabled the wake source: gpio_set_intr_type and
// gpio_wakeup_enable both write hw->pin[n].int_type, and the IDF refuses an
// edge type on a wakeup pin ("GPIO wakeup only supports level mode"), so the
// counter cancelled the level wake it existed to measure. Nothing may touch the
// wake pin's interrupt type.
//
// Both boards already latch the event somewhere the poll can read without
// touching the pin configuration: the M5StickS3 in the PMIC's GPIO IRQ status,
// and the StickC family in the MPU6886's own latched interrupt, which holds the
// line until the status register is read.
uint32_t g_MotionWakeEdges = 0;

/** The board's motion wake path, NONE when this image cannot drive it. */
Board::MotionWake motionWakeKind(void) {
  const auto kind = Board::profile().motionWake;
  // The PMIC path needs the M5PM1 driver, which only its image carries.
  if ((kind == Board::MotionWake::PMIC_GPIO) && !FURBLE_HAS_M5PM1) {
    return Board::MotionWake::NONE;
  }
  return kind;
}

gpio_num_t motionWakeGpio(void) {
  if (motionWakeKind() == Board::MotionWake::NONE) {
    return GPIO_NUM_NC;
  }
  return static_cast<gpio_num_t>(Board::profile().motionWakePin);
}

}  // namespace

bool Platform::armMotionWake(void) {
  if (m_MotionWakeArmed) {
    return true;
  }

  gpio_num_t gpio = GPIO_NUM_NC;
  switch (motionWakeKind()) {
    case Board::MotionWake::DIRECT:
      gpio = motionWakeGpio();
      break;

#if FURBLE_HAS_M5PM1
    case Board::MotionWake::PMIC_GPIO:
    {
      // Clear both IRQ status latches before the level wake is armed. The
      // M5PM1 holds its aggregated IRQ line low until the IRQ Status is
      // cleared, and Status 2 carries 5VIN insert and remove, which nothing
      // here consumes. Clearing only Status 1 is what left a USB insert or
      // removal asserting the line for the rest of the session.
      if (!m5pm1Access([this]() {
            return m_M5PM1.gpioSet(M5PM1_GPIO_NUM_4, M5PM1_GPIO_MODE_INPUT, 0, M5PM1_GPIO_PULL_UP,
                                   M5PM1_GPIO_DRIVE_PUSHPULL);
          })
          || !m5pm1Access(
              [this]() { return m_M5PM1.gpioSetFunc(M5PM1_GPIO_NUM_4, M5PM1_GPIO_FUNC_IRQ); })
          || !clearPmicIrqLatches() || !m5pm1Access([this]() {
               return m_M5PM1.irqSetGpioMask(M5PM1_IRQ_GPIO4, M5PM1_IRQ_MASK_DISABLE);
             })
          || !m5pm1Access([this]() { return m_M5PM1.gpioSetWakeEnable(M5PM1_GPIO_NUM_4, true); })
          || !m5pm1Access([this]() {
               return m_M5PM1.gpioSetWakeEdge(M5PM1_GPIO_NUM_4, M5PM1_GPIO_WAKE_FALLING);
             })) {
        return false;
      }

      gpio = motionWakeGpio();
      break;
    }
#endif

    default:
      return false;
  }

  if (gpio == GPIO_NUM_NC) {
    return false;
  }

  gpio_config_t config = {};
  config.pin_bit_mask = 1ULL << static_cast<uint32_t>(gpio);
  config.mode = GPIO_MODE_INPUT;
  // Every source on this net is open-drain active low, so the line needs a
  // pull-up to return to idle. GPIO35 on the StickC family is input only with
  // no internal pull and depends on the board's external pull-up on the shared
  // net that carries the IMU INT, the BM8563 INT and the AXP192 IRQ; every
  // other pin here takes the internal one.
  config.pull_up_en = (gpio == GPIO_NUM_35) ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE;
  config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  config.intr_type = GPIO_INTR_DISABLE;
  if ((gpio_config(&config) == ESP_OK) && (gpio_wakeup_enable(gpio, GPIO_INTR_LOW_LEVEL) == ESP_OK)
      && (esp_sleep_enable_gpio_wakeup() == ESP_OK)) {
    g_MotionWakeEdges = 0;
    m_MotionWakeArmed = true;
    return true;
  }
#if FURBLE_HAS_M5PM1
  if (motionWakeKind() == Board::MotionWake::PMIC_GPIO) {
    m5pm1Access([this]() { return m_M5PM1.gpioSetWakeEnable(M5PM1_GPIO_NUM_4, false); });
    m5pm1Access(
        [this]() { return m_M5PM1.irqSetGpioMask(M5PM1_IRQ_GPIO4, M5PM1_IRQ_MASK_ENABLE); });
  }
#endif
  return false;
}

void Platform::disarmMotionWake(void) {
  if (!m_MotionWakeArmed) {
    return;
  }

  gpio_num_t gpio = GPIO_NUM_NC;
  switch (motionWakeKind()) {
    case Board::MotionWake::DIRECT:
      gpio = motionWakeGpio();
      break;
#if FURBLE_HAS_M5PM1
    case Board::MotionWake::PMIC_GPIO:
      gpio = motionWakeGpio();
      m5pm1Access([this]() { return m_M5PM1.gpioSetWakeEnable(M5PM1_GPIO_NUM_4, false); });
      m5pm1Access(
          [this]() { return m_M5PM1.irqSetGpioMask(M5PM1_IRQ_GPIO4, M5PM1_IRQ_MASK_ENABLE); });
      // Both latches, so a 5VIN event that arrived while armed does not leave
      // the line asserted after the wake source is gone.
      (void)clearPmicIrqLatches();
      break;
#endif
    default:
      break;
  }

  if (gpio != GPIO_NUM_NC) {
    gpio_wakeup_disable(gpio);
  }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  m_MotionWakeArmed = false;
}

bool Platform::motionWakeAsserted(void) const {
  if (!m_MotionWakeArmed) {
    return false;
  }

#if FURBLE_HAS_M5PM1
  if (motionWakeKind() == Board::MotionWake::PMIC_GPIO) {
    // The BMI270 interrupt never reaches the SoC. GPIO13 carries the PMIC's
    // aggregated IRQ, so reading it answers "did the PMIC raise something",
    // not "is the IMU asserting". The IMU line itself is M5PM1 GPIO4, so read
    // that: it is what gate steps 1 and 2 are actually asking about.
    uint8_t level = 1;
    auto *self = const_cast<Platform *>(this);
    if (!self->m5pm1Access(
            [self, &level]() { return self->m_M5PM1.gpioGetInput(M5PM1_GPIO_NUM_4, &level); })) {
      return false;
    }
    return level == 0;
  }
#endif

  const gpio_num_t gpio = motionWakeGpio();
  if (gpio == GPIO_NUM_NC) {
    return false;
  }
  // Active low: asserted is a zero on the pin.
  return gpio_get_level(gpio) == 0;
}

bool Platform::motionWakeSample(void) {
  if (!m_MotionWakeArmed) {
    return false;
  }

#if FURBLE_HAS_M5PM1
  if (motionWakeKind() == Board::MotionWake::PMIC_GPIO) {
    // The PMIC latches a GPIO4 edge in its IRQ status. Read and clear it: the
    // flag is what makes a fast INT1 train visible to a one-second poll, and
    // clearing it is also what stops a latched status from holding PYG1_IRQ
    // asserted and blocking light sleep.
    uint8_t status = 0;
    if (!m5pm1Access(
            [this, &status]() { return m_M5PM1.irqGetGpioStatus(&status, M5PM1_CLEAN_ONCE); })) {
      return false;
    }
    // Status 1 is not the only latch that holds PYG1_IRQ low. A 5VIN insert or
    // removal latches Status 2, which nothing consumes, and the line then
    // stays asserted while this poll keeps reporting an idle IMU. Clear it
    // here as well; Status 1 is left to the read above so an edge that arrives
    // between the two accesses is not discarded.
    (void)m5pm1Access([this]() { return m_M5PM1.irqClearSysAll(); });
    if ((status & M5PM1_IRQ_GPIO4) == 0) {
      return false;
    }
    g_MotionWakeEdges++;
    return true;
  }
#endif

  const gpio_num_t gpio = motionWakeGpio();
  if (gpio == GPIO_NUM_NC) {
    return false;
  }
  // The MPU6886 interrupt is latched in the sensor, so the line holds until the
  // status register is read and a poll-rate sample is meaningful. Active low,
  // and shared with the BM8563 and the AXP192 IRQ, so this counts a button press
  // as activity too. See the wake pin comment above for why that is intended.
  if (gpio_get_level(gpio) != 0) {
    return false;
  }
  g_MotionWakeEdges++;
  return true;
}

uint32_t Platform::motionWakeEdges(void) const {
  return g_MotionWakeEdges;
}

uint32_t Platform::getM5PM1RetryCount(void) const {
  return m_M5PM1RetryCount;
}

void Platform::clearMotionWake(void) {
  if (!m_MotionWakeArmed) {
    return;
  }
#if FURBLE_HAS_M5PM1
  if (motionWakeKind() == Board::MotionWake::PMIC_GPIO) {
    // m5pm1Access retries once, which is the documented behaviour of the first
    // transaction after the PMIC's idle sleep, and a wake is exactly when that
    // first transaction happens.
    (void)clearPmicIrqLatches();
  }
#endif
}

bool Platform::canTimedWake(void) {
  switch (Board::profile().timedWake) {
    case Board::TimedWake::PMIC_TIMER:
      // the timer is driven through the M5PM1 driver, only its image has it
      return FURBLE_HAS_M5PM1 != 0;
    case Board::TimedWake::RTC_ALARM:
      return M5.Rtc.isEnabled();
    default:
      return false;
  }
}

bool Platform::powerOffUntil(uint32_t seconds) {
  if (seconds == 0) {
    return powerOff();
  }
  // no GPS save may start from here; one in its second is waited out at the cut
  const PoweringOff poweringOff;

  // A recent GPS or NTP correction may still be inside the RTC write interval.
  // Checkpoint it before a timed shutdown so the resumed deadline is not based
  // on an older RTC value.
  TimeKeeper::getInstance().flush();

#if FURBLE_HAS_M5PM1
  if (Board::profile().timedWake == Board::TimedWake::PMIC_TIMER) {
    const bool watchdogWasEnabled = m_WatchdogEnabled;
    const auto restoreWatchdog = [this, watchdogWasEnabled]() {
      if (watchdogWasEnabled && !watchdogEnable(true)) {
        ESP_LOGE(LOG_TAG, "Failed to restore M5PM1 watchdog after timed wake setup failure");
      }
    };

    if (!watchdogEnable(false)) {
      // A partial disable can leave an armed watchdog that nobody feeds, or a
      // disabled watchdog on an awake device. Restore the pre-call state.
      restoreWatchdog();
      return false;
    }

    if (!m5pm1Access(
            [this, seconds]() { return m_M5PM1.timerSet(seconds, M5PM1_TIM_ACTION_POWERON); })) {
      ESP_LOGE(LOG_TAG, "Failed to set M5PM1 wake timer");
      // timerSet() arms before its final reload write, so a reported failure
      // can still leave a timer running. Clear it before returning or a later
      // manual shutdown could wake unexpectedly.
      if (!m5pm1Access([this]() { return m_M5PM1.timerClear(); })) {
        ESP_LOGE(LOG_TAG, "Failed to clear M5PM1 wake timer after setup failure");
      }
      restoreWatchdog();
      return false;
    }

    // Predict the wall clock at the wake instant now, at the instant the timer
    // was armed: the timer fires `seconds` after this point, and the prediction
    // is the clock at this call plus that interval. The SD unmount below can
    // wait up to 8 s, so a prediction taken after it would run that much fast,
    // and the uncertainty does not cover the gap. The record is written beside
    // the marker after the unmount. It survives the ESP power-off the PMIC
    // performs and costs no NVS write, so a timelapse cycle cannot turn a timed
    // wake into flash wear. A prediction that cannot be made is not a reason to
    // refuse the sleep: the next boot then keeps the stored checkpoint clock,
    // which is what every board did before this record existed.
    uint8_t prediction[TimeKeeperPolicy::RECORD_BYTES] = {};
    const size_t predictionLength =
        TimeKeeper::getInstance().prepareTimedWake(seconds, prediction, sizeof(prediction));

    const uint32_t marker = TIMED_WAKE_MARKER;
    if (!m5pm1Access([this, &marker]() {
          return m_M5PM1.writeRtcRAM(0, reinterpret_cast<const uint8_t *>(&marker), sizeof(marker));
        })) {
      ESP_LOGE(LOG_TAG, "Failed to save M5PM1 wake marker");
      (void)m5pm1Access([this]() { return m_M5PM1.timerClear(); });
      restoreWatchdog();
      return false;
    }

    // The SD writer may still hold an open track. Unmount before the PMIC
    // removes the rail, and refuse the cut when it does not acknowledge, as the
    // manual path does (#494): a wedged writer means an open track.
    if (!SD::getInstance().powerOff()) {
      ESP_LOGW(LOG_TAG, "SD writer did not acknowledge, staying awake");
      (void)m5pm1Access([this]() { return m_M5PM1.timerClear(); });
      (void)m5pm1Access(
          [this]() { return m_M5PM1.writeRtcRAM(0, TIMED_WAKE_CLEAR, sizeof(TIMED_WAKE_CLEAR)); });
      restoreWatchdog();
      return false;
    }

    // The marker is written by now, so the record region has to end this call in
    // a state that cannot be read as this shutdown's interval. Clearing it is the
    // only answer that leaves the boot fail-closed: a marker with no record is
    // refused outright, while a marker paired with someone else's interval is the
    // one outcome that would add a wrong number to the clock.
    const auto clearRecordRegion = [this]() {
      uint8_t cleared[TimeKeeperPolicy::RECORD_BYTES] = {};
      (void)m5pm1Access([this, &cleared]() {
        return m_M5PM1.writeRtcRAM(TIMED_WAKE_RECORD_OFFSET, cleared, sizeof(cleared));
      });
    };
    if (predictionLength > 0) {
      if (!m5pm1Access([this, &prediction, predictionLength]() {
            return m_M5PM1.writeRtcRAM(TIMED_WAKE_RECORD_OFFSET, prediction,
                                       static_cast<uint8_t>(predictionLength));
          })) {
        ESP_LOGW(LOG_TAG, "Failed to save the timed wake clock prediction");
        // The write did not land, so the region may still hold the interval of an
        // earlier shutdown. Best effort by construction: a bus that refuses this
        // write usually refuses the clear too, and then there is nothing left to
        // do but leave the marker without a record for the boot to refuse.
        clearRecordRegion();
      }
    } else {
      // No prediction this time. Clear the record region anyway: a boot that
      // failed between the marker write and consumeTimedWake()'s clear can have
      // left an older record here, and the marker just written must never be
      // paired with an interval from an earlier shutdown.
      clearRecordRegion();
    }

    waitGpsRailHold();
    if (!m5pm1Access([this]() { return m_M5PM1.shutdown(); })) {
      ESP_LOGE(LOG_TAG, "Failed to shut down M5PM1 for timed wake");
      (void)m5pm1Access([this]() { return m_M5PM1.timerClear(); });
      (void)m5pm1Access(
          [this]() { return m_M5PM1.writeRtcRAM(0, TIMED_WAKE_CLEAR, sizeof(TIMED_WAKE_CLEAR)); });
      restoreWatchdog();
      return false;
    }
    return true;
  }
#endif

  if (Board::profile().timedWake == Board::TimedWake::RTC_ALARM) {
    if (!M5.Rtc.isEnabled()) {
      ESP_LOGW(LOG_TAG, "%s RTC is unavailable, staying awake", Board::profile().name);
      return false;
    }

    M5.Rtc.disableIRQ();
    M5.Rtc.clearIRQ();
    const int requested_seconds = static_cast<int>(seconds);
    const int programmed_seconds = M5.Rtc.setAlarmIRQ(requested_seconds);
    // The BM8563 has one-second resolution up to 255 seconds and minute
    // resolution above that. A late wake would miss the saved shot deadline,
    // so reject anything above the request. An early wake is safe only within
    // the resume window: the 255-minute clamp can otherwise wake hours before
    // the deadline and the resume validation clears the run. RtcCountdown
    // holds that rule, and the simulator models this block from it.
    if (!RtcCountdown::accepted(requested_seconds, programmed_seconds, TIMED_WAKE_MAX_EARLY_S)
        || !verifyBm8563Timer(requested_seconds, programmed_seconds)) {
      ESP_LOGW(LOG_TAG, "%s RTC could not program %d seconds within the resume window (got %d)",
               Board::profile().name, requested_seconds, programmed_seconds);
      clearBm8563Timer();
      M5.Rtc.disableIRQ();
      return false;
    }

    if (programmed_seconds != requested_seconds) {
      ESP_LOGI(LOG_TAG, "%s RTC will wake %d seconds early", Board::profile().name,
               requested_seconds - programmed_seconds);
    }

    if (Board::profile().powerHoldPin < 0) {
      // AXP192 boards cannot cut their own rail while VBUS is present.
      // M5Unified would fall back to a deep sleep with no wake source, and the
      // BM8563 INT only reaches the PMIC power key, not an ESP32 wake pin.
      // Stay awake instead of stranding the unit on USB power.
      if (M5.Power.getVBUSVoltage() > 0) {
        ESP_LOGW(LOG_TAG, "%s on VBUS, RTC cut refused", Board::profile().name);
        clearBm8563Timer();
        M5.Rtc.disableIRQ();
        return false;
      }
    }

#if FURBLE_HAS_OWN_PANEL
    // The panel is not M5Unified's, so it is reached through the seam.
    Display::screen().sleep();
#else
    // M5.Display, not the seam: a host test compiles this file for the wake
    // paths without an M5GFX include path, and the seam header would need one.
    M5.Display.sleep();
#endif

    const auto &board = Board::profile();

    // The SD writer may still hold an open track. The manual power-off path
    // unmounts before cutting power; a timed shutdown must do the same so a
    // board with a card in the slot does not lose its filesystem on the way
    // down. It is done after every refusal above, so a refused timed cut leaves
    // the card mounted and the device usable, and a writer that never
    // acknowledges refuses the cut the same way (#494).
    if (!SD::getInstance().powerOff()) {
      ESP_LOGW(LOG_TAG, "SD writer did not acknowledge, RTC cut refused");
      clearBm8563Timer();
      M5.Rtc.disableIRQ();
      return false;
    }

    waitGpsRailHold();
    if (board.powerHoldPin >= 0) {
      // The Plus2 releases the pin that keeps its regulator enabled.
      const auto hold = static_cast<gpio_num_t>(static_cast<uint8_t>(board.powerHoldPin));
      (void)gpio_set_direction(hold, GPIO_MODE_OUTPUT);
      (void)gpio_set_level(hold, 0);
      return true;
    }

    // No hold pin: the StickC Plus reaches sleep by a full AXP192 shutdown, and
    // its wake is the BM8563 INT coupled into the AXP192 power key through R401
    // and C401 (UNVERIFIED; the schematic was not available, plan 350). The
    // Tough reaches it the same way, with BM8563 INT on the AXP192 PWR pin in
    // the vendor pinmap and BT1 keeping the RTC counting while the PMIC is off.
    // M5Unified's AXP192 path cuts the rail and then deep sleeps, so this only
    // returns when the PMIC refused.
    M5.Power.powerOff();

    // M5Unified returned, so no cut happened and the device is still awake with
    // the alarm armed. Disarm it: the BM8563 INT is coupled to the power key on
    // these boards, so a stale alarm would press that key long after the user
    // asked for nothing.
    ESP_LOGE(LOG_TAG, "%s PMIC off returned, RTC disarmed", board.name);
    clearBm8563Timer();
    M5.Rtc.disableIRQ();
    return false;
  }

  ESP_LOGW(LOG_TAG, "Timed wake is unsupported on this board");
  return false;
}

bool Platform::consumeTimedWake(void) {
#if FURBLE_HAS_M5PM1
  if (Board::profile().timedWake == Board::TimedWake::PMIC_TIMER) {
    uint8_t wakeSource = 0;
    if (!m5pm1Access([this, &wakeSource]() {
          return m_M5PM1.getWakeSource(&wakeSource, M5PM1_CLEAN_ONCE);
        })) {
      return false;
    }

    uint32_t marker = 0;
    if (!m5pm1Access([this, &marker]() {
          return m_M5PM1.readRtcRAM(0, reinterpret_cast<uint8_t *>(&marker), sizeof(marker));
        })) {
      return false;
    }

    const bool timedWake =
        ((wakeSource & M5PM1_WAKE_SRC_TIM) != 0) && (marker == TIMED_WAKE_MARKER);

    // Read the prediction the shutdown left beside the marker, then clear the
    // whole buffer so a second boot cannot adopt the same record. Only a
    // confirmed timed wake makes the interval in it the one that elapsed; any
    // other boot discards it and keeps the stored checkpoint clock.
    uint8_t prediction[TimeKeeperPolicy::RECORD_BYTES] = {};
    const bool recordRead = m5pm1Access([this, &prediction]() {
      return m_M5PM1.readRtcRAM(TIMED_WAKE_RECORD_OFFSET, prediction,
                                static_cast<uint8_t>(sizeof(prediction)));
    });
    // Clear the whole buffer on every boot, including one where the record
    // could not be read: a record this boot could not interpret must not
    // survive to be adopted against a later marker.
    (void)m5pm1Access(
        [this]() { return m_M5PM1.writeRtcRAM(0, TIMED_WAKE_CLEAR, sizeof(TIMED_WAKE_CLEAR)); });
    if (!recordRead) {
      return false;
    }
    if (timedWake && !TimeKeeper::getInstance().adoptTimedWake(prediction, sizeof(prediction))) {
      ESP_LOGW(LOG_TAG, "Timed wake kept the stored clock");
    }
    return timedWake;
  }
#endif

  if (Board::profile().timedWake == Board::TimedWake::RTC_ALARM) {
    const bool timedWake = M5.Rtc.isEnabled() && M5.Rtc.getIRQstatus();
    M5.Rtc.disableIRQ();
    return timedWake;
  }

  return false;
}

void Platform::initBattery(void) {
  // Capabilities follow the PMIC; see the rows in src/FurbleBoard.cpp.
  const auto &board = Board::profile();
  m_BatteryCaps = board.battery;
  m_BatteryCapacity = board.batteryCapacityMah;

  ESP_LOGI(LOG_TAG, "Battery: level=%u voltage=%u current=%u charging=%u capacity=%umAh",
           m_BatteryCaps.level, m_BatteryCaps.voltage, m_BatteryCaps.current,
           m_BatteryCaps.charging, m_BatteryCapacity);
}

Platform::battery_caps_t Platform::getBatteryCaps(void) {
  return m_BatteryCaps;
}

uint16_t Platform::getBatteryCapacity(void) {
  return m_BatteryCapacity;
}

bool Platform::railSwitchable(Rail rail) {
  return (rail == Rail::EXT_5V) && Board::profile().gpsRail;
}

bool Platform::setRail(Rail rail, bool on) {
  if (!railSwitchable(rail)) {
    return false;
  }
  // The external 5 V output. On the Core2 and Tough this is one BUS_5V net
  // shared by Grove Port A and the M-Bus, so a GPS rail cut also drops every
  // other 5 V consumer on those connectors. The request is advisory: M5Unified
  // refuses an enable with no ACIN, VBUS current present and a battery at or
  // below 8 percent. The M5PM1 sleeps after an I2C idle period and the first
  // access after that only wakes it, so read back and retry once. The final
  // read tells the GPS driver whether a cut took: a receiver stopped for the
  // cut is restarted when the rail stays on.

  const std::lock_guard<std::mutex> guard(m_RailMutex);
  if (on && !m_RailAccount.held()) {
    // A switch-on with no holder would power EXT_5V with nobody accounting for
    // it, so the rail would stay up until the next boot. Clients take a hold
    // through railAcquire() instead; this entry point only re-asserts a rail a
    // holder already owns (plans/364-review-feedback.md, N4).
    ESP_LOGD(LOG_TAG, "Rail enable refused, no holder owns EXT_5V");
    return false;
  }

  if (!on && m_RailAccount.held()) {
    // Another holder needs the rail: the cut is refused and reported as one.
    // A GPS duty-cycle RAIL_OFF must not cut the infrared circuit mid-burst or
    // brown out a Grove device (plans/364).
    m_RailCutRefusals++;
    ESP_LOGW(LOG_TAG, "Rail cut refused, holders 0x%02x still need EXT_5V (refusals %lu)",
             static_cast<unsigned>(m_RailAccount.mask()),
             static_cast<unsigned long>(m_RailCutRefusals));
    return false;
  }

  return switchRailLocked(on);
}

bool Platform::railAcquire(Rail rail, RailHolder holder) {
  if (!railSwitchable(rail)) {
    return false;
  }

  const std::lock_guard<std::mutex> guard(m_RailMutex);
  if (m_RailAccount.holds(holder) && m_RailOn) {
    // Already counted and powered: nothing to write, so a repeated acquire from
    // one task cannot inflate the count.
    return true;
  }

  const bool wasHeld = m_RailAccount.held();
  const bool added = !m_RailAccount.holds(holder);
  m_RailAccount.acquire(holder);
  if (wasHeld && m_RailOn) {
    // Another holder owns the powered rail. Verify it rather than trusting the
    // cached state, because a PMIC cut that failed earlier leaves it on with
    // the cache already updated, and the reverse is what a lost update looks
    // like.
    bool on = false;
    if (readRailState(&on) && on) {
      return true;
    }
  }

  if (!switchRailLocked(true)) {
    // No power. Drop the hold only when this call added it: a hold that was
    // already counted belongs to an earlier, still wanted acquire, and dropping
    // it here would strand the rail off for a caller that never asked again.
    if (added) {
      (void)m_RailAccount.release(holder);
    }
    return false;
  }
  return true;
}

bool Platform::railRelease(Rail rail, RailHolder holder) {
  if (!railSwitchable(rail)) {
    return false;
  }

  const std::lock_guard<std::mutex> guard(m_RailMutex);
  const RailAccount::release_t decision = m_RailAccount.release(holder);
  if (decision.ignored) {
    // Not a holder: report the rail's real state rather than claiming a cut.
    return !m_RailOn;
  }

  if (!decision.cut) {
    // Another holder still needs the rail, so the cut is refused. The rail
    // stays on and the caller is told so; the GPS driver restarts a receiver it
    // stopped for a cut that did not take (include/FurbleGPS.h).
    m_RailCutRefusals++;
    ESP_LOGI(LOG_TAG, "Rail held by 0x%02x after holder %u released",
             static_cast<unsigned>(m_RailAccount.mask()), static_cast<unsigned>(holder));
    return false;
  }

  return switchRailLocked(false);
}

uint8_t Platform::railHolders(Rail rail) {
  if (!railSwitchable(rail)) {
    return 0;
  }

  const std::lock_guard<std::mutex> guard(m_RailMutex);
  return m_RailAccount.mask();
}

bool Platform::switchRailLocked(bool on) {
#if FURBLE_HAS_AXP2101_HAL
  // The only Rail is EXT_5V, and on an AXP2101 row it is the plan's GPS rail
  // (ALDO4 on the T-Beam: the GNSS VCC pin, 3.3 V, with its own enable bit and
  // no shared net). A row without one never gets here, because its profile
  // column gpsRail is false. The request is verified by reading the enable bit
  // back, so a failed cut is reported rather than assumed, and the GPS driver
  // restarts a receiver it stopped for a cut that did not take.
  const AxpPower::Plan &plan = axpPlan();
  if (!plan.hasGpsRail) {
    return false;
  }
  if (axpSwitch(plan.gpsRail, on)) {
    m_RailOn = on;
    return true;
  }
  bool state = false;
  m_RailOn = g_AxpReady && axp().pmic.railEnabled(plan.gpsRail, state) && state;
  ESP_LOGW(LOG_TAG, "GPS rail %s did not take, the rail is %s", on ? "on" : "off",
           m_RailOn ? "on" : "off");
  return false;
#elif FURBLE_HAS_M5PM1
  // Off is always allowed: input mode is the vendor default for EXT_5V and the
  // safe direction. On commits the port to output mode, which the M5Stack
  // documentation restricts to a board powered through USB or 5VIN, so the
  // interlock runs first and a refusal leaves PWR_CFG 0x06 untouched.
  if (on && !railOutputPermitted()) {
    return false;
  }

  // Two attempts: the M5PM1 sleeps after an I2C idle period and the first
  // access after that only wakes it, and m5pm1Access() already retries once
  // per transaction. The read inside updatePowerConfig() is the verdict.
  for (uint8_t attempt = 0; attempt < RAIL_ATTEMPTS; attempt++) {
    uint8_t after = 0;
    if (updatePowerConfig(PWR_CFG_EXT_5V, on ? PWR_CFG_EXT_5V : 0, nullptr, &after)
        && (((after & PWR_CFG_EXT_5V) != 0) == on)) {
      m_RailOn = on;
      return true;
    }
  }

  // Report what the PMIC really holds, never the request. A receiver stopped
  // for a cut that did not take is restarted by the caller on this false.
  uint8_t config = 0;
  m_RailOn = readPowerConfig(&config) && ((config & PWR_CFG_EXT_5V) != 0);
  ESP_LOGW(LOG_TAG, "EXT_5V %s did not take, PWR_CFG holds it %s", on ? "on" : "off",
           m_RailOn ? "on" : "off");
  return false;
#else
  // AXP192 EXTEN (StickC family) and AXP2101 BLDO2 on a Core2 v1.1, through
  // M5Unified's setExtOutput(), which owns that register alone and refuses
  // external power on a low battery with no ACIN. There is no second writer of
  // that byte, so nothing to serialize here and no PWR_CFG interlock to apply.
  // The vendor pinmap lists 5V GROVE as an AXP192 output on the StickC and Plus,
  // so EXTEN does reach the Grove 5 V pin (plans/364, plans/386).
  M5.Power.setExtOutput(on, m5::ext_PA);
  if (M5.Power.getExtOutput() != on) {
    M5.Power.setExtOutput(on, m5::ext_PA);
  }
  m_RailOn = M5.Power.getExtOutput() == on;
  return m_RailOn;
#endif
}

#if FURBLE_HAS_M5PM1
bool Platform::readPowerConfig(uint8_t *value) {
  const std::lock_guard<std::mutex> guard(m_PowerConfigMutex);
  return m5pm1Access([this, value]() { return m_M5PM1.getPowerConfig(value); });
}

bool Platform::updatePowerConfig(uint8_t mask, uint8_t value, uint8_t *before, uint8_t *after) {
  const std::lock_guard<std::mutex> guard(m_PowerConfigMutex);

  // The read and the write are one critical section: the LED policy and the
  // rail policy both modify this byte, and an interval that spans another
  // writer's read-modify-write loses that update (plans/364).
  uint8_t current = 0;
  if (!m5pm1Access([this, &current]() { return m_M5PM1.getPowerConfig(&current); })) {
    return false;
  }
  if (before != nullptr) {
    *before = current;
  }

  // M5PM1 1.0.6 setPowerConfig() performs its own masked read-modify-write of
  // PWR_CFG 0x06, so this stays the single write path for the byte.
  if (!m5pm1Access([this, mask, value]() { return m_M5PM1.setPowerConfig(mask, value); })) {
    return false;
  }

  uint8_t written = 0;
  if (!m5pm1Access([this, &written]() { return m_M5PM1.getPowerConfig(&written); })) {
    return false;
  }
  if (after != nullptr) {
    *after = written;
  }
  return true;
}

bool Platform::railOutputPermitted(void) {
  // The M5Stack EXT_5V note: the port defaults to INPUT, and in output mode
  // power may only be applied through USB or 5VIN, otherwise there is a risk of
  // short circuit and device damage (plans/364-ext5v-rail.md quotes it). The
  // port itself cannot be sensed, so the interlock refuses while an external
  // 5 V source is present at the bidirectional port or while the supply state
  // cannot be established. The failure direction is closed: a refusal leaves
  // PWR_CFG untouched and setRail() reports false.
  m5pm1_pwr_src_t source = M5PM1_PWR_SRC_UNKNOWN;
  const bool known = m5pm1Access([this, &source]() { return m_M5PM1.getPowerSource(&source); });
  // M5PM1 1.0.6 getPowerSource() returns PWR_SRC 0x04 bits 2:0 unclamped, so a
  // register that reports 4 to 7 hands back a value the vendor enumeration does
  // not define. Clamp everything above BATTERY to UNKNOWN rather than casting an
  // undefined value into the policy enumeration, whose verdict is an allowlist.
  const uint8_t reported = static_cast<uint8_t>(source);
  const PlatformPolicy::RailSupply supply =
      (known && (reported <= static_cast<uint8_t>(PlatformPolicy::RailSupply::BATTERY)))
          ? static_cast<PlatformPolicy::RailSupply>(reported)
          : PlatformPolicy::RailSupply::UNKNOWN;
  const PlatformPolicy::RailEnableVerdict verdict =
      PlatformPolicy::railEnableVerdict(known, supply);
  const PlatformPolicy::RailEnableVerdict previous = m_RailVerdict;
  m_RailVerdict = verdict;
  if (verdict != PlatformPolicy::RailEnableVerdict::ALLOW) {
    m_RailInterlockRefusals++;
    // WARN when the verdict changes, DEBUG for a repeat. Logging only the first
    // refusal of a boot hid a refusal that began minutes later, and the counter
    // is not the same thing: the console `rail status` reports both.
    if (verdict != previous) {
      ESP_LOGW(LOG_TAG, "EXT_5V output refused (%s), supply %s, refusals %lu",
               PlatformPolicy::railEnableVerdictName(verdict), known ? "known" : "unreadable",
               static_cast<unsigned long>(m_RailInterlockRefusals));
    } else {
      ESP_LOGD(LOG_TAG, "EXT_5V output refused (%s), refusals %lu",
               PlatformPolicy::railEnableVerdictName(verdict),
               static_cast<unsigned long>(m_RailInterlockRefusals));
    }
    return false;
  }

  return true;
}

bool Platform::readRailState(bool *on) {
  uint8_t config = 0;
  if (!readPowerConfig(&config)) {
    return false;
  }
  *on = (config & PWR_CFG_EXT_5V) != 0;
  m_RailOn = *on;
  return true;
}
#elif FURBLE_HAS_AXP2101_HAL
bool Platform::readRailState(bool *on) {
  bool state = false;
  const AxpPower::Plan &plan = axpPlan();
  if (!g_AxpReady || !plan.hasGpsRail || !axp().pmic.railEnabled(plan.gpsRail, state)) {
    return false;
  }
  *on = state;
  m_RailOn = state;
  return true;
}
#else
bool Platform::readRailState(bool *on) {
  *on = M5.Power.getExtOutput() != 0;
  m_RailOn = *on;
  return true;
}
#endif

uint32_t Platform::getBatteryFailCount(void) {
  return m_M5PM1FailCount;
}

Platform::battery_t Platform::readBattery(void) {
  battery_t battery = {0, 0, 0, false};

#if FURBLE_HAS_AXP2101_HAL
  // The AXP2101 E-gauge percentage is only meaningful with a battery present
  // and the gauge enabled, and batteryPercent() refuses both cases (datasheet
  // revision 1.0 section 6.13.2.88). There is no current sense on the part, so
  // the current cap stays 0.
  if (!g_AxpReady) {
    return battery;
  }
  const AxpPower::Battery reading = AxpPower::readBattery(axp().pmic);
  if (m_BatteryCaps.level && reading.levelValid) {
    battery.level = reading.level;
  }
  if (m_BatteryCaps.voltage && reading.voltageValid) {
    battery.voltage = reading.millivolts;
  }
  if (m_BatteryCaps.charging) {
    battery.charging = reading.charging;
  }
  return battery;
#elif FURBLE_HAS_BATTERY_ADC
  // Voltage only, decoded through the T-Deck's 2:1 divider. The row claims no
  // level, current or charging field, so no percentage curve is invented here.
  if (m_BatteryCaps.voltage) {
    uint16_t mv = 0;
    if (BatteryAdc::readMillivolts(batteryAdcPort(), mv)) {
      battery.voltage = mv;
    }
  }
  return battery;
#else
  if (m_BatteryCaps.level) {
    int32_t level = M5.Power.getBatteryLevel();
    battery.level = (level > 0) ? level : 0;
  }

#if FURBLE_HAS_M5PM1
  // the M5PM1 reports voltage and charge status, but no battery current
  if (m_BatteryCaps.voltage) {
    uint16_t mv = 0;
    if (m5pm1Access([this, &mv]() { return m_M5PM1.readVbat(&mv); })) {
      battery.voltage = mv;
    }
  }

  if (m_BatteryCaps.charging) {
    // charge status is on M5PM1 GPIO0, active low
    uint8_t charging = 1;
    if (m5pm1Access(
            [this, &charging]() { return m_M5PM1.gpioGetInput(M5PM1_GPIO_NUM_0, &charging); })) {
      battery.charging = (charging == 0);
    }
  }
#else
  if (m_BatteryCaps.voltage) {
    int32_t mv = M5.Power.getBatteryVoltage();
    battery.voltage = (mv > 0) ? mv : 0;
  }

  if (m_BatteryCaps.current) {
    battery.current = M5.Power.getBatteryCurrent();
  }

  if (m_BatteryCaps.charging) {
    battery.charging = (M5.Power.isCharging() == m5::Power_Class::is_charging_t::is_charging);
  }
#endif

  return battery;
#endif
}

Platform::battery_sample_t Platform::sampleBattery(void) {
  const std::lock_guard<std::mutex> guard(m_BatteryMutex);
  const auto &caps = m_BatteryCaps;
  const battery_t battery = readBattery();

  if (!m_BatterySampleInitialized) {
    m_BatterySample.meanLevel = battery.level;
    m_BatterySample.meanVoltage = battery.voltage;
    m_BatterySample.meanCurrent = battery.current;
    m_BatterySampleInitialized = true;
  } else {
    m_BatterySample.meanLevel += (battery.level - m_BatterySample.meanLevel) / 4.0f;
    if (caps.voltage) {
      m_BatterySample.meanVoltage += (battery.voltage - m_BatterySample.meanVoltage) / 4.0f;
    }
    if (caps.current) {
      m_BatterySample.meanCurrent += (battery.current - m_BatterySample.meanCurrent) / 12.0f;
    }
  }

  m_BatterySample.battery = battery;
  m_BatterySample.displayLevel = lroundf(m_BatterySample.meanLevel);
  return m_BatterySample;
}

Platform::battery_sample_t Platform::getBatterySample(void) const {
  const std::lock_guard<std::mutex> guard(m_BatteryMutex);
  return m_BatterySample;
}

Platform::battery_status_t Platform::getBatteryStatus(void) {
  battery_status_t raw = {};
#if FURBLE_HAS_AXP2101_HAL
  // The same registers readBattery() uses, taken once here so the status page
  // and the companion report the sample the policy acts on. VBUS good is a
  // status bit (REG 00 bit 5, section 6.13.2.1), not a voltage, so the
  // reported VBUS level is the battery voltage the gauge gives and the adapter
  // state is what the bit says; BatteryStatus::vbus() only carries a level on
  // boards that can measure the port.
  AxpPower::Battery reading = {};
  if (g_AxpReady) {
    reading = AxpPower::readBattery(axp().pmic);
  }
  raw.level = reading.levelValid ? reading.level : 0;
  raw.voltage = reading.voltageValid ? reading.millivolts : 0;
  raw.current = 0;
  raw.charging = static_cast<int>(reading.charging);
  battery_status_t status = BatteryStatus::gate(getBatteryCaps(), raw);
  status.vbus = BatteryStatus::vbus(true, (reading.vbusValid && reading.vbus) ? raw.voltage : 0);
  return status;
#elif FURBLE_HAS_BATTERY_ADC
  // The same voltage-only reading the policy uses; the divider has no charge
  // or VBUS sense, so those fields stay unknown.
  const battery_t battery = readBattery();
  raw.level = battery.level;
  raw.voltage = battery.voltage;
  raw.current = battery.current;
  raw.charging = battery.charging;
  battery_status_t status = BatteryStatus::gate(getBatteryCaps(), raw);
  status.vbus = BatteryStatus::vbus(false, 0);
  return status;
#else
  raw.level = M5.Power.getBatteryLevel();
  raw.voltage = M5.Power.getBatteryVoltage();
  raw.current = M5.Power.getBatteryCurrent();
  raw.charging = static_cast<int>(M5.Power.isCharging()) == 1;
  battery_status_t status = BatteryStatus::gate(getBatteryCaps(), raw);
#if FURBLE_HAS_VBUS_SENSE
  status.vbus = BatteryStatus::vbus(true, M5.Power.getVBUSVoltage());
#else
  // The board exposes no software-readable VBUS/PoE telemetry.
  status.vbus = BatteryStatus::vbus(false, 0);
#endif
  return status;
#endif
}

void Platform::update(void) {
  M5.update();
#if FURBLE_HAS_M5PM1
  // The UI calls update() every 5 ms, or up to every 20 ms with the panel
  // off. Reading the PMIC button on every 5 ms pass is about 200 I2C
  // transactions per second for a human-speed input; 50 Hz is plenty and cuts
  // the bus traffic tenfold.
  const uint32_t now = tick();
  if (PlatformPolicy::pm1PollDue(now, m_LastPm1PollMs)) {
    m_LastPm1PollMs = now;
    bool b = false;
    if (m_M5PM1.btnGetState(&b) == M5PM1_OK) {
      M5.BtnPWR.setRawState(tick(), b);
    }
  }
  watchdogFeed();
#elif FURBLE_HAS_AXP2101_HAL
  // The power key is one of the board's two inputs. The PMIC latches a short
  // press, a long press and both edges, and reading the status register clears
  // them, so one poll feeds the UI role the row names (LilyGo::Buttons, which
  // turns the edges into a held level and taps) and the short presses
  // getPWRClickCount() counts. M5.BtnPWR is not fed: no LilyGO input path reads
  // it, and the UI's long press is timed on the Buttons level. 50 Hz matches the
  // M5PM1 poll: faster is bus traffic for a human-speed input, slower can drop an
  // edge. The latch was drained at bring-up, so the first poll reports only
  // what happened on this boot.
  const uint32_t now = tick();
  if (PlatformPolicy::pm1PollDue(now, g_AxpPollMs)) {
    g_AxpPollMs = now;
    HAL::AXP2101::PowerKey key = {};
    if (g_AxpReady && axp().pmic.readPowerKey(key)) {
      LilyGo::Buttons::getInstance().pmicKey(key.falling, key.rising, key.shortPress,
                                             key.longPress);
      if (key.shortPress) {
        if ((now - m_PMICClickTime) < PWR_CLICK_THRESHOLD_MS) {
          m_PMICClickCount++;
        } else {
          m_PMICClickCount = 1;
        }
        m_PMICClickTime = now;
      }
    }
  }
#else
  if (m_PMICHack && M5.BtnPWR.wasClicked()) {
    // fake PMIC button as actual button, record the click streak
    uint32_t now = tick();
    if (now - m_PMICClickTime < PWR_CLICK_THRESHOLD_MS) {
      m_PMICClickCount++;
    } else {
      m_PMICClickCount = 1;
    }
    m_PMICClickTime = now;
  }
#endif
}
}  // namespace Furble
