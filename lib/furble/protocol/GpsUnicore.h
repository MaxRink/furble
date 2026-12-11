#ifndef FURBLE_GPS_UNICORE_H
#define FURBLE_GPS_UNICORE_H

#include <cstdint>
#include <string>
#include <vector>

#include "GpsText.h"

/*
 * Unicore $CFG text commands, for the UC6580 and the UFirebird II family.
 *
 * Every builder cites its command, table and page. "UC" is the Unicore
 * "UFirebird II Series Protocol Specification", UC-04-FB2 EN R1.5, November
 * 2025, which lists UC6580, UM670A, UM680A and UM681A as applicable.
 *
 * The frame is '$' name ',' fields '*' XOR CR LF, the checksum is the XOR of
 * everything between the '$' and the '*', and an input checksum is optional but
 * checked when present (UC 3.1, pages 24 and 25). Acknowledgements carry no
 * command name: the receiver answers a bare $OK (UC 3.2, page 30) or
 * $FAIL,<code> (UC 3.2, page 31), so the seam keeps one command in flight.
 */

namespace Furble {
namespace Unicore {

using GpsText::Command;

/**
 * Fix interval bounds, milliseconds.
 *
 * Table 3-19 prints the examples 1000, 200 and 100 for MeasRate and NavRate and
 * states no range (UC 3.3, page 43), so the bounds are furble's own: the
 * shortest interval its GPS_RATE ladder asks for, 100 ms (include/FurbleGPS.h,
 * RATE_MS), and one second, which is the table's first example. The 50 in that
 * table is the DRNavRate 20 Hz example and is not a navigation rate.
 */
constexpr uint16_t NAV_RATE_MIN_MS = 100;
constexpr uint16_t NAV_RATE_MAX_MS = 1000;

/**
 * Message class 0 configures four ports or queries the current one (UC 3.3
 * Table 3-12, page 36). Writing class 0 reaches whichever port furble is on,
 * which a fixed 200 (UART1 only) would not.
 */
constexpr uint8_t CLASS_ALL_PORTS = 0;

/** NMEA message ids of CFGMSG (UC 3.3 Table 3-12, page 36). */
enum MessageId : uint8_t {
  MSG_GGA = 0,
  MSG_GLL = 1,
  MSG_GSA = 2,
  MSG_GSV = 3,
  MSG_RMC = 4,
  MSG_VTG = 5,
  MSG_ZDA = 6,
  MSG_GST = 7,
  MSG_GBS = 8,
};

/** CFGSYS sysMask bits (UC 3.3 Table 3-21, pages 44 to 46). */
constexpr uint32_t SYS_GPS_L1CA = 1UL << 0;
constexpr uint32_t SYS_GPS_L5 = 1UL << 2;
constexpr uint32_t SYS_BDS_B1I = 1UL << 4;
constexpr uint32_t SYS_BDS_B2A = 1UL << 6;
constexpr uint32_t SYS_BDS_B1C = 1UL << 7;
constexpr uint32_t SYS_GLO_L1 = 1UL << 8;
constexpr uint32_t SYS_GAL_E1 = 1UL << 12;
constexpr uint32_t SYS_GAL_E5A = 1UL << 14;
constexpr uint32_t SYS_QZSS_L1CA = 1UL << 16;
constexpr uint32_t SYS_QZSS_L5 = 1UL << 18;
constexpr uint32_t SYS_SBAS = 1UL << 20;

/**
 * Every sysMask bit of one constellation besides the L1 signal furble writes
 * (UC 3.3 Table 3-21, pages 45 and 46): GPS L2, L5 and L1C, BDS B2b, B2a, B1C,
 * B2I and B3I, GLONASS L2, Galileo E5b and E5a, QZSS L2 and L5. furble's
 * settings name constellations, so these follow their constellation and keep
 * whatever the receiver reported.
 */
constexpr uint32_t SYS_GPS_BANDS = (1UL << 1) | (1UL << 2) | (1UL << 3);
constexpr uint32_t SYS_BDS_BANDS = (1UL << 5) | (1UL << 6) | (1UL << 7) | (1UL << 28) | (1UL << 29);
constexpr uint32_t SYS_GLO_BANDS = 1UL << 9;
constexpr uint32_t SYS_GAL_BANDS = (1UL << 13) | (1UL << 14);
constexpr uint32_t SYS_QZSS_BANDS = (1UL << 17) | (1UL << 18);

/** The bits furble's own mapping writes: one L1 signal per constellation, and SBAS. */
constexpr uint32_t SYS_L1 =
    SYS_GPS_L1CA | SYS_BDS_B1I | SYS_GLO_L1 | SYS_GAL_E1 | SYS_QZSS_L1CA | SYS_SBAS;

/**
 * The bits that belong to a constellation furble has a setting for, its L1
 * signal and SBAS included. Any other bit (NavIC, and the reserved ones, which
 * the table fixes at 0) is kept as the receiver reported it.
 */
constexpr uint32_t SYS_FURBLE = SYS_GPS_L1CA | SYS_GPS_BANDS | SYS_BDS_B1I | SYS_BDS_BANDS
                                | SYS_GLO_L1 | SYS_GLO_BANDS | SYS_GAL_E1 | SYS_GAL_BANDS
                                | SYS_QZSS_L1CA | SYS_QZSS_BANDS | SYS_SBAS;

/**
 * Wait after the CFGSYS read before the next command. A bare $OK carries no
 * command name (UC 3.2 page 30), so one that trails the $CFGSYS value would be
 * credited to the write that follows, and a $FAIL for that write would then be
 * lost. Closing the seam for the same second a failed command gets keeps the
 * two apart. furble's own value; the document does not say whether the read
 * is followed by $OK.
 */
constexpr uint16_t QUERY_SETTLE_MS = 1000;

/**
 * Wait after the CFGSYS write, which resets the receiver (UC 3.3 page 44),
 * before the next command. The document states no restart time, so this is
 * furble's own value; a command that still finds the part restarting is
 * retried by the session.
 */
constexpr uint16_t SYSTEM_SETTLE_MS = 1000;

/**
 * Hold the rail on for this long after a $CFGSAVE: "Do NOT power off the
 * product within one second after entering the $CFGSAVE command" (UC 3.3
 * Table 3-24, page 47).
 */
constexpr uint16_t SAVE_SETTLE_MS = 1000;

/**
 * $CFGDYN lock point mask and dynamic model values (UC 3.3 Table 3-41,
 * page 58). Bit 0 selects DynModel; StaticHoldThresh is left at 0 because
 * furble has no setting for it.
 */
constexpr uint8_t DYN_MASK_MODEL = 0x01;
constexpr uint8_t DYN_PORTABLE = 0;
constexpr uint8_t DYN_STATIC = 1;

/**
 * Reset clear masks (UC 3.2 Table 3-5, pages 29 and 30). HFF is the cold start
 * the document recommends over H85 (page 30).
 */
constexpr uint32_t CLEAR_HOT = 0x00;
constexpr uint32_t CLEAR_WARM = 0x01;
constexpr uint32_t CLEAR_COLD = 0xff;

/** What a plan decided, so the driver keeps only this. */
struct Plan {
  uint16_t rate_ms = 0; /**< fix interval sent, 0 when left alone */
  /**
   * The L1 bits of the CFGSYS mask the plan asks for, 0 when left alone. The
   * write itself waits for the receiver's own mask, see system().
   */
  uint32_t sys_mask = 0;
  uint8_t gnss = 0;          /**< effective constellation mask, furble bits */
  bool gnss_refused = false; /**< the mask broke a documented rule */
  uint8_t sentences = 0;     /**< the GpsText::SentenceSet that was sent */
  bool sentences_set = false;
  bool rate_refused = false;     /**< the rate is outside CFGNAV's range */
  bool platform_refused = false; /**< the setting has no documented DynModel */
  uint8_t platform = 0;          /**< GPS_PLATFORM value sent with CFGDYN, 0 none */
  bool psm_refused = false;      /**< Unicore documents no standby command */
  std::vector<Command> commands; /**< send order */
  uint32_t fingerprint = 0;      /**< GpsText::fingerprint() of commands and sys_mask */
  GpsText::Check check;          /**< the read that confirms the receiver runs it */
};

/** $PDTINFO: identification (UC 3.2 Table 3-1, page 26). */
Command productInfo(void);

/** $CFGNAV,<ms>,<ms>,: observation and navigation interval (UC 3.3 Table 3-19, page 43). */
Command navRate(uint16_t ms);

/**
 * $CFGMSG,0,<id>,<rate> (UC 3.3 Table 3-11, page 34).
 *
 * Rate 0 disables the message, 1 outputs it every fix.
 */
Command messageRate(uint8_t id, uint8_t rate);

/**
 * $CFGSYS,h<mask> (UC 3.3 Table 3-21, pages 44 to 46).
 *
 * The mask replaces the whole set, every band included, and furble's settings
 * name constellations, not bands. So the write keeps every band bit of each
 * constellation the request leaves on, as the receiver reported it in current
 * (systemQuery()), clears those of one it turns off, and keeps the bits of a
 * constellation furble has no setting for. A dual-frequency part stays
 * dual-frequency and an L1 part is never handed a band it did not report.
 * Keeping the receiver's own bits also keeps its L5 set uniform, which the
 * table asks for: "each constellation must be enabled or disabled at the same
 * time" (page 46). Carries SYSTEM_SETTLE_MS.
 *
 * Returns an empty Command when the constellation mask breaks a documented
 * rule; sysMask() answers that question alone.
 */
Command system(uint8_t mask, uint32_t current);

/** $CFGNAV with no field: read the rates (UC 3.3 Table 3-18, page 43). */
Command navQuery(void);

/**
 * $CFGSYS with no field: read the current mask (UC 3.3 Table 3-20, page 44).
 * Carries QUERY_SETTLE_MS.
 */
Command systemQuery(void);

/**
 * The mask a $CFGSYS,<sysMask> output line carries (UC 3.3 Table 3-21): an
 * unsigned value, decimal or hexadecimal after an h or H (UC 1.3 pages 3 and
 * 4). No sign, no space and nothing past 32 bits.
 */
bool parseSystem(const GpsText::Line &line, uint32_t &mask);

/** The L1 CFGSYS bits a furble constellation mask maps to. */
uint32_t sysMask(uint8_t mask);

/** The bits of current the write keeps: other bands of the constellations left on, and unknowns. */
uint32_t keptBands(uint8_t mask, uint32_t current);

/** Is this constellation mask one CFGSYS can express under its own rules? */
bool gnssSupported(uint8_t mask);

/**
 * $CFGDYN,1,<DynModel>,0: portable or static lock point (UC 3.3 Table 3-41,
 * page 58).
 *
 * DynModel 0 is Portable and 1 is Static, which is exactly furble's Portable
 * and Stationary platform values. Pedestrian and Vehicle have no documented
 * counterpart and are refused rather than approximated.
 */
Command dynamicModel(uint8_t model);

/**
 * $CFGSAVE: write the configuration to flash (UC 3.3 Table 3-24, page 47).
 *
 * Carries SAVE_SETTLE_MS: the receiver must stay powered for a second after the
 * command, or its configuration may be lost to factory settings.
 */
Command save(void);

/** $RESET,0,<mask>: hot, warm or cold start (UC 3.2 Table 3-5, pages 29 and 30). */
Command restart(uint8_t mode);

/**
 * Turn the settings into the command queue.
 *
 * Order: the constellation mask first, then the sentence set, the navigation
 * rate and the dynamic model. The mask write resets the receiver (UC 3.3, page
 * 44), and UC 3.3 Table 3-24 page 47 says a configuration that is not saved
 * "will not be effective after the reset", so nothing goes before it that the
 * reset could take away. The queue starts with the systemQuery() read; the
 * driver builds the system() write from its answer and sends it next. Standby has no documented
 * command in UC R1.5 and is reported refused rather than approximated; the platform setting uses
 * $CFGDYN, and the two values it cannot express are refused.
 */
Plan plan(const GpsText::Request &request);

}  // namespace Unicore
}  // namespace Furble

#endif
