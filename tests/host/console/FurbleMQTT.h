#ifndef FURBLE_HOST_MQTT_H
#define FURBLE_HOST_MQTT_H

namespace Furble {

/**
 * The MQTT client the console reaches in an MQTT image, doubled for
 * `console_commands_mqtt_test`. The console only queues work on it, so the
 * double reports no broker and accepts every request.
 */
class MQTT {
 public:
  static MQTT &getInstance(void) {
    static MQTT instance;
    return instance;
  }
  bool isConfigured(void) const { return false; }
  bool isConnected(void) const { return false; }
  void reloadSetting(void) { reloadSettingCalls++; }
  void disconnect(void) {}
  void clearDiscovery(void) {}

  // Counted so a test can prove a write path reloads the live client cache.
  inline static size_t reloadSettingCalls = 0;
};

}  // namespace Furble

#endif
