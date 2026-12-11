#ifndef FURBLE_PLATFORM_SHIM_SD_H
#define FURBLE_PLATFORM_SHIM_SD_H

namespace Furble {
class SD {
 public:
  static SD &getInstance(void);
  bool powerOff(void);
  /** What Platform::gpsSaveAllowed() answered when the teardown reached the SD handshake. */
  inline static bool gpsSaveAllowedAtPowerOff = true;
};
}  // namespace Furble

#endif
