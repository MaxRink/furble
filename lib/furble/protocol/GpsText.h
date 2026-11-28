#ifndef FURBLE_GPS_TEXT_H
#define FURBLE_GPS_TEXT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/*
 * Vendor text command protocol for GNSS receivers that configure themselves with
 * NMEA-shaped ASCII sentences: Quectel $PAIR and $PQTM, Unicore $CFG.
 *
 * One seam owns the parts every such receiver shares: the '$' body '*' checksum
 * CR LF frame, the XOR checksum, splitting a reply into a name and its fields,
 * deciding whether a reply answers the command in flight, and the timeout and
 * retry policy. The per-vendor half is the name set and the acknowledgement
 * shape, which is why the seam carries a Dialect rather than an interface: a
 * virtual driver object would cost flash the 4 MB Core debug image does not
 * have, and the two dialects differ in a table, not in behaviour.
 *
 * Sources, cited at every constant:
 *
 * Q76  Quectel "LC26G (AB)&LC76G&LC86G Series GNSS Protocol Specification",
 *      V1.1, 2022-12-20, status Released.
 * Q29  Quectel "LC29H Series&LC79H (AL) GNSS Protocol Specification", V1.2,
 *      2023-06-20, status Released.
 * UC   Unicore "UFirebird II Series Protocol Specification", UC-04-FB2 EN R1.5,
 *      November 2025, which lists UC6580, UM670A, UM680A and UM681A as
 *      applicable (UC 3.2, page 26).
 *
 * The full command tables and the document identities are in
 * plans/388-gnss-vendor-text.md and docs/protocols/gnss-quectel-pair.md
 * and docs/protocols/gnss-unicore-cfg.md.
 */

