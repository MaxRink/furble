/*
 * FURBLE_GPS_TEXT=0 drops the vendor text backend from a build with no flash
 * for it (the Core debug profile). The Unicore dialect is only reachable
 * through src/FurbleGPSText.cpp, which is stubbed in that build, so this
 * file compiles to nothing there.
 */
#if !defined(FURBLE_GPS_TEXT) || FURBLE_GPS_TEXT

#include "GpsUnicore.h"

#include <array>
#include <cstdio>

namespace Furble {
namespace Unicore {

namespace {

Command command(GpsText::Op op, const std::string &body, const std::string &ack) {
  Command entry;
  entry.dialect = GpsText::Dialect::UNICORE;
  entry.op = op;
  entry.body = body;
  entry.ack = ack;
  entry.ack_id = 0;
  return entry;
}

/** "$CFGSYS,h" plus the mask, lowercase as the document's own example prints it. */
std::string hexMask(uint32_t mask) {
  char text[16];
  std::snprintf(text, sizeof(text), "h%lx", static_cast<unsigned long>(mask));
  return text;
}

bool sentenceEnabled(GpsText::SentenceSet set, uint8_t id) {
  const bool fix = (id == MSG_GGA) || (id == MSG_RMC);
  const bool detail = (id == MSG_GSA) || (id == MSG_GSV);
  switch (set) {
    case GpsText::SentenceSet::PRUNE:
      return fix;
    case GpsText::SentenceSet::SATELLITE:
      return fix || detail;
    case GpsText::SentenceSet::STANDARD:
      return (id <= MSG_VTG);
  }
  return false;
}

constexpr std::array<uint8_t, 6> MESSAGE_IDS = {
    MSG_GGA, MSG_GLL, MSG_GSA, MSG_GSV, MSG_RMC, MSG_VTG,
};

}  // namespace

Command productInfo(void) {
  return command(GpsText::Op::PRODUCT_INFO, "PDTINFO", "PDTINFO");
}

Command navRate(uint16_t ms) {
  // measRate and navRate must be equal or the receiver answers FAIL (UC 3.3
  // note page 43). DRNavRate is only read by the integrated products, and an
  // empty last field is the document's own omitted-parameter form (UC 3.1,
  // page 24), so it is left empty rather than written as a number the receiver
  // would have to ignore.
  const std::string value = std::to_string(ms);
  return command(GpsText::Op::FIX_RATE, "CFGNAV," + value + "," + value + ",", "CFGNAV");
}

Command messageRate(uint8_t id, uint8_t rate) {
  return command(GpsText::Op::SENTENCES,
                 "CFGMSG," + std::to_string(CLASS_ALL_PORTS) + "," + std::to_string(id) + ","
                     + std::to_string(rate),
                 "CFGMSG");
}

uint32_t sysMask(uint8_t mask) {
  uint32_t out = 0;
  if ((mask & GpsText::GNSS_GPS) != 0) {
    out |= SYS_GPS_L1CA;
  }
  if ((mask & GpsText::GNSS_BDS) != 0) {
    out |= SYS_BDS_B1I;
  }
  if ((mask & GpsText::GNSS_GLO) != 0) {
    out |= SYS_GLO_L1;
  }
  if ((mask & GpsText::GNSS_GAL) != 0) {
    out |= SYS_GAL_E1;
  }
  if ((mask & GpsText::GNSS_QZSS) != 0) {
    out |= SYS_QZSS_L1CA;
  }
  if ((mask & GpsText::GNSS_SBAS) != 0) {
    out |= SYS_SBAS;
  }
  return out;
}

uint32_t keptBands(uint8_t mask, uint32_t current) {
  uint32_t keep = ~SYS_FURBLE;
  if ((mask & GpsText::GNSS_GPS) != 0) {
    keep |= SYS_GPS_BANDS;
  }
  if ((mask & GpsText::GNSS_BDS) != 0) {
    keep |= SYS_BDS_BANDS;
  }
  if ((mask & GpsText::GNSS_GLO) != 0) {
    keep |= SYS_GLO_BANDS;
  }
  if ((mask & GpsText::GNSS_GAL) != 0) {
    keep |= SYS_GAL_BANDS;
  }
  if ((mask & GpsText::GNSS_QZSS) != 0) {
    keep |= SYS_QZSS_BANDS;
  }
  return current & keep;
}

bool gnssSupported(uint8_t mask) {
  const uint8_t all = static_cast<uint8_t>(mask & GpsText::GNSS_ALL);
  // One system has to be on: a receiver with no constellation is not a state
  // furble can ask for.
  if (all == 0) {
    return false;
  }
  // "QZSS can function effectively only when GPS is enabled" (UC 3.3, page 46)
  if (((all & GpsText::GNSS_QZSS) != 0) && ((all & GpsText::GNSS_GPS) == 0)) {
    return false;
  }
  // "SBAS can function effectively only when GPS or BDS is enabled"
  if (((all & GpsText::GNSS_SBAS) != 0) && ((all & (GpsText::GNSS_GPS | GpsText::GNSS_BDS)) == 0)) {
    return false;
  }
  return true;
}

Command system(uint8_t mask, uint32_t current) {
  if (!gnssSupported(mask)) {
    return Command();
  }
  Command entry = command(GpsText::Op::GNSS,
                          "CFGSYS," + hexMask(sysMask(mask) | keptBands(mask, current)), "CFGSYS");
  entry.settle_ms = SYSTEM_SETTLE_MS;
  return entry;
}

Command navQuery(void) {
  Command entry = command(GpsText::Op::FIX_RATE, "CFGNAV", "CFGNAV");
  entry.query = true;
  entry.settle_ms = QUERY_SETTLE_MS;
  return entry;
}

Command systemQuery(void) {
  Command entry = command(GpsText::Op::GNSS, "CFGSYS", "CFGSYS");
  entry.query = true;
  entry.settle_ms = QUERY_SETTLE_MS;
  return entry;
}

bool parseSystem(const GpsText::Line &line, uint32_t &mask) {
  // $CFGSYS,sysMask, an unsigned value in decimal or with the h or H prefix
  // (UC 1.3 pages 3 and 4, 3.3 Table 3-21 page 44)
  if ((line.name != "CFGSYS") || line.fields.empty() || line.fields[0].empty()) {
    return false;
  }
  return GpsText::parseUnsigned(line.fields[0], mask);
}

Command dynamicModel(uint8_t model) {
  // $CFGDYN,1,<DynModel>,0 (UC 3.3 Table 3-41, page 58). A mask of 1 selects
  // DynModel only, and the document's own example prints 0 for Portable.
  const uint8_t dyn = (model == DYN_STATIC) ? DYN_STATIC : DYN_PORTABLE;
  return command(GpsText::Op::NAV_MODE,
                 "CFGDYN," + std::to_string(DYN_MASK_MODEL) + "," + std::to_string(dyn) + ",0",
                 "OK");
}

Command save(void) {
  Command entry = command(GpsText::Op::SAVE, "CFGSAVE", "OK");
  entry.settle_ms = SAVE_SETTLE_MS;
  return entry;
}

Command restart(uint8_t mode) {
  uint32_t mask = CLEAR_HOT;
  if (mode == 1) {
    mask = CLEAR_WARM;
  } else if (mode >= 2) {
    mask = CLEAR_COLD;
  }
  // $RESET,0,h00 hot, h01 warm, hff cold (UC 3.2 Table 3-5, page 30, which
  // recommends HFF over H85). A zero clear mask is the hot start H00.
  char text[24];
  std::snprintf(text, sizeof(text), "RESET,0,h%02lx", static_cast<unsigned long>(mask));
  return command(GpsText::Op::RESET, text, "OK");
}

Plan plan(const GpsText::Request &request) {
  Plan plan;

  if (request.gnss_set != 0) {
    const uint8_t mask = static_cast<uint8_t>(request.gnss & GpsText::GNSS_ALL);
    plan.gnss = mask;
    if (gnssSupported(mask)) {
      plan.sys_mask = sysMask(mask);
      // The write resets the receiver (UC 3.3, page 44), so it goes first,
      // before anything the reset could take away, and it replaces every band
      // bit, so it waits for the receiver's own mask.
      plan.commands.push_back(systemQuery());
    } else {
      plan.gnss_refused = true;
    }
  } else {
    plan.gnss = request.gnss;
  }

  if (request.sentences_set) {
    plan.sentences = static_cast<uint8_t>(request.sentences);
    plan.sentences_set = true;
    for (const uint8_t id : MESSAGE_IDS) {
      plan.commands.push_back(messageRate(id, sentenceEnabled(request.sentences, id) ? 1 : 0));
    }
  }

  if (request.rate_ms != 0) {
    if ((request.rate_ms < NAV_RATE_MIN_MS) || (request.rate_ms > NAV_RATE_MAX_MS)) {
      plan.rate_refused = true;
    } else {
      plan.rate_ms = request.rate_ms;
      plan.commands.push_back(navRate(request.rate_ms));
    }
  }

  if (request.platform != 0) {
    // DynModel 0 Portable and 1 Static (UC 3.3 Table 3-41, page 58) are
    // furble's Portable and Stationary. Pedestrian and Vehicle have no
    // documented counterpart, so those stay refused.
    if (request.platform == 1) {
      plan.platform = 1;
      plan.commands.push_back(dynamicModel(DYN_PORTABLE));
    } else if (request.platform == 2) {
      plan.platform = 2;
      plan.commands.push_back(dynamicModel(DYN_STATIC));
    } else {
      plan.platform_refused = true;
    }
  }

  if (request.psm != GpsText::PSM_OFF) {
    plan.psm_refused = true;
  }

  // The read-back: the L1 and SBAS bits of the constellation mask are what the
  // write decides and the receiver's own default is unlikely to equal, so they
  // check the plan; without one, MeasRate, the first field of the navigation
  // rate read (UC 3.3 Table 3-18 page 43, $CFGNAV,MeasRate,NavRate,DRNavRate).
  // The plan writes both rates equal. A plan with neither has nothing to read
  // back.
  if (plan.sys_mask != 0) {
    plan.check.read = systemQuery();
    plan.check.read.check = true;
    plan.check.field = 0;
    plan.check.mask = SYS_L1;
    plan.check.expect = plan.sys_mask;
  } else if (plan.rate_ms != 0) {
    plan.check.read = navQuery();
    plan.check.read.check = true;
    plan.check.field = 0;
    plan.check.expect = plan.rate_ms;
  }

  plan.fingerprint = GpsText::fingerprint(plan.commands, plan.sys_mask);
  return plan;
}

}  // namespace Unicore
}  // namespace Furble

#endif  // FURBLE_GPS_TEXT
