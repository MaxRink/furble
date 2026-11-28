#ifndef FURBLE_PLATFORM_SHIM_SD_H
#define FURBLE_PLATFORM_SHIM_SD_H

#include <cstdint>

namespace Furble {
class SD {
 public:
  static SD &getInstance(void);
  bool powerOff(void);
  /** What Platform::gpsSaveAllowed() answered when the teardown reached the SD handshake. */
  inline static bool gpsSaveAllowedAtPowerOff = true;

  // ---- test controls -------------------------------------------------

  /** Make the next powerOff() calls advance clockMs() by this much. */
  static void setPowerOffWaitMs(uint32_t wait_ms);
  /** A virtual clock only powerOff() advances, reset by TimeKeeper::resetForTest(). */
  static uint64_t clockMs(void);
};
}  // namespace Furble

#endif