namespace Furble {
namespace GpsText {

/**
 * Longest vendor line furble will buffer before it gives up and resynchronises.
 *
 * Unicore caps every message at 128 bytes (UC 3.1, page 24). Quectel states no
 * cap, and its longest sentence furble sends is a $PQTMCFGMSGRATE set at about
 * 40 bytes, so the Unicore bound covers both with room for the reply.
 *
 * The splitter enforces it on a finished line as well as on a partial one: a
 * terminated vendor line longer than this, terminator included, is dropped
 * whole rather than parsed, so parse() never sees more than the cap. An
 * unterminated line past the cap loses one byte per pass and its tail is NMEA
 * text, which the NMEA parser then rejects on its own checksum.
 */
constexpr size_t MAX_LINE = 128;

/** Longest body frame() accepts. The cap keeps a runaway string off the UART. */
constexpr size_t MAX_BODY = 100;

/** Which vendor dialect a line belongs to. */
enum class Dialect : uint8_t {
  NONE,    /**< not a vendor text message, or not identified */
  QUECTEL, /**< $PAIR and $PQTM */
  UNICORE, /**< $CFG, $OK, $FAIL and $PDTINFO */
};

/**
 * Constellation mask bits, the stored GPS_GNSS wire values.
 *
 * These are the same numbers as Ubx::GNSS_MASK_*, because they are one setting.
 * The gps-text host test pins both, so a change in either fails here.
 */
constexpr uint8_t GNSS_GPS = 0x01;
constexpr uint8_t GNSS_BDS = 0x02;
constexpr uint8_t GNSS_GLO = 0x04;
constexpr uint8_t GNSS_GAL = 0x08;
constexpr uint8_t GNSS_QZSS = 0x10;
constexpr uint8_t GNSS_SBAS = 0x20;
constexpr uint8_t GNSS_ALL = 0x3f;

/** Power save setting values, as stored in GPS_PSM. */
constexpr uint8_t PSM_OFF = 0;
constexpr uint8_t PSM_CYCLIC = 1;
constexpr uint8_t PSM_ON_OFF = 2;

/** NMEA output set the GPS_NMEA setting asks for, mirroring Casic::SentenceSet. */
enum class SentenceSet : uint8_t {
  PRUNE,     /**< RMC and GGA only */
  SATELLITE, /**< RMC, GGA, GSA and GSV while the satellite page is open */
  STANDARD,  /**< the six sentences both Quectel documents ship by default */
};

/**
 * The operation a queued command performs.
 *
 * The value is what the configuration status list records in its message id
 * column, so the existing UI line and the console keep working for a text
 * backend without a new status record layout.
 */
enum class Op : uint8_t {
  UNKNOWN = 0,
  VERSION = 1,       /**< identification */
  FIX_RATE = 2,      /**< position fix interval */
  SENTENCES = 3,     /**< NMEA sentence enable or rate */
  GNSS = 4,          /**< constellation enable */
  SBAS = 5,          /**< SBAS enable */
  NAV_MODE = 6,      /**< dynamic platform model */
  BAUD = 7,          /**< UART baud rate */
  SAVE = 8,          /**< save configuration to flash */
  STANDBY = 9,       /**< timed standby or backup mode */
  POWER = 10,        /**< GNSS subsystem power on or off */
  RESET = 11,        /**< receiver restart */
  MSG_RATE = 12,     /**< proprietary message rate */
  PRODUCT_INFO = 13, /**< Unicore product information */
};

/** Printable name of an operation, for the console. Never null. */
const char *opName(Op op);

/** What the GPS settings ask a receiver for, in furble's setting terms. */
struct Request {
  uint16_t rate_ms = 0; /**< 0 leaves the receiver fix rate alone */
  uint8_t gnss = 0;     /**< GNSS_* bits */
  uint8_t gnss_set = 0; /**< which GNSS_* bits gnss decides; 0 leaves all alone */
  uint8_t psm = 0;      /**< PSM_OFF, PSM_CYCLIC or PSM_ON_OFF */
  uint8_t duty_s = 0;   /**< standby interval in seconds, 0 when there is none */
  SentenceSet sentences = SentenceSet::STANDARD;
  bool sentences_set = false; /**< false leaves the receiver's sentence set alone */
  uint8_t platform = 0;       /**< GPS_PLATFORM 1 to 4, 0 leaves it alone */
  uint32_t baud = 0;          /**< 0 leaves the port rate alone */
  /**
   * The receiver is a part the Q29 document covers (LC29H, LC79H). Its
   * PAIR066 and PAIR080 tables differ from the LC76G ones (Q29 2.4.15 note 3
   * page 65, 2.4.23 page 72).
   */
  bool q29 = false;
};

/** XOR of every character between the '$' and the '*'. */
uint8_t checksum(const char *body, size_t length);

/** Build the wire form: '$' body '*' XX CR LF. Empty when the body is too long. */
std::string frame(const std::string &body);

/**
 * How far a line that starts with '$' matches a vendor message name.
 *
 * Runs on the bytes after the '$'. The demux uses it to tell a vendor line from
 * standard NMEA before the line has fully arrived, so MAYBE means "wait for
 * more bytes" and never "drop".
 */
enum class Prefix : uint8_t {
  NO,    /**< cannot become a vendor message name */
  MAYBE, /**< still a proper prefix of one */
  YES,   /**< matched one */
};

/** Classify the name of a line. data points at the '$'. */
Prefix prefix(const uint8_t *data, size_t length);

/** The dialect a message name belongs to, or NONE. */
Dialect classify(const char *name, size_t length);

/** One parsed reply line. */
struct Line {
  Dialect dialect = Dialect::NONE;
  std::string name;                /**< "PAIR001", "PQTMVERNO", "OK", "CFGSYS" */
  std::vector<std::string> fields; /**< data fields after the name, empty kept */
  bool checksum_ok = false;
  bool terminated = false; /**< the line ended with CR or LF */
};

/**
 * Parse one complete line, '$' through its terminator.
 *
 * Returns false when the line has no '$', no '*', or a malformed checksum
 * field. A wrong checksum value is not a parse failure: it is reported in
 * checksum_ok so a corrupted reply is a malformed reply, not silence.
 */
bool parse(const char *data, size_t length, Line &out);

/** What a reply means for the command in flight. */
enum class Verdict : uint8_t {
  NONE,        /**< not a reply to this command */
  ACKED,       /**< the receiver accepted it */
  PENDING,     /**< the receiver says it is still processing (PAIR result 1) */
  NACKED,      /**< the receiver refused it (PAIR result 2, or no reason given) */
  UNSUPPORTED, /**< PAIR result 3: this receiver does not have the command */
  PARAM,       /**< PAIR result 4 or FAIL 0: the parameters were rejected */
  BUSY,        /**< PAIR result 5: the receiver asked for a retry */
  BAD_REPLY,   /**< answered this command, but malformed or a bad checksum */
  TIMEOUT,     /**< no reply after every attempt */
  STALLED,     /**< kept answering "being processed" past the cap */
};

/** Short token for a verdict, for the console and the logs. Never null. */
const char *verdictName(Verdict verdict);

/** True when the verdict is a refusal the receiver stated. */
bool refused(Verdict verdict);

/**
 * True when the receiver gave a definite answer: accepted, or refused for a
 * reason that will not change on a resend. A timeout, a stall, a busy cap or a
 * malformed reply leaves the receiver's state unknown, so a configuration that
 * ended on one is not a state furble may save or skip.
 */
bool settled(Verdict verdict);

/** One queued command. */
struct Command {
  Dialect dialect = Dialect::NONE;
  Op op = Op::UNKNOWN;
  /** Body without '$' or checksum, for example "PAIR050,1000". */
  std::string body;
  /** Name of the sentence that answers it: "PAIR001", "OK", "PQTMVERNO". */
  std::string ack;
  /**
   * Quectel packet id the acknowledgement names, or 0 when the reply carries
   * the command name itself. PAIR acks repeat the acknowledged id (Q76 2.3.1
   * page 32), which is what makes them safe to match; a Unicore $OK does not
   * (UC 3.2 page 30), so the session relies on one command in flight.
   */
  uint16_t ack_id = 0;
  /**
   * Pause the receiver is owed after the command, in ms. A configuration
   * command waits it out after the acknowledgement; a save holds the rail on
   * for this long after the last frame was sent, acknowledged or not.
   */
  uint16_t settle_ms = 0;
  /**
   * A read: only a reply that names the command and carries its value answers
   * it. A bare Unicore $OK does not, and a $FAIL still refuses it.
   */
  bool query = false;
  /**
   * A read that checks a plan rather than one that builds it: its answer is
   * compared with a Check, and a mismatch or no answer means the receiver does
   * not run the plan the driver thought it ran.
   */
  bool check = false;
};

/**
 * An unsigned value in a reply field: decimal, or hexadecimal after an h or H
 * (UC 1.3 pages 3 and 4). No sign, no space and nothing past 32 bits.
 */
bool parseUnsigned(const std::string &text, uint32_t &value);

/**
 * A read-back that confirms the receiver runs a plan.
 *
 * read is the query (Command::query and Command::check set, empty body when the
 * plan writes nothing that can be read back). The reply names read.ack; its
 * field `field` carries the value, or with flags the fields from `field` on
 * are 0 or non-zero flags packed lowest bit first. The plan is confirmed when
 * the value masked with mask equals expect.
 */
struct Check {
  Command read;
  uint8_t field = 0;
  bool flags = false;
  uint32_t mask = 0xffffffffU;
  uint32_t expect = 0;

