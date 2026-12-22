#include "FurbleEthernet.h"

#include <memory>
#include <mutex>
#include <utility>

#if defined(ESP_PLATFORM) && defined(FURBLE_ETHERNET)
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_eth.h>
#include <esp_eth_mac_spi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_rom_sys.h>
#endif

namespace Furble {

namespace {

std::mutex g_StateMutex;
// Serialize transport lifecycle calls. The state mutex cannot cover init(),
// start(), or stop() because transports may synchronously emit callbacks.
std::mutex g_LifecycleMutex;
std::unique_ptr<Ethernet::Transport> g_OwnedTransport;
Ethernet::Transport *g_Transport = nullptr;
Ethernet::NetworkUpCallback g_NetworkUpCallback;
bool g_Initialized = false;
bool g_LinkUp = false;
bool g_Connected = false;
// The last GOT_IP address drives the network-up callback and remains the
// address source only for a transport that reports no live address.
std::string g_IP;
uint64_t g_LifecycleEpoch = 0;

void handleTransportEvent(Ethernet::Transport::Event event,
                          const std::string &ip,
                          uint64_t lifecycleEpoch) {
  Ethernet::NetworkUpCallback callback;
  std::string callbackIP;

  {
    std::lock_guard<std::mutex> lock(g_StateMutex);
    if (!g_Initialized || lifecycleEpoch != g_LifecycleEpoch) {
      return;
    }

    switch (event) {
      case Ethernet::Transport::Event::LINK_UP:
        g_LinkUp = true;
        g_Connected = false;
        g_IP.clear();
        break;

      case Ethernet::Transport::Event::LINK_DOWN:
        g_LinkUp = false;
        g_Connected = false;
        g_IP.clear();
        break;

      case Ethernet::Transport::Event::GOT_IP:
        if (g_LinkUp && !ip.empty()) {
          const bool wasConnected = g_Connected;
          const bool changedIP = g_IP != ip;
          g_Connected = true;
          g_IP = ip;
          if (!wasConnected || changedIP) {
            callback = g_NetworkUpCallback;
            callbackIP = g_IP;
          }
        }
        break;

      case Ethernet::Transport::Event::IP_LOST:
        g_Connected = false;
        g_IP.clear();
        break;
    }
  }

  if (callback) {
    callback(callbackIP);
  }
}

bool initializeTransport(Ethernet::Transport &transport,
                         std::unique_ptr<Ethernet::Transport> ownedTransport) {
  std::lock_guard<std::mutex> lifecycleLock(g_LifecycleMutex);
  uint64_t lifecycleEpoch;
  {
    std::lock_guard<std::mutex> lock(g_StateMutex);
    if (g_Initialized) {
      return true;
    }

    g_OwnedTransport = std::move(ownedTransport);
    g_Transport = &transport;
    lifecycleEpoch = ++g_LifecycleEpoch;
    g_Initialized = true;
    g_LinkUp = false;
    g_Connected = false;
    g_IP.clear();
  }

  const Ethernet::Transport::EventCallback eventCallback =
      [lifecycleEpoch](Ethernet::Transport::Event event, const std::string &ip) {
        handleTransportEvent(event, ip, lifecycleEpoch);
      };

  if (!transport.init(eventCallback) || !transport.start()) {
    {
      std::lock_guard<std::mutex> lock(g_StateMutex);
      g_Initialized = false;
      ++g_LifecycleEpoch;
      g_Transport = nullptr;
      g_LinkUp = false;
      g_Connected = false;
      g_IP.clear();
    }
    transport.stop();
    std::lock_guard<std::mutex> lock(g_StateMutex);
    g_OwnedTransport.reset();
    return false;
  }

  return true;
}

#if defined(ESP_PLATFORM) && defined(FURBLE_ETHERNET)

constexpr const char *LOG_TAG = "ethernet";
constexpr int ETH_SPI_SCLK_GPIO = 13;
constexpr int ETH_SPI_MOSI_GPIO = 11;
constexpr int ETH_SPI_MISO_GPIO = 12;
constexpr int ETH_SPI_CS_GPIO = 14;
constexpr int ETH_SPI_INT_GPIO = 10;
constexpr int ETH_SPI_RST_GPIO = 9;
constexpr int ETH_SPI_CLOCK_HZ = 20 * 1000 * 1000;
// WIZnet W5500 datasheet v1.1.0 section 5.5.1, figure 22 and table 2: RESETn
// must stay low for at least 500 us. eth_phy_config_t does declare
// hw_reset_assert_time_us (esp_eth_phy.h:276-283), but only the 802.3-derived
// PHYs read it. The pinned ESP-IDF W5500 PHY hardcodes 100 us in
// w5500_reset_hw() (esp_eth_phy_w5500.c:152-164) and its only knob is
// reset_gpio_num, so the transport drives the pulse itself and passes -1 to
// keep the PHY off the pin.
constexpr uint32_t W5500_RESET_LOW_US = 500;

class EspEthTransport final: public Ethernet::Transport {
 public:
  // Firmware builds with -fno-exceptions, so nothing can escape stop().
  ~EspEthTransport() override { stop(); }  // NOLINT(bugprone-exception-escape)

