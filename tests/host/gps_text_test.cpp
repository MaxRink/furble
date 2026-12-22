// Host unit test for the vendor GNSS text command seam and the two dialects
// behind it: GpsText (framing, checksum, reply parsing, ack matching, timeout
// and retry), GpsQuectel ($PAIR and $PQTM) and GpsUnicore ($CFG). Pure code with
// no UART, so this pins the protocol half of plan 388 on its own.
//
// Coverage:
//   a. frame           the '$' body '*' XX CR LF form and the documented examples
//   b. prefix          which '$' names the stream splitter sends to a vendor
//   c. parse           name and fields, a bad checksum, a broken line
//   d. match           PAIR result codes, PQTM OK and ERROR, UNICORE OK and FAIL
//   e. Session         ack, nack, timeout, retry, and "processing" not costing a try
//   f. Quectel::plan   rate, sentence set, constellations, SBAS, mode, standby
//   g. Unicore::plan   rate, sentence set, sys mask, reset, save
//   h. demux           a vendor line among NMEA, split across reads, oversize
//
// The datasheet citations name the document, section and page of every protocol
// fact the assertions read.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "GpsDemux.h"
#include "GpsQuectel.h"
#include "GpsText.h"
#include "GpsUbx.h"
#include "GpsUnicore.h"

using namespace Furble;