  bool valid(void) const { return !read.body.empty(); }
};

/** Does this reply confirm the check? False for a reply that is not its answer. */
bool checkMatches(const Check &check, const Line &line);

/**
 * A fingerprint of a command queue: FNV-1a over every body, in order, then over
 * seed. Two plans that would put the same frames on the wire have the same
 * value, so the driver can tell whether the receiver already holds a plan. Never
 * zero, so zero can mean "unknown".
 */
uint32_t fingerprint(const std::vector<Command> &commands, uint32_t seed);

/**
 * What a receiver runs and what its flash holds, by plan fingerprint.
 *
 * The ledger is what lets a duty wake skip a plan and a save: both vendors tie
 * a save to a change (Q76 2.3.44 and 2.3.45 note 1, UC 3.3 Table 3-24), and a
 * Quectel PAIR066 or a Unicore CFGSYS reboots the part. It is only worth
 * anything while it is true, so it trusts held only on continuous evidence:
 * a plan counts once every command in it was answered definitely and the
 * queue drained, and anything that may have cost the receiver its RAM (a
 * restart, a silent receiver, a resync, a new lock) is forget(). When in
 * doubt the plan is sent again; a skipped plan must never be the failure mode.
 */
class Ledger {
 public:
  enum class Begin : uint8_t {
    SEND, /**< queue the plan: the receiver is not known to run it */
    KEEP, /**< this plan is already going out, leave the queue alone */
    SKIP, /**< the receiver runs this plan, send nothing */
  };