  bool init(EventCallback callback) override {
    {
      std::lock_guard<std::mutex> lock(m_CallbackMutex);
      m_Callback = std::move(callback);
    }

    // Reset the W5500 before anything speaks SPI to it. esp_eth_driver_install()
    // runs the PHY hardware reset and then initialises the MAC over SPI, so the
    // pulse has to precede the install, which in turn precedes esp_eth_start().
    if (!resetW5500()) {
      return false;
    }

    spi_bus_config_t busConfig = {};
    busConfig.mosi_io_num = ETH_SPI_MOSI_GPIO;
    busConfig.miso_io_num = ETH_SPI_MISO_GPIO;
    busConfig.sclk_io_num = ETH_SPI_SCLK_GPIO;
    busConfig.quadwp_io_num = -1;
    busConfig.quadhd_io_num = -1;

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      logError("GPIO ISR service installation", err);
      return false;
    }
    // This is a process-global service. Leave it installed so another
    // subsystem can safely add a per-pin handler while Ethernet is active.

    err = spi_bus_initialize(SPI2_HOST, &busConfig, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
      logError("SPI bus initialization", err);
      return false;
    }
    m_SpiBusInitialized = true;

    spi_device_interface_config_t deviceConfig = {};
    deviceConfig.command_bits = 16;
    deviceConfig.address_bits = 8;
    deviceConfig.mode = 0;
    deviceConfig.clock_speed_hz = ETH_SPI_CLOCK_HZ;
    deviceConfig.spics_io_num = ETH_SPI_CS_GPIO;
    deviceConfig.queue_size = 20;

    eth_w5500_config_t w5500Config = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &deviceConfig);
    w5500Config.int_gpio_num = ETH_SPI_INT_GPIO;

    eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
    m_Mac = esp_eth_mac_new_w5500(&w5500Config, &macConfig);
    if (m_Mac == nullptr) {
      ESP_LOGE(LOG_TAG, "W5500 MAC creation failed");
      stop();
      return false;
    }

    eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
    // -1: the hardware reset is the 500 us pulse in resetW5500(). Handing the
    // pin to the PHY would add a second, 100 us assertion after it, which is
    // below the datasheet minimum and would leave the last reset under-spec.
    phyConfig.reset_gpio_num = -1;
    m_Phy = esp_eth_phy_new_w5500(&phyConfig);
    if (m_Phy == nullptr) {
      ESP_LOGE(LOG_TAG, "W5500 PHY creation failed");
      stop();
      return false;
    }

    esp_eth_config_t ethConfig = ETH_DEFAULT_CONFIG(m_Mac, m_Phy);
    err = esp_eth_driver_install(&ethConfig, &m_EthHandle);
    if (err != ESP_OK) {
      logError("Ethernet driver installation", err);
      stop();
      return false;
    }

    uint8_t macAddress[6] = {};
    err = esp_read_mac(macAddress, ESP_MAC_ETH);
    if (err == ESP_OK) {
      err = esp_eth_ioctl(m_EthHandle, ETH_CMD_S_MAC_ADDR, macAddress);
    }
    if (err != ESP_OK) {
      logError("Ethernet MAC address setup", err);
      stop();
      return false;
    }

    esp_netif_config_t netifConfig = ESP_NETIF_DEFAULT_ETH();
    m_Netif = esp_netif_new(&netifConfig);
    if (m_Netif == nullptr) {
      ESP_LOGE(LOG_TAG, "Ethernet netif creation failed");
      stop();
      return false;
    }

    m_NetifGlue = esp_eth_new_netif_glue(m_EthHandle);
    if (m_NetifGlue == nullptr) {
      ESP_LOGE(LOG_TAG, "Ethernet netif glue creation failed");
      stop();
      return false;
    }
    err = esp_netif_attach(m_Netif, m_NetifGlue);
    if (err != ESP_OK) {
      logError("Ethernet netif attach", err);
      stop();
      return false;
    }

