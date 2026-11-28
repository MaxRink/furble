#include <iostream>
#include <map>
#include <string>

#include "FurbleControl.h"
#include "FurbleSettings.h"
#include "FurbleWebUI.h"
#include "FurbleWebUIMemory.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#if defined(FURBLE_ETHERNET)
#include "FurbleEthernet.h"
#include "eth/MockEthNetif.h"
#endif

namespace {

int failures = 0;
const std::map<std::string, std::string> validHeaders = {
    {"Authorization", "Basic ZnVyYmxlOmNvcnJlY3QgaG9yc2U="},
    {"Content-Type",  "application/json"                  },
    {"Host",          "furble.test"                       },
    {"Origin",        "https://furble.test"               },
};

void check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    failures++;
  }
}

httpd_req_t shutter(const std::string &body,
                    const std::map<std::string, std::string> &headers = validHeaders) {
  return host_webui_http::invoke(HTTP_POST, "/api/shutter", headers, body);
}

}  // namespace

int main() {
  using Furble::Control;
  auto &control = Control::getInstance();
  auto &webui = Furble::WebUI::getInstance();
  control.reset();
  host_webui_http::reset();
  host_webui_timer::reset();
  host_webui_heap::reset();
  Furble::Settings::password = "correct horse";
  Furble::Settings::passwordLoaded = true;

  // Identity persistence. A read error must not be mistaken for a missing key,
  // and a generated identity that could not be persisted must not stay cached.
  Preferences::reset();
  webui.hostResetIdentity();
  Preferences::readFail = true;
  check(!webui.hostCredentialsReady(), "a TLS identity read error keeps HTTPS closed");
  check(Preferences::values.empty(), "a read error does not overwrite the stored identity");
  Preferences::readFail = false;

  Preferences::writableOpenFail = true;
  check(!webui.hostCredentialsReady(), "a writable NVS open failure keeps HTTPS closed");
  check(Preferences::values.empty(), "an unpersisted identity is not cached");
  Preferences::writableOpenFail = false;

  check(webui.hostCredentialsReady(), "a missing identity is generated and persisted");
  check(Preferences::values.size() == 2, "the certificate and key were persisted");
  webui.hostResetIdentity();
  check(webui.hostCredentialsReady(), "a persisted identity is reused");

  // The password half of the gate is refreshed by reloadSetting(), including
  // when a companion GATT write clears the credential. The WebUI-off branch
  // must not create an identity task or write NVS.
  const auto identityBeforeGate = Preferences::values;
  Preferences::values.clear();
  webui.hostResetIdentity();
  Furble::Settings::webEnabled = false;
  Furble::Settings::password = "";
  webui.reloadSetting();
  check(!webui.hostPasswordReady(), "reloadSetting clears the cached password gate");
  check(Preferences::values.empty(), "the WebUI-off reload does not create an identity");
  Furble::Settings::password = "correct horse";
  webui.reloadSetting();
  check(webui.hostPasswordReady(), "reloadSetting restores the cached password gate");
  check(Preferences::values.empty(), "the WebUI-off reload never generates on the caller task");
  Furble::Settings::webEnabled = true;
  Preferences::values = identityBeforeGate;
  webui.hostResetIdentity();

  // The heap gate must refuse the server before allocating its task, and a
  // failed start due to memory pressure must not throw away the persisted
  // identity. Regeneration would add NVS writes to an already low heap.
  const auto persistedIdentity = Preferences::values;
  host_webui_heap::set(Furble::WebUIMemory::SERVER_INTERNAL_FREE_FLOOR - 1,
                       Furble::WebUIMemory::SERVER_INTERNAL_LARGEST_FLOOR);
  check(!webui.hostStartServer("test certificate", "test key"),
        "the WebUI started below the internal free floor");
  host_webui_heap::set(Furble::WebUIMemory::SERVER_INTERNAL_FREE_FLOOR,
                       Furble::WebUIMemory::SERVER_INTERNAL_LARGEST_FLOOR - 1);
  check(!webui.hostStartServer("test certificate", "test key"),
        "the WebUI started below the largest-block floor");
  host_webui_heap::reset();
  host_webui_http::setStartError(ESP_ERR_NO_MEM);
  check(!webui.hostStartServer("test certificate", "test key"),
        "a simulated out-of-memory start succeeded");
  host_webui_http::setStartError(ESP_OK);
  webui.hostResetIdentity();
  check(webui.hostCredentialsReady(), "an out-of-memory start discarded the identity");
  check(Preferences::values == persistedIdentity,
        "an out-of-memory start rewrote the persisted identity");
  webui.hostResetIdentity();

  check(webui.hostStartServer("test certificate", "test key"), "real WebUI server did not start");
  check(host_webui_http::lastMaxOpenSockets() == Furble::WebUI::maxOpenSockets(),
        "the WebUI start did not carry the production client socket count");

  // Settings serialization and writes. The catalog is populated by the host
  // double so this exercises redaction, typed writes and the password guard.
  const auto settingsGet = host_webui_http::invoke(HTTP_GET, "/api/settings", validHeaders, "");
  check(settingsGet.responseStatus == "200 OK", "settings GET succeeded");
  check(settingsGet.responseBody.find("\"secret\":true") != std::string::npos,
        "the companion password is marked secret");
  check(settingsGet.responseBody.find("\"set\":true") != std::string::npos,
        "the companion password is reported set");
  check(settingsGet.responseBody.find("correct horse") == std::string::npos,
        "the companion password value is redacted");
  check(settingsGet.responseBody.find("\"value\":77") != std::string::npos,
        "a non-secret setting is serialized with its value");

  const auto brightnessPost =
      host_webui_http::invoke(HTTP_POST, "/api/settings", validHeaders, R"({"id":20,"value":42})");
  check(brightnessPost.responseStatus == "200 OK", "a typed setting write succeeds");
  const auto secretPost = host_webui_http::invoke(HTTP_POST, "/api/settings", validHeaders,
                                                  R"({"id":40,"value":"nope"})");
  check(secretPost.responseStatus == "400 Bad Request",
        "the companion password is not writable through the WebUI");
  check(secretPost.responseBody.find("not writable here") != std::string::npos,
        "the password rejection names the reason");

  // Plan 342: the network gate and the status page follow the live station
  // address. A lost DHCP lease must close the gate instead of leaving the
  // server serving on a dead address, and the cached snapshot must not be
  // reported as connected.
  check(webui.hostNetworkReady(), "the network gate is closed while an address is held");
  Furble::WiFi::stationAddress = false;
  check(!webui.hostNetworkReady(), "the network gate stayed open after a lost IP");
  const auto lostStatus = host_webui_http::invoke(HTTP_GET, "/api/status", validHeaders, "");
  check(lostStatus.responseStatus == "200 OK", "status GET succeeded after a lost IP");
  check(lostStatus.responseBody.find("\"connected\":false") != std::string::npos,
        "the status page reported a lost address as connected");
  check(lostStatus.responseBody.find("\"ip\":\"\"") != std::string::npos,
        "the status page kept the stale address");
  Furble::WiFi::stationAddress = true;
  check(webui.hostNetworkReady(), "a fresh IP did not reopen the network gate");
  const auto gotStatus = host_webui_http::invoke(HTTP_GET, "/api/status", validHeaders, "");
  check(gotStatus.responseBody.find("\"connected\":true") != std::string::npos,
        "the status page did not report the fresh address as connected");
  check(gotStatus.responseBody.find("\"ip\":\"192.0.2.10\"") != std::string::npos,
        "the status page did not report the cached address");
  // Plan 342 follow-up: between the netif taking a lease and GOT_IP filling
  // the cache, the live answer is true and the cache is still empty. The page
  // must take the address from the same live read as connected.
  Furble::WiFi::cachedIp.clear();
  const auto raceStatus = host_webui_http::invoke(HTTP_GET, "/api/status", validHeaders, "");
  check(raceStatus.responseBody.find("\"connected\":true,\"ip\":\"\"") == std::string::npos,
        "the status page sent connected:true with an empty ip before GOT_IP");
  check(
      raceStatus.responseBody.find("\"connected\":true,\"ip\":\"192.0.2.10\"") != std::string::npos,
      "the status page did not report the live address before GOT_IP");
  Furble::WiFi::cachedIp = "192.0.2.10";

#if defined(FURBLE_ETHERNET)
  // A wired-only node: no station address, the production Ethernet module over
  // the host transport. The gate and the page follow the live wired address,
  // and a lease lost without IP_LOST closes both at once.
  Furble::WiFi::stationAddress = false;
  FurbleHost::MockEthNetif wired;
  check(Furble::Ethernet::init(wired), "the host Ethernet transport did not start");
  wired.emitLinkUp();
  wired.emitGotIp("198.51.100.20");
  check(webui.hostNetworkReady(), "the network gate is closed on a wired lease");
  const auto wiredStatus = host_webui_http::invoke(HTTP_GET, "/api/status", validHeaders, "");
  check(wiredStatus.responseBody.find("\"connected\":true,\"ip\":\"198.51.100.20\",\"rssi\":null")
            != std::string::npos,
        "the status page did not report the live wired address");
  wired.setAddress("");
  check(!webui.hostNetworkReady(), "the network gate stayed open after a wired lease loss");
  const auto wiredLost = host_webui_http::invoke(HTTP_GET, "/api/status", validHeaders, "");
  check(wiredLost.responseBody.find("\"connected\":false,\"ip\":\"\"") != std::string::npos,
        "the status page kept a lost wired lease");
  Furble::Ethernet::stop();
  Furble::WiFi::stationAddress = true;
#endif

  auto noAuth = validHeaders;
  noAuth.erase("Authorization");
  check(shutter(R"({"action":"press"})", noAuth).responseStatus == "401 Unauthorized",
        "unauthenticated shutter mutation was accepted");
  check(control.commands.empty(), "unauthenticated request reached Control");

  auto wrongAuth = validHeaders;
  wrongAuth["Authorization"] = "Basic ZnVyYmxlOndyb25n";
  check(shutter(R"({"action":"press"})", wrongAuth).responseStatus == "401 Unauthorized",
        "wrong-password shutter mutation was accepted");
  check(control.commands.empty(), "wrong-password request reached Control");

  auto wrongOrigin = validHeaders;
  wrongOrigin["Origin"] = "https://evil.example";
  check(shutter(R"({"action":"press"})", wrongOrigin).responseStatus == "403 Forbidden",
        "cross-origin shutter mutation was accepted");

  auto wrongType = validHeaders;
  wrongType["Content-Type"] = "text/plain";
  check(shutter(R"({"action":"press"})", wrongType).responseStatus == "415 Unsupported Media Type",
        "non-JSON shutter mutation was accepted");

  check(shutter(R"({"action":"hold","ms":1000})").responseStatus == "200 OK",
        "timed hold was rejected");
  check(control.commands.size() == 1 && control.commands.back() == Control::CMD_SHUTTER_PRESS,
        "timed hold did not enqueue press");
  host_webui_timer::elapseAndQueue(1000 * 1000);
  check(shutter(R"({"action":"release"})").responseStatus == "200 OK",
        "manual release was rejected");
  check(shutter(R"({"action":"press"})").responseStatus == "200 OK",
        "plain press after manual release was rejected");
  const size_t beforeStaleExpiry = control.commands.size();
  host_webui_timer::dispatchQueued();
  webui.hostServiceTimerEvents();
  check(control.commands.size() == beforeStaleExpiry,
        "already-dispatched hold callback released the newer plain press");

  control.deliveries.push_back({false, false, false, 0, {}});
  check(shutter(R"({"action":"release"})").responseStatus == "200 OK",
        "failed release was not retained for retry");
  const size_t beforeRejectedHold = control.commands.size();
  check(shutter(R"({"action":"hold","ms":100})").responseStatus == "409 Conflict",
        "new hold was accepted while release remained pending");
  check(control.commands.size() == beforeRejectedHold, "pending-release hold reached Control");
  control.deliveries.push_back({true, true, true, 0, {1}});
  host_webui_timer::advance(200 * 1000);
  webui.hostServiceTimerEvents();
  check(control.commands.back() == Control::CMD_SHUTTER_RELEASE,
        "pending release was not retried by the owner task");

  host_webui_timer::setStartAdvance(500);
  check(shutter(R"({"action":"hold","ms":1})").responseStatus == "200 OK",
        "1 ms hold was rejected");
  host_webui_timer::advance(500);
  webui.hostServiceTimerEvents();
  check(control.commands.back() == Control::CMD_SHUTTER_RELEASE,
        "1 ms hold expiry was lost when timer arming consumed time");

  check(shutter(R"({"action":"press"})").responseStatus == "200 OK",
        "plain press before session replacement was rejected");
  const size_t beforeReplacementPress = control.commands.size();
  control.state = Control::STATE_IDLE;
  control.targets = 0;
  control.connected = 0;
  control.session++;
  control.state = Control::STATE_ACTIVE;
  control.targets = 1;
  control.connected = 1;
  check(shutter(R"({"action":"press"})").responseStatus == "200 OK",
        "plain press after session replacement was rejected");
  check(control.commands.size() == beforeReplacementPress + 1
            && control.commands.back() == Control::CMD_SHUTTER_PRESS,
        "session replacement reused stale held ownership instead of sending a press");

  size_t shutdownCommands = control.commands.size();
  std::string shutdownStatus;
  host_webui_http::setStopHook(
      [&]() { shutdownStatus = shutter(R"({"action":"press"})").responseStatus; });
  webui.hostStopServer();
  check(shutdownStatus == "409 Conflict", "handler admitted a press during shutdown");
  check(control.commands.size() == shutdownCommands + 1
            && control.commands.back() == Control::CMD_SHUTTER_RELEASE,
        "shutdown did not release the replacement session without admitting its racing press");

  // A runtime enable without a stored identity creates the 12 KiB identity
  // task only above the identity gate. A refusal creates nothing, writes no
  // NVS and leaves the next reload free to try again.
  Preferences::values.clear();
  webui.hostResetIdentity();
  Furble::Settings::webEnabled = true;
  const size_t identityTasks = host_webui_heap::tasksCreated("webui_tls");
  host_webui_heap::set(Furble::WebUIMemory::IDENTITY_INTERNAL_FREE_FLOOR - 1,
                       Furble::WebUIMemory::IDENTITY_INTERNAL_LARGEST_FLOOR);
  webui.reloadSetting();
  check(host_webui_heap::tasksCreated("webui_tls") == identityTasks,
        "the identity task was created below the free floor");
  host_webui_heap::set(Furble::WebUIMemory::IDENTITY_INTERNAL_FREE_FLOOR,
                       Furble::WebUIMemory::IDENTITY_INTERNAL_LARGEST_FLOOR - 1);
  webui.reloadSetting();
  check(host_webui_heap::tasksCreated("webui_tls") == identityTasks,
        "the identity task was created below the largest-block floor");
  check(Preferences::values.empty(), "a refused identity task wrote NVS");
  host_webui_heap::set(Furble::WebUIMemory::IDENTITY_INTERNAL_FREE_FLOOR,
                       Furble::WebUIMemory::IDENTITY_INTERNAL_LARGEST_FLOOR);
  webui.reloadSetting();
  check(host_webui_heap::tasksCreated("webui_tls") == identityTasks + 1,
        "a refused identity task was not retried by the next reload");
  host_webui_heap::reset();

  if (failures != 0)
    return 1;
  std::cout << "webui_handler_test: PASS\n";
  return 0;
}