  /**
   * A plan is about to be applied. busy says commands of the current plan are
   * still queued or in flight.
   */
  Begin begin(uint32_t plan, bool busy) {
    if (busy && (m_Pending != 0) && (plan == m_Pending)) {
      return Begin::KEEP;
    }
    if (!busy && (m_Pending == 0) && (m_Held != 0) && (plan == m_Held)) {
      return Begin::SKIP;
    }
    // From the first command on the receiver runs neither the old plan nor the
    // new one in full.
    m_Pending = plan;
    m_Clean = true;
    m_Held = 0;
    return Begin::SEND;
  }

  /** What a drain decided. */
  enum class Drain : uint8_t {
    NONE,    /**< no plan was pending, or the queue is not empty yet */
    CLEAN,   /**< the plan is what the receiver runs */
    SPOILED, /**< a command went unanswered: the plan has to be sent again */
  };

  /**
   * One command of the pending plan ended. A verdict that leaves the
   * receiver's state unknown spoils the plan; drained says the queue is empty.
   */
  Drain finished(Verdict verdict, bool spoils, bool drained) {
    if (!settled(verdict) || spoils) {
      m_Clean = false;
    }
    return drained ? this->drained() : Drain::NONE;
  }

  /** The queue emptied: the pending plan is what the receiver runs, if clean. */
  Drain drained(void) {
    if (m_Pending == 0) {
      return Drain::NONE;
    }
    m_Held = m_Clean ? m_Pending : 0;
    m_Pending = 0;
    return (m_Held != 0) ? Drain::CLEAN : Drain::SPOILED;
  }

  /** The receiver may have lost its RAM configuration. */
  void forget(void) {
    m_Held = 0;
    m_Pending = 0;
  }

  /**
   * The rail was cut. A part that keeps its RAM across the cut (kept) still
   * runs what it ran; any other boots from its flash.
   */
  void cut(bool kept) {
    if (!kept) {
      m_Held = m_Saved;
    }
    m_Pending = 0;
  }

  /** Is there a configuration the receiver runs in full and its flash lacks? */
  bool needsSave(void) const { return (m_Pending == 0) && (m_Held != 0) && (m_Held != m_Saved); }

  /** A save of the running plan succeeded. */
  void saveDone(void) { m_Saved = m_Held; }

  /** A new receiver, or a new session: nothing is known. */
  void reset(void) { *this = Ledger(); }

  uint32_t held(void) const { return m_Held; }
  uint32_t saved(void) const { return m_Saved; }
  uint32_t pending(void) const { return m_Pending; }

 private:
  uint32_t m_Held = 0;
  uint32_t m_Saved = 0;
  uint32_t m_Pending = 0;
  bool m_Clean = true;
};

/**
 * Decide whether a reply answers a command.
 *
 * A PAIR001 ack carries the acknowledged packet id and a result code (Q76
 * 2.3.1 pages 32 and 33, Q29 2.4.1 page 51). A PQTM reply repeats the command
 * name and starts its fields with OK or ERROR (Q76 2.4 page 95 onward). Unicore
 * answers with a bare $OK or $FAIL,<code> and repeats the command name only when
 * the answer carries data (UC 3.2 pages 30 and 31).
 *
 * A PAIR001 whose packet id is not the command's is Verdict::NONE whatever its
 * checksum: one corrupted byte in another command's acknowledgement must not
 * end this command as a refusal.
 */
Verdict match(const Line &line, const Command &command);

/**
 * A window in which a Unicore acknowledgement would be ambiguous.
 *
 * A Unicore $OK carries no command name (UC 3.2 page 30), so a reply that
 * arrives after its command timed out would be credited to the command that
 * follows. After a failure the driver arms this for ACK_TIMEOUT_MS and drops
 * whatever arrives inside it. The gate costs one second only after a failed
 * command, and it is only armed on a Unicore receiver, where the ambiguity
 * exists.
 */
class Settle {
 public:
  void arm(uint32_t now, uint32_t ms) {
    m_Until = now + ms;
    m_Armed = true;
  }
  void clear(void) { m_Armed = false; }
  bool armed(void) const { return m_Armed; }
  /** Has the window passed? Disarms itself once it has. */
  bool open(uint32_t now) {
    if (m_Armed && (static_cast<int32_t>(now - m_Until) >= 0)) {
      m_Armed = false;
    }
    return !m_Armed;
  }
  uint32_t remaining(uint32_t now) const {
    const int32_t left = static_cast<int32_t>(m_Until - now);
    return (m_Armed && (left > 0)) ? static_cast<uint32_t>(left) : 0;
  }