namespace {

int g_Failures = 0;
int g_Checks = 0;

bool check(bool condition, const char *message) {
  g_Checks++;
  if (!condition) {
    std::cerr << "  FAIL: " << message << '\n';
    g_Failures++;
  }
  return condition;
}

/**
 * Parse one line into a GpsText::Line, failing the check when it will not.
 *
 * The terminator is appended when the literal has none: the splitter only ever
 * hands the driver a terminated line, and match() treats an unterminated one as
 * a malformed reply.
 */
GpsText::Line lineOf(const std::string &text, const char *message) {
  const std::string line_text = (text.find('\r') == std::string::npos) ? (text + "\r\n") : text;
  GpsText::Line line;
  if (!GpsText::parse(line_text.data(), line_text.size(), line)) {
    check(false, message);
  }
  return line;
}

// a. frame. Every expectation is the checksum a Quectel document prints next to
// the same sentence, so a frame() change fails on the vendor's own examples.
bool testFrame() {
  std::cout << "test: the frame is '$' body '*' XX CR LF\n";
  const int before = g_Failures;

  check(GpsText::frame("PAIR050,1000") == "$PAIR050,1000*12\r\n",
        "$PAIR050,1000 frames to the checksum Q76 2.3.9 page 38 prints");
  check(GpsText::frame("PQTMVERNO") == "$PQTMVERNO*58\r\n",
        "$PQTMVERNO frames to the checksum Q76 2.4.5 page 100 prints");
  check(GpsText::frame("PQTMSAVEPAR") == "$PQTMSAVEPAR*5A\r\n",
        "$PQTMSAVEPAR frames to the checksum Q76 2.4.3 page 98 prints");
  check(GpsText::frame("PAIR513") == "$PAIR513*3D\r\n",
        "$PAIR513 frames to the checksum Q76 2.3.45 page 68 prints");
  check(GpsText::frame("PAIR410,1") == "$PAIR410,1*22\r\n",
        "$PAIR410,1 frames to the checksum Q76 2.3.34 page 60 prints");
  check(GpsText::frame("PAIR066,1,1,1,1,0,0") == "$PAIR066,1,1,1,1,0,0*3A\r\n",
        "$PAIR066 frames to the checksum Q76 2.3.15 page 44 prints");
  check(GpsText::frame("OK") == "$OK*04\r\n", "$OK frames to the checksum UC 3.2 page 30 prints");
  check(GpsText::frame("FAIL,0") == "$FAIL,0*1E\r\n",
        "$FAIL,0 frames to the checksum UC 3.2 page 31 prints");
  check(GpsText::frame("").empty(), "an empty body is refused");
  check(GpsText::frame(std::string(GpsText::MAX_BODY + 1, 'A')).empty(),
        "a body past MAX_BODY is refused");
  check(GpsText::checksum("OK", 2) == 0x04, "the checksum is the XOR between $ and *");

  return g_Failures == before;
}

// b. prefix. The splitter must never take a $PCAS or a standard NMEA sentence
// for a vendor line, because that would starve the CASIC path and TinyGPSPlus.
bool testPrefix() {
  std::cout << "test: only vendor names route away from NMEA\n";
  const int before = g_Failures;

  auto kind = [](const std::string &text) {
    return GpsText::prefix(reinterpret_cast<const uint8_t *>(text.data()), text.size());
  };

  check(kind("$PAIR001,050,0*3E") == GpsText::Prefix::YES, "$PAIR001 is a vendor line");
  check(kind("$PQTMVERNO") == GpsText::Prefix::YES, "$PQTMVERNO is a vendor line");
  check(kind("$CFGSYS,h1") == GpsText::Prefix::YES, "$CFGSYS is a vendor line");
  check(kind("$PDTINFO") == GpsText::Prefix::YES, "$PDTINFO is a vendor line");
  check(kind("$OK*04") == GpsText::Prefix::YES, "$OK is a vendor line");
  check(kind("$FAIL,0*1E") == GpsText::Prefix::YES, "$FAIL is a vendor line");
  check(kind("$PAI") == GpsText::Prefix::MAYBE, "a partial name waits for more bytes");
  check(kind("$PQ") == GpsText::Prefix::MAYBE, "a two byte prefix waits for more bytes");
  check(kind("$P") == GpsText::Prefix::MAYBE, "a one byte prefix waits for more bytes");
  check(kind("$PCAS03,1,0,1") == GpsText::Prefix::NO, "$PCAS is not a vendor line");
  check(kind("$GPGGA,1") == GpsText::Prefix::NO, "a standard sentence is not a vendor line");
  check(kind("$Z") == GpsText::Prefix::NO, "an impossible prefix is rejected at once");
  check(kind("GP") == GpsText::Prefix::NO, "a line without '$' is not a vendor line");

  return g_Failures == before;
}

// c. parse. The name and the fields, the checksum verdict, and the shapes that
// must be refused rather than half decoded.
bool testParse() {
  std::cout << "test: a reply splits into a name and its fields\n";
  const int before = g_Failures;

  auto ack = lineOf("$PAIR001,050,0*3E", "a PAIR ack parses");
  check(ack.dialect == GpsText::Dialect::QUECTEL, "a PAIR ack is Quectel");
  check(ack.name == "PAIR001", "the name is PAIR001");
  check(ack.fields.size() == 2, "a PAIR ack carries two fields");
  check(!ack.fields.empty() && ack.fields[0] == "050", "field 0 is the acknowledged id");
  check(ack.fields.size() == 2 && ack.fields[1] == "0", "field 1 is the result");
  check(ack.checksum_ok, "the checksum of Q76 2.3.1 page 32 example is valid");
  check(ack.terminated, "the line ends with CR LF");

  auto version =
      lineOf("$PQTMVERNO,LC76GABNR02A01S,2022/09/14,11:47:03*3D", "a PQTM version reply parses");
  check(version.name == "PQTMVERNO", "the version reply carries the command name");
  check(version.fields.size() == 3, "the version reply carries three fields");
  check(version.fields.size() == 3 && version.fields[0] == "LC76GABNR02A01S",
        "field 0 is the version string");
  check(version.checksum_ok, "the checksum of the Q76 2.4.5 example is valid");

  auto product =
      lineOf("$PDTINFO,UC6580,G1B1L1E1,V1.0,R6.0.3.0Build7926,PN,SN*01", "a product reply parses");
  check(product.dialect == GpsText::Dialect::UNICORE, "a product reply is Unicore");
  check(product.name == "PDTINFO", "the name is PDTINFO");
  check(product.fields.size() == 6, "the product reply carries six fields");
  check(!product.checksum_ok, "a checksum copied from another reply is refused");

  auto ok = lineOf("$OK*04", "an OK reply parses");
  check(ok.name == "OK" && ok.fields.empty(), "$OK carries no fields");
  check(ok.dialect == GpsText::Dialect::UNICORE, "$OK is Unicore");

  auto fail = lineOf("$FAIL,0*1E", "a FAIL reply parses");
  check(fail.name == "FAIL" && fail.fields.size() == 1 && fail.fields[0] == "0",
        "$FAIL,0 carries the error code");

  GpsText::Line broken;
  const std::string noDollar = "PAIR001,050,0*3E";
  check(!GpsText::parse(noDollar.data(), noDollar.size(), broken), "a line without '$' is refused");
  const std::string noChecksum = "$PAIR001,050,0";
  check(!GpsText::parse(noChecksum.data(), noChecksum.size(), broken),
        "a line without a checksum is refused");
  const std::string shortChecksum = "$PAIR001,050,0*";
  check(!GpsText::parse(shortChecksum.data(), shortChecksum.size(), broken),
        "a truncated checksum is refused");
  const std::string earlyCr = "$PAIR001,0\r\n*3E";
  check(!GpsText::parse(earlyCr.data(), earlyCr.size(), broken),
        "a terminator before '*' is refused");

  auto bad = lineOf("$PAIR001,050,0*3F", "a bad checksum still parses");
  check(!bad.checksum_ok, "a wrong checksum is reported, not swallowed as silence");

  auto short_line = lineOf("$PAIR001,050,0*3E\r\n", "a full line parses");
  check(short_line.terminated, "the CR LF is recorded");

  return g_Failures == before;
}

// d. match. The verdicts the two dialects define, including the wrong-id case
// that must not count as an answer at all.
bool testMatch() {
  std::cout << "test: a reply is matched to the command in flight\n";
  const int before = g_Failures;

  const GpsText::Command fix = Quectel::fixRate(1000);
  check(fix.body == "PAIR050,1000", "the fix rate body matches Q76 2.3.9 page 38");
  check(fix.ack == "PAIR001" && fix.ack_id == 50, "it waits for PAIR001 of id 050");

  check(GpsText::match(lineOf("$PAIR001,050,0*3E", "ack"), fix) == GpsText::Verdict::ACKED,
        "result 0 is an acknowledgement");
  check(GpsText::match(lineOf("$PAIR001,050,1*3F", "pending"), fix) == GpsText::Verdict::PENDING,
        "result 1 is still processing");
  check(GpsText::match(lineOf("$PAIR001,050,2*3C", "failed"), fix) == GpsText::Verdict::NACKED,
        "result 2 is a refusal");
  check(GpsText::match(lineOf("$PAIR001,050,3*3D", "unsupported"), fix)
            == GpsText::Verdict::UNSUPPORTED,
        "result 3 is not supported");
  check(GpsText::match(lineOf("$PAIR001,050,4*3A", "param"), fix) == GpsText::Verdict::PARAM,
        "result 4 is a parameter error");
  check(GpsText::match(lineOf("$PAIR001,050,5*3B", "busy"), fix) == GpsText::Verdict::BUSY,
        "result 5 is busy");
  check(GpsText::match(lineOf("$PAIR001,051,0*3F", "other id"), fix) == GpsText::Verdict::NONE,
        "an ack for another packet id is not this command's answer");
  check(GpsText::match(lineOf("$PAIR001,050,0*3F", "bad checksum"), fix)
            == GpsText::Verdict::BAD_REPLY,
        "a corrupt ack for this id is a malformed reply");
  check(GpsText::match(lineOf("$PAIR001,062,0*3F", "stale id, bad checksum"), fix)
            == GpsText::Verdict::NONE,
        "a corrupt ack for another id is not this command's answer");
  check(GpsText::match(lineOf("$PAIR001,050*22", "short ack"), fix) == GpsText::Verdict::BAD_REPLY,
        "an ack without a result is malformed");

  const GpsText::Command save = Quectel::saveParameters();
  check(save.body == "PQTMSAVEPAR" && save.ack == "PQTMSAVEPAR", "the save waits for its own name");
  check(GpsText::match(lineOf("$PQTMSAVEPAR,OK*72", "save ok"), save) == GpsText::Verdict::ACKED,
        "PQTMSAVEPAR,OK is an acknowledgement (Q76 2.4.3 page 98)");
  check(GpsText::match(lineOf("$PQTMSAVEPAR,ERROR,1*33", "save error"), save)
            == GpsText::Verdict::PARAM,
        "PQTM error 1 is invalid parameters (Q29 Table 5 page 33)");
  check(GpsText::match(lineOf("$PQTMSAVEPAR,ERROR,2*30", "save failed"), save)
            == GpsText::Verdict::NACKED,
        "PQTM error 2 is execution failed, a refusal and not a parameter error");

  const GpsText::Command info = Unicore::productInfo();
  check(GpsText::match(lineOf("$PDTINFO,UC6580,G1B1.,V1.0,R6,PN,SN*00", "pdt"), info)
            == GpsText::Verdict::BAD_REPLY,
        "a product reply with a wrong checksum is malformed");
  const GpsText::Command sys = Unicore::system(GpsText::GNSS_GPS | GpsText::GNSS_GAL, 0);
  check(GpsText::match(lineOf("$CFGSYS,h1001*00", "sys"), sys) == GpsText::Verdict::BAD_REPLY,
        "a CFGSYS reply with a wrong checksum is malformed");

  // a read is answered by its value, never by a bare $OK (UC 3.3 Table 3-20)
  const GpsText::Command read = Unicore::systemQuery();
  check(read.query && (read.body == "CFGSYS"), "the read is a bare CFGSYS");
  check(GpsText::match(lineOf("$OK*04", "ok"), read) == GpsText::Verdict::NONE,
        "a bare $OK does not answer a read");
  check(GpsText::match(lineOf("$CFGSYS,h55155*6E", "sys value"), read) == GpsText::Verdict::ACKED,
        "the CFGSYS value answers the read");
  check(GpsText::match(lineOf("$CFGSYS*1B", "sys empty"), read) == GpsText::Verdict::BAD_REPLY,
        "a CFGSYS line with no value has not answered the read");
  check(GpsText::match(lineOf("$FAIL,0*1E", "fail"), read) == GpsText::Verdict::PARAM,
        "a $FAIL still refuses the read");
  uint32_t mask = 0;
  check(Unicore::parseSystem(lineOf("$CFGSYS,h55155*6E", "sys value"), mask) && (mask == 0x55155),
        "the read's value is the hexadecimal sysMask (UC 1.3 page 4)");
  check(!Unicore::parseSystem(lineOf("$CFGSYS*1B", "sys empty"), mask), "no value, no mask");

  GpsText::Command any = Unicore::save();
  check(GpsText::match(lineOf("$OK*04", "ok"), any) == GpsText::Verdict::ACKED,
        "$OK acknowledges any Unicore command (UC 3.2 page 30)");
  check(GpsText::match(lineOf("$FAIL,0*1E", "fail"), any) == GpsText::Verdict::PARAM,
        "$FAIL,0 is a rejected parameter (UC 3.2 page 31)");
  check(GpsText::match(lineOf("$FAIL,1*1F", "fail checksum"), any) == GpsText::Verdict::BAD_REPLY,
        "$FAIL,1 is a checksum the receiver refused");

  check(refused(GpsText::Verdict::UNSUPPORTED) && !refused(GpsText::Verdict::ACKED)
            && !refused(GpsText::Verdict::PENDING),
        "a stated refusal is told apart from an acceptance");
  check(GpsText::settled(GpsText::Verdict::ACKED) && GpsText::settled(GpsText::Verdict::PARAM)
            && GpsText::settled(GpsText::Verdict::UNSUPPORTED)
            && !GpsText::settled(GpsText::Verdict::TIMEOUT)
            && !GpsText::settled(GpsText::Verdict::STALLED)
            && !GpsText::settled(GpsText::Verdict::BUSY)
            && !GpsText::settled(GpsText::Verdict::BAD_REPLY),
        "only a definite answer leaves the receiver's state known");
  check(std::strcmp(GpsText::verdictName(GpsText::Verdict::UNSUPPORTED), "unsupported") == 0,
        "a verdict has a printable name");

  return g_Failures == before;
}

// e. Session. One command in flight, a retry when the line is lost, and a
// "processing" answer that does not spend an attempt.
bool testSession() {
  std::cout << "test: the session owns the timeout and the retry\n";
  const int before = g_Failures;

  GpsText::Session session;
  const GpsText::Command fix = Quectel::fixRate(200);
  check(!session.active(), "an untouched session is idle");
  check(session.service(0) == GpsText::Session::Step::IDLE, "service on an idle session is idle");

  session.begin(fix, 1000);
  check(session.active() && (session.attempts() == 1), "begin starts the first attempt");
  check(session.service(1500) == GpsText::Session::Step::WAIT, "inside the window it waits");
  check(session.service(2000) == GpsText::Session::Step::SEND, "past the window it resends");
  check(session.attempts() == 2, "the resend counts an attempt");
  check(session.service(3000) == GpsText::Session::Step::SEND, "the third attempt is sent");
  check(session.service(4000) == GpsText::Session::Step::TIMEOUT, "after three it gives up");
  check(session.verdict() == GpsText::Verdict::TIMEOUT, "the verdict is a timeout");
  check(!session.active(), "the session is closed after a timeout");

  // The splitter only hands the driver a terminated line.
  auto feed = [&session](const char *text) {
    const std::string line = std::string(text) + "\r\n";
    return session.accept(line.data(), line.size());
  };

  session.begin(fix, 0);
  check(feed("$PAIR001,050,0*3E") == GpsText::Verdict::ACKED, "a matching ack is accepted");
  check(session.service(10) == GpsText::Session::Step::ACKED, "the session reports the ack");
  check(!session.active(), "the session is closed after an ack");

  session.begin(fix, 0);
  check(feed("$PAIR001,050,1*3F") == GpsText::Verdict::PENDING, "result 1 is pending");
  check(session.service(500) == GpsText::Session::Step::WAIT, "pending keeps waiting");
  check(session.attempts() == 1, "pending does not spend an attempt");
  check(session.service(1500) == GpsText::Session::Step::SEND,
        "a pending answer that never resolves still retries");

  session.begin(fix, 0);
  check(feed("$PAIR001,050,3*3D") == GpsText::Verdict::UNSUPPORTED,
        "the receiver refuses an unsupported command");
  check(session.service(0) == GpsText::Session::Step::FAILED, "the session reports the refusal");
  check(session.verdict() == GpsText::Verdict::UNSUPPORTED, "the verdict keeps the reason");

  session.begin(Unicore::save(), 0);
  check(feed("$FAIL,0*1E") == GpsText::Verdict::PARAM, "$FAIL,0 is a refusal");
  check(session.service(0) == GpsText::Session::Step::FAILED, "the Unicore refusal closes it");

  session.begin(fix, 0);
  check(feed("$PAIR001,051,0*3F") == GpsText::Verdict::NONE,
        "an ack for another command leaves the session waiting");
  check(session.service(0) == GpsText::Session::Step::WAIT, "and it keeps waiting");
  session.clear();
  check(!session.active(), "clear drops the command");

  // Result 5 is "busy, try again soon" (Q76 2.3.1 page 33), not a refusal. A
  // receiver answers each frame once, so the session has to send the frame
  // again itself: one busy answer per send, as the part would.
  session.begin(fix, 0);
  check(feed("$PAIR001,050,5*3B") == GpsText::Verdict::BUSY, "result 5 is busy");
  check(session.service(10) == GpsText::Session::Step::WAIT, "busy waits out the back-off");
  check(session.attempts() == 1, "busy does not spend an attempt");
  const uint32_t resend = 10 + GpsText::Session::BUSY_BACKOFF_MS;
  check(GpsText::Session::BUSY_BACKOFF_MS < GpsText::Session::ACK_TIMEOUT_MS,
        "the back-off is shorter than a lost reply's timeout");
  check(session.service(resend) == GpsText::Session::Step::SEND,
        "a busy answer is followed by a resend after the back-off");
  check(session.attempts() == 1, "the resend still spends no attempt");
  check(feed("$PAIR001,050,0*3E") == GpsText::Verdict::ACKED, "the resend is accepted");
  check(session.service(resend + 10) == GpsText::Session::Step::ACKED,
        "a receiver that was busy once ends acknowledged");

  session.begin(fix, 0);
  uint32_t now = 0;
  GpsText::Session::Step step = GpsText::Session::Step::WAIT;
  uint8_t sends = 1;
  while (session.active() && (now < 20000)) {
    (void)feed("$PAIR001,050,5*3B");
    step = session.service(now);
    while (step == GpsText::Session::Step::WAIT) {
      now += 10;
      step = session.service(now);
    }
    if (step == GpsText::Session::Step::SEND) {
      sends++;
    }
  }
  check(step == GpsText::Session::Step::FAILED,
        "a receiver busy on every send fails with its reason");
  check(session.verdict() == GpsText::Verdict::BUSY,
        "the verdict is busy, not an unanswered command");
  check(sends == GpsText::Session::BUSY_MAX + 1, "one send, then one resend per busy answer");
  check(session.attempts() == 1, "no busy answer spent an attempt");
  check(!session.active(), "the session is closed after the busy cap");

  // result 1 is bounded: a receiver that never finishes must not hold the queue
  session.begin(fix, 0);
  for (uint8_t i = 0; i < GpsText::Session::PENDING_MAX; i++) {
    (void)feed("$PAIR001,050,1*3F");
    check(session.service(0) == GpsText::Session::Step::WAIT, "pending keeps waiting");
  }
  check(feed("$PAIR001,050,1*3F") == GpsText::Verdict::PENDING, "one more pending answer");
  check(session.service(0) == GpsText::Session::Step::TIMEOUT,
        "past the pending cap the session gives up");
  check(session.verdict() == GpsText::Verdict::STALLED, "the verdict is stalled, not unanswered");

  return g_Failures == before;
}

// f. The settle window. A Unicore $OK names no command, so one that arrives
// after its own command failed must not acknowledge the next one.
bool testSettle() {
  std::cout << "test: a late Unicore ack is dropped before the next command\n";
  const int before = g_Failures;

  GpsText::Settle settle;
  check(!settle.armed() && settle.open(0), "an untouched gate is open");
  settle.arm(1000, GpsText::Session::ACK_TIMEOUT_MS);
  check(settle.armed() && !settle.open(1500), "a closed gate stays closed inside the window");
  check(settle.remaining(1500) == 500, "the gate reports its remaining time");
  check(settle.open(2000) && !settle.armed(), "the window expires after one timeout");
  settle.arm(0, 1000);
  check(!settle.open(999) && settle.open(1000), "the deadline is inclusive at the boundary");

  auto lineOf = [](const char *text) {
    GpsText::Line line;
    const std::string wire = text;
    (void)GpsText::parse(wire.data(), wire.size(), line);
    return line;
  };

  check(GpsText::windowed(lineOf("$OK*04\r\n")), "a bare $OK can answer any Unicore command");
  check(GpsText::windowed(lineOf("$FAIL,0*1E\r\n")), "a bare $FAIL can answer any Unicore command");
  check(GpsText::windowed(lineOf("$CFGNAV,200*33\r\n")),
        "a named Unicore reply names no port or id, so it is windowed too");
  check(!GpsText::windowed(lineOf("$PDTINFO,UC6580,G1,R1*00\r\n")),
        "identification is not an acknowledgement and is never windowed");
  check(!GpsText::windowed(lineOf("$PAIR001,050,0*3E\r\n")),
        "a Quectel ack names its packet id, so it is never windowed");
  check(!GpsText::windowed(lineOf("$GPGGA,1*00\r\n")), "and NMEA is never windowed");

  // the sequence the review drove: A times out, B starts, A's late $OK arrives
  GpsText::Session session;
  const GpsText::Command a = Unicore::messageRate(Unicore::MSG_GGA, 0);
  const GpsText::Command b = Unicore::navRate(1000);
  session.begin(a, 0);
  check(session.service(1000) == GpsText::Session::Step::SEND, "the first command resends");
  check(session.service(2000) == GpsText::Session::Step::SEND, "and resends again");
  check(session.service(3000) == GpsText::Session::Step::TIMEOUT, "then times out");
  GpsText::Settle gate;
  gate.arm(3000, GpsText::Session::ACK_TIMEOUT_MS);
  session.begin(b, 3000);
  const GpsText::Line lateOk = lineOf("$OK*04\r\n");
  check(!gate.open(3500) && GpsText::windowed(lateOk),
        "the late ack is inside the window and is dropped");
  check(session.service(3500) == GpsText::Session::Step::WAIT, "the next command is still waiting");
  // The contrast: with no gate the same bytes ack a command that never
  // answered them, which is the defect this window closes.
  GpsText::Session ungated;
  ungated.begin(b, 3000);
  check(ungated.accept(lateOk) == GpsText::Verdict::ACKED,
        "without the gate the late ack is credited to the next command");

  return g_Failures == before;
}

// f. Quectel::plan. Every value here comes from the command table of plan 388.
bool testQuectelPlan() {
  std::cout << "test: the Quectel planner\n";
  const int before = g_Failures;

  GpsText::Request request;
  request.rate_ms = 200;
  request.sentences = GpsText::SentenceSet::PRUNE;
  request.sentences_set = true;
  request.gnss = GpsText::GNSS_GPS | GpsText::GNSS_GAL;
  request.gnss_set = GpsText::GNSS_ALL;
  request.platform = 1;
  Quectel::Plan plan = Quectel::plan(request);

  check(plan.rate_ms == 200 && !plan.rate_refused, "200 ms is inside PAIR050's range");
  check(plan.gnss == (GpsText::GNSS_GPS | GpsText::GNSS_GAL), "the plan keeps the mask");
  check(!plan.gnss_refused, "GPS plus Galileo is a documented combination");
  check(!plan.platform_refused && plan.nav_mode == 0, "portable is PAIR080 normal mode");
  check(!plan.sbas, "SBAS off is sent because the mask decides it");

  // the search mode, six sentence commands, the fix rate, the mode, SBAS
  check(plan.commands.size() == 10, "the plan queues ten commands");
  check(plan.commands[0].body == "PAIR066,1,0,1,0,0,0",
        "PAIR066 is first because it reboots the module (Q76 2.3.15 page 43)");
  check(plan.commands[0].settle_ms == Quectel::SEARCH_SETTLE_MS,
        "and the next command waits for the reboot");
  check(plan.commands[1].body == "PAIR062,0,1", "PRUNE keeps GGA");
  check(plan.commands[2].body == "PAIR062,1,0", "PRUNE drops GLL");
  check(plan.commands[3].body == "PAIR062,2,0", "PRUNE drops GSA");
  check(plan.commands[4].body == "PAIR062,3,0", "PRUNE drops GSV");
  check(plan.commands[5].body == "PAIR062,4,1", "PRUNE keeps RMC");
  check(plan.commands[6].body == "PAIR062,5,0", "PRUNE drops VTG");
  check(plan.commands[7].body == "PAIR050,200", "the fix rate follows the sentence set");
  check(plan.commands[8].body == "PAIR080,0", "portable maps to normal");
  check(plan.commands[9].body == "PAIR410,0", "SBAS is decided by the mask");

  // The read-back of a plan that writes the search mode is PAIR067 (Q76
  // 2.3.16 pages 44 and 45), the document's own example byte for byte.
  check(plan.check.valid() && plan.check.read.body == "PAIR067" && plan.check.read.check
            && GpsText::frame(plan.check.read.body) == "$PAIR067*3B\r\n",
        "the search mode is read back with PAIR067");
  const GpsText::Line all = lineOf("$PAIR067,1,1,1,1,1,0*3A", "pair067");
  GpsText::Check every = plan.check;
  every.expect = 0x1f;
  check(GpsText::checkMatches(every, all), "the example reply is GPS through QZSS on");
  check(!GpsText::checkMatches(plan.check, all), "and does not confirm a GPS and Galileo plan");
  check(GpsText::checkMatches(plan.check, lineOf("$PAIR067,1,0,1,0,0,0*3B", "gps gal")),
        "GPS and Galileo confirm it");
  check(GpsText::checkMatches(plan.check, lineOf("$PAIR067,1,0,1,0,0,0*3B", "gps gal"))
            && !GpsText::checkMatches(plan.check, lineOf("$PAIR051,1000*13", "other")),
        "a reply of another name never confirms it");
  // Only the five masked flags are read: the Reserved field after them is not
  // the plan's, and may be empty or carry any value.
  check(GpsText::checkMatches(plan.check, lineOf(GpsText::frame("PAIR067,1,0,1,0,0,"), "empty")),
        "an empty Reserved field still confirms the plan");
  check(GpsText::checkMatches(plan.check, lineOf(GpsText::frame("PAIR067,1,0,1,0,0,7"), "res 7")),
        "a Reserved value is not compared");
  check(!GpsText::checkMatches(plan.check, lineOf(GpsText::frame("PAIR067,1,0,1,0"), "short")),
        "a reply without the QZSS flag confirms nothing");
  // A get is answered by $PAIR001,<id>,0 and then the value; the ack alone is
  // not the answer, a refusal is
  const GpsText::Command get = plan.check.read;
  check(GpsText::match(lineOf("$PAIR001,067,0*3A", "get ack"), get) == GpsText::Verdict::NONE,
        "the get's ack waits for the value");
  check(GpsText::match(lineOf("$PAIR001,067,3*39", "get refused"), get)
            == GpsText::Verdict::UNSUPPORTED,
        "an unsupported get is refused");
  check(GpsText::match(all, get) == GpsText::Verdict::ACKED, "the value answers the get");

  // without a search mode, the fix interval is read back (Q76 2.3.10 page 39)
  request = GpsText::Request();
  request.rate_ms = 500;
  plan = Quectel::plan(request);
  check(plan.check.valid() && plan.check.read.body == "PAIR051"
            && GpsText::frame(plan.check.read.body) == "$PAIR051*3E\r\n",
        "the fix rate is read back with PAIR051");
  check(!GpsText::checkMatches(plan.check, lineOf("$PAIR051,1000*13", "default rate")),
        "the 1 Hz default does not confirm a 500 ms plan");
  request = GpsText::Request();
  request.platform = 1;
  check(!Quectel::plan(request).check.valid(),
        "a plan with nothing to read back has no check and is never skipped");

  // the two-of-three gap: GPS plus GLONASS plus Galileo is not in the list
  request = GpsText::Request();
  request.gnss = GpsText::GNSS_GPS | GpsText::GNSS_GLO | GpsText::GNSS_GAL;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Quectel::plan(request);
  check(plan.gnss_refused, "GPS plus GLONASS plus Galileo is refused");
  check(plan.commands.size() == 1, "only the SBAS command is left");
  check(plan.commands[0].body == "PAIR410,0", "SBAS is still decided");

  // all three plus QZSS is documented
  request = GpsText::Request();
  request.gnss = GpsText::GNSS_GPS | GpsText::GNSS_GLO | GpsText::GNSS_GAL | GpsText::GNSS_BDS
                 | GpsText::GNSS_QZSS;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Quectel::plan(request);
  check(!plan.gnss_refused, "the full set is documented");
  check(plan.commands.size() == 2 && plan.commands[1].body == "PAIR410,0"
            && plan.commands[0].body == "PAIR066,1,1,1,1,1,0",
        "the full set is written in PAIR066 field order, Galileo before BDS");

  // pedestrian is fitness mode, which forbids SBAS on the same receiver
  request = GpsText::Request();
  request.gnss = GpsText::GNSS_GPS | GpsText::GNSS_SBAS;
  request.gnss_set = GpsText::GNSS_ALL;
  request.platform = 3;
  plan = Quectel::plan(request);
  check(plan.nav_mode == 1, "pedestrian maps to PAIR080 fitness");
  check(plan.sbas_refused && !plan.sbas, "fitness mode refuses SBAS (Q76 2.3.34 page 60)");
  check(plan.commands.size() == 2, "the mode and the constellation are queued");
  check(plan.commands[1].body == "PAIR080,1", "the fitness mode follows");
  check(plan.commands[0].body == "PAIR066,1,0,0,0,0,0", "the search mode goes first");

  // stationary has no LC76G mode, and vehicle has none on either document
  request = GpsText::Request();
  request.platform = 2;
  plan = Quectel::plan(request);
  check(plan.platform_refused && plan.commands.empty(), "stationary is refused on an LC76G");
  request.platform = 4;
  plan = Quectel::plan(request);
  check(plan.platform_refused, "vehicle is refused, not faked");

  // a Q29 part has a stationary mode, 4 (Q29 2.4.23 page 72)
  check(Quectel::q29Model("LC29HAANR01A04S") && Quectel::q29Model("LC79HALNR01A01S")
            && !Quectel::q29Model("LC76GABNR02A01S") && !Quectel::q29Model(""),
        "the Q29 parts are named by their version string");
  request = GpsText::Request();
  request.q29 = true;
  request.platform = 2;
  plan = Quectel::plan(request);
  check(!plan.platform_refused && (plan.nav_mode == 4) && (plan.commands.size() == 1)
            && (plan.commands[0].body == "PAIR080,4"),
        "stationary is PAIR080,4 on a Q29 part");
  check(!plan.commands.empty() && (GpsText::frame(plan.commands[0].body) == "$PAIR080,4*2A\r\n"),
        "and frames as such");
  request.platform = 4;
  plan = Quectel::plan(request);
  check(plan.platform_refused, "vehicle stays refused on a Q29 part");

  // A Q29 part's dual-band search modes are GPS, Galileo and BDS, with GLONASS
  // and QZSS optional (Q29 2.4.15 note 3 page 65); its L1 modes need PAIR104.
  const uint8_t dual = GpsText::GNSS_GPS | GpsText::GNSS_GAL | GpsText::GNSS_BDS;
  check(Quectel::gnssSupported(dual, true), "GPS, Galileo and BDS is the Q29 dual-band set");
  check(Quectel::gnssSupported(dual | GpsText::GNSS_GLO | GpsText::GNSS_QZSS, true),
        "with GLONASS and QZSS too");
  check(!Quectel::gnssSupported(dual, false),
        "the same set is the two-of-three gap on an LC76G (Q76 2.3.15 note 2 page 44)");
  check(!Quectel::gnssSupported(GpsText::GNSS_GPS, true)
            && !Quectel::gnssSupported(GpsText::GNSS_GPS | GpsText::GNSS_GAL, true),
        "an L1 set is refused on a Q29 part");
  request = GpsText::Request();
  request.q29 = true;
  request.gnss = dual;
  request.gnss_set = GpsText::GNSS_ALL & ~GpsText::GNSS_SBAS;
  plan = Quectel::plan(request);
  check(!plan.gnss_refused && (plan.commands.size() == 1)
            && (GpsText::frame(plan.commands[0].body) == "$PAIR066,1,0,1,1,0,0*3B\r\n"),
        "the Q29 dual-band example frame, byte for byte (Q29 2.4.15 page 64)");

  // A fingerprint names the frames a plan puts on the wire, so the driver can
  // tell a plan the receiver already runs from a changed one.
  request = GpsText::Request();
  request.rate_ms = 500;
  request.gnss = GpsText::GNSS_GPS;
  request.gnss_set = GpsText::GNSS_ALL;
  const uint32_t first = Quectel::plan(request).fingerprint;
  check(first != 0, "a fingerprint is never zero");
  check(Quectel::plan(request).fingerprint == first, "the same settings give the same value");
  request.rate_ms = 1000;
  check(Quectel::plan(request).fingerprint != first, "a changed rate changes it");
  check(GpsText::fingerprint({}, 0) != 0, "an empty plan has one too");
  std::vector<GpsText::Command> split(2);
  split[0].body = "AB";
  split[1].body = "C";
  std::vector<GpsText::Command> joined(2);
  joined[0].body = "A";
  joined[1].body = "BC";
  check(GpsText::fingerprint(split, 0) != GpsText::fingerprint(joined, 0),
        "the command boundaries count");

  // a rate outside PAIR050's documented range is refused
  request = GpsText::Request();
  request.rate_ms = 50;
  plan = Quectel::plan(request);
  check(plan.rate_refused && plan.rate_ms == 0, "50 ms is outside PAIR050's 100 to 1000 ms");

  // standby: PAIR650 accepts 0 and 10 s upward, so a 5 s duty gap is refused
  GpsText::Command standby;
  check(!Quectel::standby(5, standby), "a 5 s backup interval is refused");
  check(Quectel::standby(10, standby) && standby.body == "PAIR650,10",
        "10 s is the documented minimum (Q76 2.3.46 page 69)");
  check(Quectel::standby(15, standby) && standby.body == "PAIR650,15", "15 s is accepted");
  check(!Quectel::standby(Quectel::BACKUP_MAX_S + 1, standby), "past two years is refused");

  check(Quectel::powerBackOn("LC29HAANR01A04S").body == "PAIR002",
        "a refused cut powers the GNSS back on with PAIR002 (Q76 2.3.2 page 34)");
  check(Quectel::powerBackOn("LC76GABNR02A01S").body == "PAIR002",
        "an LC76G takes the same power-on");
  check(Quectel::powerBackOn("LC86GABNR01A01S").body == "PAIR004",
        "an LC86G has no PAIR002, so it takes the hot start (Q76 2.3.2 note page 34)");
  check(Quectel::powerBackOn("").body == "PAIR004",
        "an unread model takes the command every part documents");
  check(Quectel::restart(0).body == "PAIR004", "hot start is PAIR004");
  check(Quectel::restart(1).body == "PAIR005", "warm start is PAIR005");
  check(Quectel::restart(2).body == "PAIR006", "cold start is PAIR006");
  check(Quectel::lockSleep().body == "PAIR382,1", "the sleep lock precedes a GNSS stop");
  check(Quectel::saveSettings().body == "PAIR513", "the settings save is PAIR513");
  check(Quectel::saveNavigation().body == "PAIR511", "the navigation save is PAIR511");
  check(Quectel::verNo().body == "PQTMVERNO" && Quectel::verNo().ack == "PQTMVERNO",
        "identification is a bare PQTMVERNO");

  return g_Failures == before;
}

// g. Unicore::plan.
bool testUnicorePlan() {
  std::cout << "test: the Unicore planner\n";
  const int before = g_Failures;

  GpsText::Request request;
  request.rate_ms = 100;
  request.sentences = GpsText::SentenceSet::SATELLITE;
  request.sentences_set = true;
  request.gnss = GpsText::GNSS_GPS | GpsText::GNSS_GAL | GpsText::GNSS_BDS;
  request.gnss_set = GpsText::GNSS_ALL;
  Unicore::Plan plan = Unicore::plan(request);

  check(plan.rate_ms == 100 && !plan.rate_refused, "100 ms is inside CFGNAV's range");
  check(plan.commands.size() == 8, "the system read, six sentence commands and the rate");
  // The CFGSYS write resets the part (UC 3.3 page 44), and a configuration that
  // is not saved "will not be effective after the reset" (Table 3-24 page 47),
  // so the read, and the write built from it, go before everything else.
  check(plan.commands[0].body == "CFGSYS" && plan.commands[0].query,
        "the plan starts with the CFGSYS read");
  check(plan.commands[1].body == "CFGMSG,0,0,1", "SATELLITE keeps GGA");
  check(plan.commands[3].body == "CFGMSG,0,2,1", "SATELLITE adds GSA");
  check(plan.commands[4].body == "CFGMSG,0,3,1", "SATELLITE adds GSV");
  check(plan.commands[2].body == "CFGMSG,0,1,0", "SATELLITE drops GLL");
  check(plan.commands[7].body == "CFGNAV,100,100,", "the two rates must match (UC 3.3 page 43)");
  check(plan.commands[0].settle_ms >= GpsText::Session::ACK_TIMEOUT_MS,
        "the read closes the $OK seam for as long as a failure does");
  check(Unicore::system(GpsText::GNSS_GPS, 0).settle_ms >= 1000,
        "the write gives the reset it causes a second before the next command");
  check(plan.sys_mask == (Unicore::SYS_GPS_L1CA | Unicore::SYS_BDS_B1I | Unicore::SYS_GAL_E1),
        "GPS L1CA, BDS B1I and Galileo E1 are bits 0, 4 and 12 (UC 3.3 page 45)");
  const uint8_t three = GpsText::GNSS_GPS | GpsText::GNSS_GAL | GpsText::GNSS_BDS;
  check(Unicore::system(three, 0).body == "CFGSYS,h1011", "an L1 receiver gets the L1 bits only");
  check(Unicore::system(three, 0x55155).body == "CFGSYS,h5055",
        "a dual-frequency receiver keeps GPS L5, B2a and E5a (UC 3.3 Table 3-21 page 45)");
  check(Unicore::system(GpsText::GNSS_GPS | GpsText::GNSS_BDS, 0x55155).body == "CFGSYS,h55",
        "the L5 bit of a constellation turned off goes with it");
  check(Unicore::keptBands(GpsText::GNSS_GPS | GpsText::GNSS_QZSS, Unicore::SYS_GPS_L5)
            == Unicore::SYS_GPS_L5,
        "an L5 bit the receiver did not report is never added");
  // B1C (bit 7) and B3I (bit 29) are BDS bands furble has no setting for; a
  // write that keeps BDS keeps them, and one that drops BDS drops them
  // (UC 3.3 Table 3-21 pages 45 and 46).
  const uint32_t bds = Unicore::SYS_BDS_B1I | Unicore::SYS_BDS_B1C | (1UL << 29);
  check(Unicore::system(GpsText::GNSS_GPS | GpsText::GNSS_BDS, bds).body == "CFGSYS,h20000091",
        "the other BDS bands stay with BDS");
  check(Unicore::system(GpsText::GNSS_GPS, bds).body == "CFGSYS,h1", "and go with it");
  check(Unicore::system(GpsText::GNSS_GPS, Unicore::SYS_GPS_L1CA | (1UL << 24)).body
            == "CFGSYS,h1000001",
        "a bit of a constellation furble has no setting for (NavIC) is kept");
  uint32_t parsed = 7;
  check(!Unicore::parseSystem(lineOf("$CFGSYS, 12*14", "space"), parsed)
            && !Unicore::parseSystem(lineOf("$CFGSYS,-1*2B", "sign"), parsed)
            && !Unicore::parseSystem(lineOf("$CFGSYS,h-1*43", "hex sign"), parsed)
            && !Unicore::parseSystem(lineOf("$CFGSYS,h100000000*6E", "33 bits"), parsed)
            && !Unicore::parseSystem(lineOf("$CFGSYS,h*5F", "no digits"), parsed),
        "a sign, a space, an empty value or more than 32 bits is not a mask");
  check((parsed == 7) && Unicore::parseSystem(lineOf("$CFGSYS,HFFFFFFFF*7F", "max"), parsed)
            && (parsed == 0xffffffffU),
        "a refused value leaves the mask alone, and all 32 bits parse");
  check(Unicore::save().settle_ms >= 1000,
        "the rail stays on a second after CFGSAVE (UC 3.3 Table 3-24 page 47)");
  // the read-back is the L1 part of the CFGSYS mask
  check(plan.check.valid() && plan.check.read.check && plan.check.read.body == "CFGSYS",
        "a plan with a mask is read back with CFGSYS");
  check(GpsText::checkMatches(plan.check, lineOf("$CFGSYS,h5055*5A", "dual")),
        "the receiver's dual-band mask confirms the L1 bits");
  check(!GpsText::checkMatches(plan.check, lineOf("$CFGSYS,h55155*6E", "factory")),
        "the factory mask does not");
  GpsText::Request rateOnly;
  rateOnly.rate_ms = 500;
  const Unicore::Plan ratePlan = Unicore::plan(rateOnly);
  check(ratePlan.check.valid() && ratePlan.check.read.body == "CFGNAV",
        "without a mask the navigation rate is read back (UC 3.3 Table 3-18 page 43)");
  check(GpsText::checkMatches(ratePlan.check, lineOf("$CFGNAV,500,500,0*07", "nav")),
        "the plan's rates confirm it");
  check(GpsText::checkMatches(ratePlan.check, lineOf(GpsText::frame("CFGNAV,500,1000,0"), "meas")),
        "MeasRate, the first field, is the one compared (UC 3.3 Table 3-18 page 43)");
  check(!GpsText::checkMatches(ratePlan.check, lineOf(GpsText::frame("CFGNAV,1000,500,0"), "nav")),
        "NavRate alone does not confirm it");
  check(!GpsText::checkMatches(ratePlan.check, lineOf("$CFGNAV,1000,1000,0*07", "nav default")),
        "the 1 s default does not confirm a 500 ms plan");
  check(!plan.gnss_refused, "the mask is expressible");

  request = GpsText::Request();
  request.gnss = GpsText::GNSS_QZSS;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Unicore::plan(request);
  check(plan.gnss_refused && plan.commands.empty(), "QZSS without GPS is refused");

  request = GpsText::Request();
  request.gnss = GpsText::GNSS_QZSS | GpsText::GNSS_GPS;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Unicore::plan(request);
  check(!plan.gnss_refused, "QZSS with GPS is accepted");
  check(plan.commands.size() == 1 && plan.commands[0].query
            && plan.sys_mask == (Unicore::SYS_GPS_L1CA | Unicore::SYS_QZSS_L1CA),
        "QZSS L1CA is bit 16");

  request = GpsText::Request();
  request.gnss = GpsText::GNSS_SBAS | GpsText::GNSS_GLO;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Unicore::plan(request);
  check(plan.gnss_refused, "SBAS without GPS or BDS is refused");

  request = GpsText::Request();
  request.gnss = GpsText::GNSS_SBAS | GpsText::GNSS_BDS;
  request.gnss_set = GpsText::GNSS_ALL;
  plan = Unicore::plan(request);
  check(!plan.gnss_refused && plan.commands.size() == 1
            && Unicore::system(request.gnss, 0).body == "CFGSYS,h100010",
        "SBAS is bit 20 and BDS B1I is bit 4");
  const uint32_t sbasBds = plan.fingerprint;
  request.gnss = GpsText::GNSS_SBAS | GpsText::GNSS_GPS;
  check(Unicore::plan(request).fingerprint != sbasBds,
        "the read is the same frame, so the mask it is for keys the fingerprint");

  // the dynamic platform model is $CFGDYN (UC 3.3.20 Table 3-41 page 58)
  check(Unicore::dynamicModel(Unicore::DYN_PORTABLE).body == "CFGDYN,1,0,0",
        "portable is DynModel 0 (UC 3.3 Table 3-41 page 58)");
  check(Unicore::dynamicModel(Unicore::DYN_STATIC).body == "CFGDYN,1,1,0",
        "stationary is DynModel 1");
  request = GpsText::Request();
  request.platform = 1;
  plan = Unicore::plan(request);
  check(!plan.platform_refused && plan.platform == 1, "the Portable setting is accepted");
  check(plan.commands.size() == 1 && plan.commands[0].body == "CFGDYN,1,0,0",
        "Portable is sent as CFGDYN portable");
  request = GpsText::Request();
  request.platform = 2;
  plan = Unicore::plan(request);
  check(!plan.platform_refused && plan.platform == 2, "the Stationary setting is accepted");
  check(plan.commands.size() == 1 && plan.commands[0].body == "CFGDYN,1,1,0",
        "Stationary is sent as CFGDYN static");
  request = GpsText::Request();
  request.platform = 3;
  plan = Unicore::plan(request);
  check(plan.platform_refused && plan.commands.empty(),
        "Pedestrian has no documented DynModel, so it is refused");
  request = GpsText::Request();
  request.platform = 4;
  plan = Unicore::plan(request);
  check(plan.platform_refused, "Vehicle has no documented DynModel, so it is refused");

  request = GpsText::Request();
  request.psm = GpsText::PSM_CYCLIC;
  request.rate_ms = 2000;
  plan = Unicore::plan(request);
  check(plan.psm_refused, "Unicore documents no standby command, so it is refused");
  check(plan.rate_refused, "2 s is above CFGNAV's one second example");

  // the 100 ms floor is furble's own ladder, not a documented CFGNAV bound
  check(Unicore::NAV_RATE_MIN_MS == 100, "the floor is the shortest GPS_RATE interval");
  request = GpsText::Request();
  request.rate_ms = 50;
  plan = Unicore::plan(request);
  check(plan.rate_refused, "50 ms is below the ladder and is refused");

  check(Unicore::save().body == "CFGSAVE", "the save is CFGSAVE");
  check(Unicore::restart(0).body == "RESET,0,h00", "hot start is RESET with a zero mask");
  check(Unicore::restart(1).body == "RESET,0,h01", "warm start clears bit 0");
  check(Unicore::restart(2).body == "RESET,0,hff",
        "cold start is hFF, the one the document recommends (UC 3.2 Table 3-5 page 30)");
  check(Unicore::productInfo().body == "PDTINFO", "identification is a bare PDTINFO");

  return g_Failures == before;
}

// i. The ledger behind the duty wake: what the receiver runs and what its
// flash holds. A skipped plan must never be the failure mode.
bool testLedger() {
  std::cout << "test: the plan ledger trusts only continuous evidence\n";
  const int before = g_Failures;
  using Begin = GpsText::Ledger::Begin;
  constexpr uint32_t F = 0x1234;
  constexpr uint32_t G = 0x5678;

  // the normal life: send, drain clean, save, cut, skip on the wake
  GpsText::Ledger ledger;
  check(ledger.begin(F, false) == Begin::SEND, "an unknown receiver gets the plan");
  check(ledger.held() == 0 && !ledger.needsSave(), "nothing counts while it is going out");
  ledger.finished(GpsText::Verdict::ACKED, false, false);
  ledger.finished(GpsText::Verdict::UNSUPPORTED, false, true);
  check(ledger.held() == F && ledger.needsSave(),
        "a plan whose every command was answered definitely is held once drained");
  ledger.saveDone();
  check(!ledger.needsSave() && ledger.saved() == F, "a saved plan needs no second save");
  ledger.cut(false);
  check(ledger.held() == F, "after a cut the receiver boots from that flash");
  check(ledger.begin(F, false) == Begin::SKIP, "so the wake skips the plan");

  // blocker: a restart (or a degraded retry, a resync, a relock) forgets what
  // the receiver runs, so the next pass sends the plan instead of skipping it,
  // and nothing is saved on the strength of a plan the receiver may have lost
  ledger.forget();
  check(ledger.held() == 0 && !ledger.needsSave(), "a forgotten plan is neither held nor saved");
  check(ledger.begin(F, false) == Begin::SEND, "and it is sent again");

  // a restart before the first cut: the receiver may run its defaults, so the
  // save must not record the plan as saved
  GpsText::Ledger early;
  (void)early.begin(F, false);
  early.drained();
  early.forget();
  check(!early.needsSave(), "no save of a configuration the receiver may have dropped");
  early.cut(false);
  check(early.begin(F, false) == Begin::SEND, "and the wake after the cut resends it");

  // blocker: re-entry mid-plan with the same plan keeps the queue, and a
  // command that went unanswered keeps the plan from counting
  GpsText::Ledger mid;
  (void)mid.begin(F, false);
  check(mid.begin(F, true) == Begin::KEEP, "the same plan mid-flight is left alone");
  mid.finished(GpsText::Verdict::TIMEOUT, false, false);
  mid.finished(GpsText::Verdict::ACKED, false, true);
  check(mid.held() == 0 && !mid.needsSave(),
        "a plan with an unanswered command is not held and not saved");
  check(mid.begin(F, false) == Begin::SEND, "and it is sent again in full");
  check(mid.begin(G, true) == Begin::SEND, "a changed plan mid-flight replaces the old one");
  mid.finished(GpsText::Verdict::ACKED, true, true);
  check(mid.held() == 0, "a refused CFGSYS read spoils the plan");

  // a new plan while another is held: from its first command the receiver
  // runs neither in full, so nothing is held until the new one drains
  GpsText::Ledger change;
  (void)change.begin(F, false);
  check(change.drained() == GpsText::Ledger::Drain::CLEAN, "a clean drain says so");
  check(change.begin(G, false) == Begin::SEND && change.held() == 0,
        "a changed plan clears what the receiver was believed to run");
  check(change.finished(GpsText::Verdict::TIMEOUT, false, true) == GpsText::Ledger::Drain::SPOILED,
        "an unanswered command reports a spoiled plan, so the driver retries it");
  check(change.finished(GpsText::Verdict::ACKED, false, true) == GpsText::Ledger::Drain::NONE,
        "a drain with no plan pending reports nothing");

  // a part that keeps its RAM across a cut still runs what it ran
  GpsText::Ledger kept;
  (void)kept.begin(F, false);
  kept.drained();
  kept.cut(true);
  check(kept.held() == F, "a kept RAM keeps the plan");
  kept.cut(false);
  check(kept.held() == 0, "an unsaved plan is gone after a cut without it");

  return g_Failures == before;
}

// h. demux. A vendor line is its own piece, NMEA is not disturbed, and a line
// split across reads or over the length cap is handled without growing the tail.
bool testDemux() {
  std::cout << "test: the splitter routes vendor lines without touching NMEA\n";
  const int before = g_Failures;

  const std::string stream =
      "$GPGGA,120000,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*49\r\n"
      "$PAIR001,050,0*3E\r\n"
      "$GNRMC,120000,A,4807.038,N,01131.000,E,0.0,0.0,060926,,,A*64\r\n"
      "$OK*04\r\n";
  std::vector<GpsDemux::Piece> pieces;
  const size_t used =
      GpsDemux::split(reinterpret_cast<const uint8_t *>(stream.data()), stream.size(), pieces);
  check(used == stream.size(), "the whole stream is consumed");

  std::string nmea;
  std::vector<std::string> vendors;
  for (const auto &piece : pieces) {
    const std::string text = stream.substr(piece.offset, piece.length);
    if (piece.kind == GpsDemux::Kind::NMEA) {
      nmea += text;
    } else if (piece.kind == GpsDemux::Kind::VENDOR) {
      vendors.push_back(text);
    }
  }
  check(nmea.find("$GPGGA") != std::string::npos && nmea.find("$GNRMC") != std::string::npos,
        "both NMEA sentences stay NMEA");
  check(nmea.find("$PAIR") == std::string::npos && nmea.find("$OK") == std::string::npos,
        "neither vendor line reaches the NMEA parser");
  check(vendors.size() == 2, "both vendor lines are their own piece");
  check(!vendors.empty() && vendors[0] == "$PAIR001,050,0*3E\r\n",
        "the vendor piece carries the whole sentence and its terminator");

  // the CASIC text command still goes to NMEA, so the existing path is intact
  const std::string casic = "$PCAS03,1,0,1,1,1,0,0,0,0,0,0,0,0,0,0*1E\r\n";
  pieces.clear();
  GpsDemux::split(reinterpret_cast<const uint8_t *>(casic.data()), casic.size(), pieces);
  check(pieces.size() == 1 && pieces[0].kind == GpsDemux::Kind::NMEA,
        "$PCAS stays on the NMEA path");

  // a vendor line split across two reads is buffered, not misrouted
  const std::string line = "$PAIR001,050,0*3E\r\n";
  const size_t terminator = line.find('\r');
  for (size_t cut = 1; cut < terminator; cut++) {
    pieces.clear();
    const size_t used_first =
        GpsDemux::split(reinterpret_cast<const uint8_t *>(line.data()), cut, pieces);
    bool saw_vendor_first = false;
    for (const auto &piece : pieces) {
      saw_vendor_first = saw_vendor_first || (piece.kind == GpsDemux::Kind::VENDOR);
    }
    check(!saw_vendor_first, "a partial vendor line is never emitted");
    check(used_first == 0, "a partial vendor line is kept whole");
  }

  // a runaway line cannot grow the tail past MAX_PENDING
  std::string runaway = "$PAIR001,";
  runaway.append(GpsText::MAX_LINE + 20, '9');
  pieces.clear();
  const size_t kept =
      GpsDemux::split(reinterpret_cast<const uint8_t *>(runaway.data()), runaway.size(), pieces);
  check((runaway.size() - kept) <= GpsText::MAX_LINE, "the tail stays bounded");
  bool dropped = false;
  for (const auto &piece : pieces) {
    dropped = dropped || (piece.kind == GpsDemux::Kind::DROP);
  }
  check(dropped, "an over-long vendor line is dropped a byte at a time");

  // a finished line past the cap is dropped whole, so parse() never sees it
  std::string longLine = "$PAIR001,";
  longLine.append(GpsText::MAX_LINE + 20, '9');
  longLine += "*3E\r\n";
  pieces.clear();
  const size_t longUsed =
      GpsDemux::split(reinterpret_cast<const uint8_t *>(longLine.data()), longLine.size(), pieces);
  check(longUsed == longLine.size(), "the whole over-long line is consumed");
  bool sawVendor = false;
  for (const auto &piece : pieces) {
    sawVendor = sawVendor || (piece.kind == GpsDemux::Kind::VENDOR);
  }
  check(!sawVendor, "a terminated line past MAX_LINE never becomes a vendor piece");

  // a vendor line with no terminator yet is kept, and completed on the next read
  std::vector<uint8_t> buffer;
  const std::string tail = "$CFGSYS,h1001*00";
  buffer.insert(buffer.end(), tail.begin(), tail.end());
  pieces.clear();
  size_t done = GpsDemux::split(buffer.data(), buffer.size(), pieces);
  check(done == 0 && pieces.empty(), "an unterminated vendor line waits");
  const std::string rest = "\r\n";
  buffer.insert(buffer.end(), rest.begin(), rest.end());
  pieces.clear();
  done = GpsDemux::split(buffer.data(), buffer.size(), pieces);
  check(done == buffer.size() && pieces.size() == 1 && pieces[0].kind == GpsDemux::Kind::VENDOR,
        "the completed line is one vendor piece");

  // the constellation mask is one setting shared with the UBX planner
  check((GpsText::GNSS_GPS == Ubx::GNSS_MASK_GPS) && (GpsText::GNSS_BDS == Ubx::GNSS_MASK_BDS)
            && (GpsText::GNSS_GLO == Ubx::GNSS_MASK_GLO)
            && (GpsText::GNSS_GAL == Ubx::GNSS_MASK_GAL)
            && (GpsText::GNSS_QZSS == Ubx::GNSS_MASK_QZSS)
            && (GpsText::GNSS_SBAS == Ubx::GNSS_MASK_SBAS)
            && (GpsText::GNSS_ALL == Ubx::GNSS_MASK_ALL),
        "GPS_GNSS bit values match the UBX planner");
  check((GpsText::PSM_OFF == Ubx::PSM_OFF) && (GpsText::PSM_CYCLIC == Ubx::PSM_CYCLIC)
            && (GpsText::PSM_ON_OFF == Ubx::PSM_ON_OFF),
        "GPS_PSM values match the UBX planner");

  return g_Failures == before;
}

}  // namespace

int main() {
  testFrame();
  testPrefix();
  testParse();
  testMatch();
  testSession();
  testSettle();
  testQuectelPlan();
  testUnicorePlan();
  testLedger();
  testDemux();

  if (g_Failures != 0) {
    std::cout << "gps text harness: FAIL (" << g_Failures << " of " << g_Checks << " checks)\n";
    return 1;
  }
  std::cout << "gps text harness: PASS (" << g_Checks << " checks)\n";
  return 0;
}