    err = esp_event_handler_instance_register(
        ETH_EVENT, ESP_EVENT_ANY_ID, &EspEthTransport::eventHandler, this, &m_EthHandlerInstance);
    if (err != ESP_OK) {
      logError("Ethernet event registration", err);
      stop();
      return false;
    }

    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                              &EspEthTransport::eventHandler, this,
                                              &m_IpGotHandlerInstance);
    if (err != ESP_OK) {
      logError("Ethernet IP event registration", err);
      stop();
      return false;
    }

    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                              &EspEthTransport::eventHandler, this,
                                              &m_IpLostHandlerInstance);
    if (err != ESP_OK) {
      logError("Ethernet IP-loss event registration", err);
      stop();
      return false;
    }

    return true;
  }

  bool start(void) override {
    if (m_EthHandle == nullptr) {
      return false;
    }

    const esp_err_t err = esp_eth_start(m_EthHandle);
    if (err != ESP_OK) {
      logError("Ethernet driver start", err);
      return false;
    }
    return true;
  }

  void stop(void) override {
    if (m_IpGotHandlerInstance != nullptr) {
      const esp_err_t err = esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                                                  m_IpGotHandlerInstance);
      if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        logError("Ethernet GOT_IP event unregistration", err);
      }
      m_IpGotHandlerInstance = nullptr;
    }
    if (m_IpLostHandlerInstance != nullptr) {
      const esp_err_t err = esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                                                  m_IpLostHandlerInstance);
      if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        logError("Ethernet IP-loss event unregistration", err);
      }
      m_IpLostHandlerInstance = nullptr;
    }
    if (m_EthHandlerInstance != nullptr) {
      const esp_err_t err =
          esp_event_handler_instance_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, m_EthHandlerInstance);
      if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        logError("Ethernet event unregistration", err);
      }
      m_EthHandlerInstance = nullptr;
    }
    if (m_EthHandle != nullptr) {
      esp_eth_stop(m_EthHandle);
      esp_eth_driver_uninstall(m_EthHandle);
      m_EthHandle = nullptr;
    }
    if (m_NetifGlue != nullptr) {
      esp_eth_del_netif_glue(m_NetifGlue);
      m_NetifGlue = nullptr;
    }
    if (m_Netif != nullptr) {
      esp_netif_destroy(m_Netif);
      m_Netif = nullptr;
    }
    if (m_Phy != nullptr) {
      m_Phy->del(m_Phy);
      m_Phy = nullptr;
    }
    if (m_Mac != nullptr) {
      m_Mac->del(m_Mac);
      m_Mac = nullptr;
    }
    if (m_SpiBusInitialized) {
      spi_bus_free(SPI2_HOST);
      m_SpiBusInitialized = false;
    }
    std::lock_guard<std::mutex> lock(m_CallbackMutex);
    m_Callback = nullptr;
  }

  // Ethernet::getIP() calls this only while a GOT_IP event has connected the
  // wire and the transport is still published, so init() has finished writing
  // m_Netif and stop() has not destroyed it. Both esp-netif reads are plain
  // loads of the lwIP netif (esp_netif_lwip.c esp_netif_is_netif_up and
  // esp_netif_get_ip_info), so they are safe under the Ethernet state lock.
  std::optional<std::string> assignedAddress(void) override {
    if ((m_Netif == nullptr) || !esp_netif_is_netif_up(m_Netif)) {
      return std::string {};
    }
    esp_netif_ip_info_t info = {};
    if ((esp_netif_get_ip_info(m_Netif, &info) != ESP_OK) || (info.ip.addr == 0)) {
      return std::string {};
    }
    char ip[16] = {};
    esp_ip4addr_ntoa(&info.ip, ip, sizeof(ip));
    return std::string {ip};
  }

 private:
  /**
   * Pulse RESETn low for the datasheet minimum and release it.
   *
   * The line is left driven high: the W5500 reset is active low and the PHY no
   * longer owns the pin. Every init() pulses again, so a restart after stop()
   * resets the chip as well.
   *
   * Returns false when a GPIO call fails, so init() logs and stops instead of
   * talking SPI to a chip whose reset line it could not drive.
   */
  static bool resetW5500(void) {
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << ETH_SPI_RST_GPIO;
    config.mode = GPIO_MODE_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
      logError("W5500 RESETn pin configuration", err);
      return false;
    }
    const auto resetPin = static_cast<gpio_num_t>(ETH_SPI_RST_GPIO);
    err = gpio_set_level(resetPin, 0);
    if (err != ESP_OK) {
      logError("W5500 RESETn assertion", err);
      return false;
    }
    esp_rom_delay_us(W5500_RESET_LOW_US);
    err = gpio_set_level(resetPin, 1);
    if (err != ESP_OK) {
      logError("W5500 RESETn release", err);
      return false;
    }
    return true;
  }

  static void logError(const char *operation, esp_err_t err) {
    ESP_LOGE(LOG_TAG, "%s failed: %s (0x%x)", operation, esp_err_to_name(err),
             static_cast<unsigned>(err));
  }

  static void eventHandler(void *arg,
                           esp_event_base_t eventBase,
                           int32_t eventId,
                           void *eventData) {
    auto *transport = static_cast<EspEthTransport *>(arg);
    if (transport == nullptr) {
      return;
    }

    EventCallback callback;
    {
      std::lock_guard<std::mutex> lock(transport->m_CallbackMutex);
      callback = transport->m_Callback;
    }
    if (!callback) {
      return;
    }

    if ((eventBase == ETH_EVENT) && (eventId == ETHERNET_EVENT_CONNECTED)) {
      callback(Event::LINK_UP, "");
      return;
    }
    if ((eventBase == ETH_EVENT) && (eventId == ETHERNET_EVENT_DISCONNECTED)) {
      callback(Event::LINK_DOWN, "");
      return;
    }
    if ((eventBase == IP_EVENT) && (eventId == IP_EVENT_ETH_GOT_IP)) {
      char ip[16] = {};
      auto *gotIp = static_cast<ip_event_got_ip_t *>(eventData);
      if (gotIp != nullptr) {
        esp_ip4addr_ntoa(&gotIp->ip_info.ip, ip, sizeof(ip));
      }
      callback(Event::GOT_IP, ip);
      return;
    }
    if ((eventBase == IP_EVENT) && (eventId == IP_EVENT_ETH_LOST_IP)) {
      callback(Event::IP_LOST, "");
    }
  }

  EventCallback m_Callback;
  std::mutex m_CallbackMutex;
  esp_eth_handle_t m_EthHandle = nullptr;
  esp_eth_mac_t *m_Mac = nullptr;
  esp_eth_phy_t *m_Phy = nullptr;
  esp_netif_t *m_Netif = nullptr;
  esp_eth_netif_glue_handle_t m_NetifGlue = nullptr;
  bool m_SpiBusInitialized = false;
  esp_event_handler_instance_t m_EthHandlerInstance = nullptr;
  esp_event_handler_instance_t m_IpGotHandlerInstance = nullptr;
  esp_event_handler_instance_t m_IpLostHandlerInstance = nullptr;
};