 private:
  uint32_t m_Until = 0;
  bool m_Armed = false;
};

/**
 * Could this line answer a command in flight?
 *
 * True for the lines that carry no way to identify the command they belong to:
 * a bare $OK or $FAIL, and a reply that repeats a $CFG command name. The driver
 * drops those while its Settle window is closed, so a reply to a failed command
 * cannot be credited to the next one. Identification replies are not
 * acknowledgements and always pass, so a late $PDTINFO still names the
 * receiver. A Quectel line always passes: a PAIR001 names its packet id.
 */
bool windowed(const Line &line);

/**
 * The timeout and retry state machine for one command in flight.
 *
 * The driver holds one of these and drives it from its existing configuration
 * pass, so a text command gets the same one-in-flight discipline as a CASIC or
 * UBX one. The policy lives here rather than in the driver so the host test can
 * pin it without a UART.
 */
class Session {
 public:
  /**
   * Time to wait for a reply. Unicore states no bound. Quectel answers a PAIR
   * command as soon as the MNL accepts it and returns 1 while it is still
   * processing (Q76 2.3.1 page 33), and the retry exists for a lost line, so
   * one second matches the UBX acknowledgement bound the driver already uses.
   */
  static constexpr uint32_t ACK_TIMEOUT_MS = 1000;

  /** Send attempts, the first included. Same count as the CASIC path. */
  static constexpr uint8_t ATTEMPTS = 3;

  /**
   * How many "being processed" answers one command may collect.
   *
   * Result 1 means the receiver is still working (Q76 2.3.1 page 33) and does
   * not spend an attempt, so without a cap a receiver that never finishes would
   * hold the queue forever. Five answers at one second each is five seconds of
   * grace, well past the longest documented gap, and then the command ends as
   * Verdict::STALLED.
   */
  static constexpr uint8_t PENDING_MAX = 5;

  /**
   * How many "busy, try again" answers one command may collect.
   *
   * Result 5 means the MNL service is busy and the host may try again soon
   * (Q76 2.3.1 page 33). It is a retry, not a refusal: the receiver answers
   * each frame once and will not answer this one again, so the session resends
   * the frame after BUSY_BACKOFF_MS without spending an attempt, up to this
   * many times; then the command ends as FAILED with Verdict::BUSY.
   */
  static constexpr uint8_t BUSY_MAX = 3;

  /**
   * Pause before a frame the receiver answered busy goes out again. "Soon" is
   * all the document says (Q76 2.3.1 page 33), so this is furble's own value,
   * short against the one second acknowledgement bound.
   */
  static constexpr uint32_t BUSY_BACKOFF_MS = 200;

  enum class Step : uint8_t {
    IDLE,    /**< nothing in flight */
    WAIT,    /**< a send is outstanding */
    SEND,    /**< write the frame again */
    ACKED,   /**< accepted */
    FAILED,  /**< refused, with the reason in verdict() */
    TIMEOUT, /**< every attempt went unanswered */
  };

  /** Start a command. The caller sends the first frame. */
  void begin(const Command &command, uint32_t now);
  /** Drop the command without a result. */
  void clear(void);

  bool active(void) const { return m_Active; }
  /** Advance the deadline. Call once per configuration pass. */
  Step service(uint32_t now);
  /** Offer one parsed line. A non-NONE result ends the exchange. */
  Verdict accept(const char *data, size_t length);
  /** Offer an already parsed line. */
  Verdict accept(const Line &line);

  const Command &command(void) const { return m_Command; }
  uint8_t attempts(void) const { return m_Attempts; }
  uint32_t deadline(void) const { return m_Deadline; }
  Verdict verdict(void) const { return m_Verdict; }
  /** "Being processed" answers this command has collected. */
  uint8_t pending(void) const { return m_Pending; }
  /** "Busy, try again" answers this command has collected. */
  uint8_t busy(void) const { return m_Busy; }

 private:
  Command m_Command;
  bool m_Active = false;
  uint8_t m_Attempts = 0;
  uint8_t m_Pending = 0;
  uint8_t m_Busy = 0;
  uint32_t m_Deadline = 0;
  Verdict m_Verdict = Verdict::NONE;
  bool m_Resend = false; /**< the deadline is a busy back-off, not a lost reply */
};

}  // namespace GpsText
}  // namespace Furble

#endif
