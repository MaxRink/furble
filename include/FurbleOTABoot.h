#ifndef FURBLE_OTA_BOOT_H
#define FURBLE_OTA_BOOT_H

namespace Furble {
namespace OTABoot {

/**
 * Runtime side of the OTA rollback health check (plans/125).
 *
 * The policy is OTA::BootMonitor in FurbleOTA.h. This seam only reads the
 * probes and performs the action the monitor returns: it marks a
 * PENDING_VERIFY image valid once every health gate passes inside the 60 s
 * window, and marks it invalid and restarts into the previous slot when a gate
 * is still failing at the deadline. A factory image, a slot without an otadata
 * record and an image that is already valid settle on the first evaluation and
 * are never written.
 */

/** Read the running slot. app_main calls it once, after the control task. */
void arm(void);

/**
 * Count one service loop pass and act on the verdict. UI::task and the
 * headless vUITask call it at the end of every pass, outside every lock,
 * because a rollback restarts through Platform::restart().
 */
void service(void);

}  // namespace OTABoot
}  // namespace Furble

#endif  // FURBLE_OTA_BOOT_H