#endif

}  // namespace

bool Ethernet::init(void) {
  {
    std::lock_guard<std::mutex> lock(g_StateMutex);
    if (g_Initialized) {
      return true;
    }
  }

#if defined(ESP_PLATFORM) && defined(FURBLE_ETHERNET)
  const esp_err_t netifError = esp_netif_init();
  if (netifError != ESP_OK && netifError != ESP_ERR_INVALID_STATE) {
    ESP_LOGE("ethernet", "Network interface initialization failed: %s (0x%x)",
             esp_err_to_name(netifError), static_cast<unsigned>(netifError));
    return false;
  }

  const esp_err_t eventError = esp_event_loop_create_default();
  if (eventError != ESP_OK && eventError != ESP_ERR_INVALID_STATE) {
    ESP_LOGE("ethernet", "Default event loop initialization failed: %s (0x%x)",
             esp_err_to_name(eventError), static_cast<unsigned>(eventError));
    return false;
  }

  auto transport = std::make_unique<EspEthTransport>();
  auto *rawTransport = transport.get();
  return initializeTransport(*rawTransport, std::move(transport));
#else
  return false;
#endif
}

bool Ethernet::init(Transport &transport) {
  return initializeTransport(transport, nullptr);
}

void Ethernet::setNetworkUpCallback(NetworkUpCallback callback) {
  std::lock_guard<std::mutex> lock(g_StateMutex);
  g_NetworkUpCallback = std::move(callback);
}

void Ethernet::stop(void) {
  std::lock_guard<std::mutex> lifecycleLock(g_LifecycleMutex);
  Ethernet::Transport *transport = nullptr;
  std::unique_ptr<Ethernet::Transport> ownedTransport;
  {
    std::lock_guard<std::mutex> lock(g_StateMutex);
    if (!g_Initialized) {
      return;
    }
    g_Initialized = false;
    ++g_LifecycleEpoch;
    g_LinkUp = false;
    g_Connected = false;
    g_IP.clear();
    transport = g_Transport;
    g_Transport = nullptr;
    ownedTransport = std::move(g_OwnedTransport);
  }

  if (transport != nullptr) {
    transport->stop();
  }
  ownedTransport.reset();
}

bool Ethernet::isConnected(void) {
  return !getIP().empty();
}

std::string Ethernet::getIP(void) {
  // Hold the state lock across the transport query: stop() clears g_Transport
  // under this lock before it stops and frees the transport, so a non-null
  // pointer here stays alive until the query returns.
  std::lock_guard<std::mutex> lock(g_StateMutex);
  if (!g_LinkUp || !g_Connected || (g_Transport == nullptr)) {
    return {};
  }
  const std::optional<std::string> liveAddress = g_Transport->assignedAddress();
  // A transport with no live address source keeps the event cache for
  // compatibility. An engaged empty answer is a real "no lease" and must not
  // fall back to the stale GOT_IP value.
  return liveAddress.has_value() ? *liveAddress : g_IP;
}

}  // namespace Furble
