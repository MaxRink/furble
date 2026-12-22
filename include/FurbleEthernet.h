#ifndef FURBLE_ETHERNET_H
#define FURBLE_ETHERNET_H

#include <functional>
#include <optional>
#include <string>

namespace Furble {

class Ethernet {
 public:
  /** Events emitted by the concrete Ethernet transport. */
  class Transport {
   public:
    enum class Event {
      LINK_UP,
      LINK_DOWN,
      GOT_IP,
      IP_LOST,
    };

    using EventCallback = std::function<void(Event, const std::string &)>;

    virtual ~Transport() = default;

    /** Install the event callback and prepare the transport. */
    virtual bool init(EventCallback callback) = 0;

    /** Start the transport after init has completed. */
    virtual bool start(void) = 0;

    /** Stop the transport and release its resources. */
    virtual void stop(void) = 0;

    /**
     * The live IPv4 address, or empty when the netif holds none.
     *
     * A DHCP lease loss resets the netif address at once, but esp-netif posts
     * IP_LOST only from its ip-lost timer, up to 120 s later, so the event
     * cache alone keeps a dead address. Called under the Ethernet state lock:
     * it must not block or emit a callback.
     *
     * The default returns nullopt, which means this transport has no live
     * address source and keeps the GOT_IP event cache. An engaged result is
     * authoritative: an engaged empty string is "no lease", never a request to
     * fall back to the cache, so a live transport cannot report a dead lease.
     */
    virtual std::optional<std::string> assignedAddress(void) { return std::nullopt; }
  };

  using NetworkUpCallback = std::function<void(const std::string &)>;

  Ethernet() = delete;
  ~Ethernet() = delete;

  /** Initialize the Waveshare W5500 transport. */
  static bool init(void);

  /** Initialize with an injected transport, used by host tests. */
  static bool init(Transport &transport);

  /** Register the transport-agnostic network-up callback. */
  static void setNetworkUpCallback(NetworkUpCallback callback);

  /** Stop the transport and clear the network state. */
  static void stop(void);

  /** True while getIP() returns an address. */
  static bool isConnected(void);

  /**
   * The live IPv4 address while link-up and GOT_IP have connected the wire,
   * else empty. The connection state comes from the events and the address
   * from the netif, read together under one lock, so a lost lease reads empty
   * before IP_LOST arrives and a caller never sees connected without an ip.
   */
  static std::string getIP(void);
};

using EthernetTransport = Ethernet::Transport;

}  // namespace Furble

#endif
