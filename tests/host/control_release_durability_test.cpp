// Shutter and focus release durability across a full per-target command queue
// (plan 374).
//
// Control::Target::sendCommand() posts a camera command with a zero timeout, so
// a full per-target queue used to drop it and only log "Failed to send command
// to target." For a shutter or focus RELEASE that is the wrong command to lose:
// its PRESS has already been delivered, the camera is holding the button, and
// nothing times the hold out. Not the firmware (shutterRelease() has exactly
// one caller, the target task) and not a vendor driver (Fujifilm, Canon Remote
// and Smart, Nikon Remote, Sony and Lumix write a release byte pair or a
// release opcode; Ricoh and DJI ignore release because their press is a single
// complete capture). Two of the five producers already retry a rejected release
// for exactly this reason: include/FurbleMQTT.h says "A rejected shutter or
// focus release leaves the camera held".
//
// A target task blocks in gattWrite() with no local timeout while the peer
// stalls, and the UI loop (priority 1) keeps producing behind it. Eight slots
// is under a second of that at the intervalometer's 100 ms tick, so the queue
// does fill in the field. This test forces the same state deterministically
// instead of waiting for a stall: the "target_command_complete" sync point
// parks the target task after a delivered press, so every later command has to
// wait in the queue behind it.
//
// A release is never the command a full queue discards, and a queued release is
// displaced only by the same kind repeating later in the queue. The second half
// is the plan 546 rule as corrected by its follow-up: the head of the queue can
// be a release, not only a request, and the two release classes are not
// interchangeable on Lumix, Sony, Canon EOS Smart, Nikon Remote, Ricoh and DJI,
// where a focus release leaves the shutter held and the reverse.
//
// Steps:
//   1. connect, reach ACTIVE, and park the target task after one shutter press,
//      so the camera is holding a full press and nothing can drain the queue,
//   2. fill the queue with 8 more presses: all accepted, and the 9th refused,
//      which pins that the request path is still bounded by the queue,
//   3. send the shutter release while the queue is full. It must be accepted,
//      and it must displace a waiting request rather than grow the queue,
//   4. send the focus release in the same full state: the release set has two
//      members and both must survive,
//   5. unpark the target task and let it drain. The last shutter value the peer
//      received must be the release, not the press,
//   6. repeat a plain press and release on an empty queue, so the ordinary path
//      is pinned as unchanged,
//   7. park again and build the shape the plan 546 rule got wrong: a delivered
//      press, a shutter release behind it at the head of the queue, and seven
//      presses behind that. A focus release arriving at that full queue must be
//      accepted, because the shutter release does not cover it on Sony and the
//      other bodies listed above, and it must displace the oldest request, not
//      a newer press and not the queued shutter release, which keeps its place
//      at the head,
//   7b. fill the queue with focus releases only: a shutter release must still
//      be accepted, displacing a focus release that a later one repeats,
//   7c. interleave two GPS updates with three shots: a release must displace
//      the oldest GPS update, never a press,
//   7d. unparks the target mid-rearrangement through
//      release_queue_first_removed: the dequeuer must wait for m_QueueMutex, so
//      the focus press queued ahead of a shutter press is still delivered first,
//   8. park once more, queue a teardown, and prove that no command is accepted
//      once the teardown is queued. That check is deliberately made on a queue
//      with seven free slots, because a full queue refuses a press on its own
//      and would prove nothing about the disconnect rule.
//
// Mutation proof, each step failing for its own reason:
//   - the pre-fix sendCommand() (a release is dropped when the queue is full)
//     fails step 3 (pdFALSE) and step 5 (lastShutterValue stays
//     kShutterFullPress, which is the shutter held),
//   - the plan 546 shape (the head is received and evicted without checking
//     what it is) passes steps 3 and 4 and fails step 7, 14 writes instead of
//     15, with the head write not the release,
//   - the plan 546 fix (a release at the head refuses the incoming release)
//     fails step 7 (pdFALSE, the drain ends on a press), step 7b (pdFALSE,
//     8 writes) and step 7c (pdFALSE, 12 writes),
//   - dropping the newest press instead of the oldest request fails step 7
//     (14 writes), and dropping the oldest request without preferring a GPS
//     update fails step 7c (11 writes),
//   - disabling the m_DisconnectPending check in Target::sendCommand() fails
//     step 8, and both of its checks, because the queue there has space.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "Camera.h"
#include "Device.h"
#include "FujifilmBasic.h"
#include "FujifilmVirtualCamera.h"
#include "NimBLEDevice.h"

#include "FurbleControl.h"
#include "FurbleSettings.h"
#include "TestSyncController.h"

const char *LOG_TAG = "furble-release-durability";

namespace {

using Furble::Control;
using Furble::Host::FujifilmVirtualCamera;

int g_Failures = 0;

bool check(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "  FAIL: " << message << '\n';
    g_Failures++;
  }
  return condition;
}

uint32_t nowMs() {
  return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

bool waitForState(Control::state_t want, uint32_t timeout_ms) {
  auto &control = Control::getInstance();
  const uint32_t start = nowMs();
  while ((nowMs() - start) < timeout_ms) {
    if (control.getState() == want) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return control.getState() == want;
}

// Fill the per-target queue with `count` requests. Every send must be accepted
// while the target task is parked, because nothing is draining it.
int fillQueue(Control::cmd_t cmd, int count) {
  auto &control = Control::getInstance();
  int accepted = 0;
  for (int i = 0; i < count; i++) {
    if (control.sendCommand(cmd) == pdTRUE) {
      accepted++;
    }
  }
  return accepted;
}

}  // namespace

int main(void) {
  FurbleHostTaskScope taskScope;

  NimBLEDevice::resetMock();
  Furble::TestSync::reset();
  Furble::Device::init(Furble::TxPower::P3);
  Furble::Settings::setBool(Furble::Settings::SLEEP_CONN, false);
  Furble::Settings::setBool(Furble::Settings::TX_ADAPTIVE, false);
  Furble::Settings::setBool(Furble::Settings::RECON_BACKOFF, false);
  Furble::Settings::setBool(Furble::Settings::CONN_SAVER, false);

  auto &control = Control::getInstance();
  xTaskCreate(control_task, "control", 8192, &control, 4, nullptr);

  FujifilmVirtualCamera peer;
  NimBLEDevice::setMockPeer(&peer);
  const NimBLEAdvertisedDevice advertisement = peer.advertisement();
  auto camera = std::make_shared<Furble::FujifilmBasic>(&advertisement);

  control.addActive(camera);
  control.connectAll(false);
  check(waitForState(Control::STATE_ACTIVE, 8000), "session reaches active");
  check(control.getConnectedTargetCount() == 1, "one connected target");
  check(peer.connected(), "peer link is up");

  // Step 1: park the target task after a delivered press. The park is the
  // stalled gattWrite() the field hits, without the wait.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE,
        "the first press is accepted by the empty queue");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked after delivering the press");
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterFullPress,
        "the camera is holding a full press while the task is parked");

  // Step 2: fill the queue behind the parked task. The length is
  // Target::m_QueueLength, 8.
  const int filled = fillQueue(Control::CMD_SHUTTER_PRESS, 8);
  check(filled == 8, "eight presses fill the per-target queue");
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdFALSE,
        "a request is still bounded by the full queue");

  // Step 3: the release behind that press must get in. This is the defect.
  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE,
        "shutter release is accepted by a full queue");

  // Step 4: the focus release is the other member of the release set, and the
  // queue the shutter release just refilled is full again.
  check(control.sendCommand(Control::CMD_FOCUS_RELEASE) == pdTRUE,
        "focus release is accepted by a full queue");

  // Step 5: drain. The peer's last shutter value is the camera's final button
  // state, so it must be the release.
  Furble::TestSync::release("target_command_complete");
  check(control.waitForCameraCommands(10000), "the target queue drains after the releases");
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterRelease,
        "the camera ends with the shutter released");

  // Step 6: the ordinary path is unchanged: a press and release pair on an
  // empty queue reaches the camera in order and ends released.
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press on an empty queue");
  check(control.waitForCameraCommands(5000), "the press drains");
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterFullPress,
        "the camera holds the press");
  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE, "release on an empty queue");
  check(control.waitForCameraCommands(5000), "the release drains");
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterRelease, "the camera releases");

  // Step 7: a release must not evict a queued release, and a release of the
  // other kind must still get in. Park again and build the shape plan 546 got
  // wrong: a delivered press, the shutter release that answers it at the head of
  // the queue, then a focus press and six shutter presses. A focus release
  // arriving at that full queue is not covered by the shutter release (on Sony a
  // focus release is FOCUS_UP and a shutter release SHUTTER_UP), so it must be
  // accepted, displace the oldest request behind the head, which is the focus
  // press, and leave the queued shutter release where it was. Fujifilm writes a
  // shutter release as two frames (01 00, 00 00), a press as two (01 00, 02 00),
  // a focus press and a focus release as one each (01 00, 00 00): the shutter
  // release, six presses and the focus release are 15 writes, and dropping the
  // newest press instead of the oldest request would be 14. The refusal the
  // plan 546 rule made is caught by the return value and by a drain that ends
  // on a press. The first two writes pin the release at the head.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press before the second park");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked again after delivering the press");
  const size_t evictionBaseline = peer.shutterAccepted();
  const size_t journalBaseline = peer.writes().size();

  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE,
        "the shutter release behind the press is queued");
  check(control.sendCommand(Control::CMD_FOCUS_PRESS) == pdTRUE,
        "the oldest request behind it is a focus press");
  check(fillQueue(Control::CMD_SHUTTER_PRESS, 6) == 6, "six presses fill the queue behind it");
  check(control.sendCommand(Control::CMD_FOCUS_RELEASE) == pdTRUE,
        "a focus release behind a queued shutter release is accepted, not refused");

  Furble::TestSync::release("target_command_complete");
  check(control.waitForCameraCommands(10000), "the target queue drains after the focus release");
  const size_t evictionWrites = peer.shutterAccepted() - evictionBaseline;
  check(evictionWrites == 15,
        "the oldest request made room, not a release or a newer press: expected 15 accepted "
        "shutter writes after the "
        "press, saw "
            + std::to_string(evictionWrites));
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterRelease,
        "the focus release reaches the camera last, behind the presses");
  std::vector<std::vector<uint8_t>> shutterWrites;
  const auto journal = peer.writes();
  for (size_t i = journalBaseline; i < journal.size(); i++) {
    if (journal[i].characteristic
        == FujifilmVirtualCamera::shutterCharacteristicUUID().toString()) {
      shutterWrites.push_back(journal[i].payload);
    }
  }
  const std::vector<uint8_t> command {0x01, 0x00};
  const std::vector<uint8_t> release {FujifilmVirtualCamera::kShutterRelease, 0x00};
  check(
      (shutterWrites.size() >= 2) && (shutterWrites[0] == command) && (shutterWrites[1] == release),
      "the queued shutter release kept its place at the head of the queue");

  // Step 7b: a queue of releases only. Eight focus releases fill it; a shutter
  // release is not covered by any of them, so it must be accepted, and the
  // command it displaces can only be a focus release that a later one repeats.
  // Seven focus releases and the shutter release are 9 writes, where a refusal
  // would be 8.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press before the third park");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked a third time after delivering the press");
  const size_t releasesBaseline = peer.shutterAccepted();
  check(fillQueue(Control::CMD_FOCUS_RELEASE, 8) == 8, "eight focus releases fill the queue");
  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE,
        "a shutter release is accepted by a queue holding only focus releases");
  Furble::TestSync::release("target_command_complete");
  check(control.waitForCameraCommands(10000), "the release-only queue drains");
  const size_t releasesWrites = peer.shutterAccepted() - releasesBaseline;
  check(releasesWrites == 9,
        "one repeated focus release made room: expected 9 accepted shutter writes, saw "
            + std::to_string(releasesWrites));
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterRelease,
        "the camera ends the release-only drain released");

  // Step 7c: a GPS update goes before a press. The control task forwards each
  // CMD_GPS_UPDATE to the target queue, and the update only re-sends the stored
  // fix, so dropping one loses nothing a newer fix does not carry. Build
  // [press, GPS, release, press, GPS, release, press, release] and send a focus
  // release: the first GPS update must make room, so all three shots survive.
  // Three presses, three releases and the focus release are 13 writes; dropping
  // the first press instead would be 11.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press before the fourth park");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked a fourth time after delivering the press");
  const size_t gpsBaseline = peer.shutterAccepted();
  for (int shot = 0; shot < 3; shot++) {
    check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "a shot's press is queued");
    if (shot < 2) {
      check(control.sendCommand(Control::CMD_GPS_UPDATE) == pdTRUE,
            "a GPS update reaches the control queue");
      // The control task forwards it to the target queue; wait for that hop so
      // the update sits between the press and the release.
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE,
          "a shot's release is queued");
  }
  check(control.sendCommand(Control::CMD_FOCUS_RELEASE) == pdTRUE,
        "a focus release is accepted by a queue holding GPS updates");
  Furble::TestSync::release("target_command_complete");
  check(control.waitForCameraCommands(10000), "the GPS queue drains");
  const size_t gpsWrites = peer.shutterAccepted() - gpsBaseline;
  check(gpsWrites == 13,
        "a GPS update made room before any press: expected 13 accepted shutter writes, saw "
            + std::to_string(gpsWrites));

  // Step 7d: the target task's dequeue cannot interleave with the producer's
  // drain and re-send. A full queue with a focus press at the head, a shutter
  // press behind it, five more presses and a GPS update the eviction prefers
  // (the GPS update is the victim) is rearranged by a shutter release. The
  // release_queue_first_removed point fires with the head removed and the rest
  // still to come, and its callback unparks the target so it tries to dequeue
  // mid-rearrangement. Without m_QueueMutex it takes the shutter press and
  // delivers it before the focus press that is re-sent ahead of it; with the
  // mutex it waits until the queue is whole again and delivers the focus press
  // first. A focus press is one {01 00}, a shutter press {01 00} then
  // {02 00}, so the first three shutter writes name the order.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press before the reorder park");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked before the reorder check");
  const size_t orderJournalBaseline = peer.writes().size();

  check(control.sendCommand(Control::CMD_FOCUS_PRESS) == pdTRUE, "focus press at the head");
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "shutter press behind it");
  check(fillQueue(Control::CMD_SHUTTER_PRESS, 5) == 5, "five more presses fill the queue");
  check(control.sendCommand(Control::CMD_GPS_UPDATE) == pdTRUE,
        "a GPS update reaches the control queue");
  // The control task forwards the update to the target queue. Give it the hop
  // so the update is the eighth item, where the eviction prefers it.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  Furble::TestSync::onPoint("release_queue_first_removed", []() {
    Furble::TestSync::release("target_command_complete");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  });
  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdTRUE,
        "the shutter release is accepted and rearranges the queue");
  Furble::TestSync::onPoint("release_queue_first_removed", {});
  check(control.waitForCameraCommands(10000), "the rearranged queue drains");
  check(peer.lastShutterValue() == FujifilmVirtualCamera::kShutterRelease,
        "the camera ends the rearranged drain released");

  std::vector<std::vector<uint8_t>> orderWrites;
  const auto orderJournal = peer.writes();
  for (size_t i = orderJournalBaseline; i < orderJournal.size(); i++) {
    if (orderJournal[i].characteristic
        == FujifilmVirtualCamera::shutterCharacteristicUUID().toString()) {
      orderWrites.push_back(orderJournal[i].payload);
    }
  }
  const std::vector<uint8_t> halfPress {0x01, 0x00};
  const std::vector<uint8_t> fullPress {0x02, 0x00};
  check((orderWrites.size() >= 3) && (orderWrites[0] == halfPress) && (orderWrites[1] == halfPress)
            && (orderWrites[2] == fullPress),
        "the focus press queued ahead of the shutter press is delivered first, even though the "
        "release was rearranging the full queue");

  // Step 8: once the teardown is queued no command is accepted. The queue holds
  // exactly one item at that point, the CMD_DISCONNECT the drain left at the
  // front, so seven of its eight slots are free: a press would be appended and a
  // release would be appended behind it. A refusal here therefore proves the
  // pending teardown and nothing else, which a full queue or an eviction could
  // not do. disconnect_teardown_queued is the point that fixes the moment, so
  // the first attempt is the one that has to be refused.
  Furble::TestSync::armBarrier("target_command_complete", 15000);
  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE, "press before the teardown");
  check(Furble::TestSync::awaitArrival("target_command_complete", 5000),
        "target task parked before the teardown");

  std::atomic<bool> disconnected {false};
  Furble::TestSync::armBarrier("disconnect_teardown_queued", 15000);
  std::thread disconnector([&control, &disconnected] { disconnected = control.disconnect(); });
  check(Furble::TestSync::awaitArrival("disconnect_teardown_queued", 5000),
        "the teardown is queued at the target");

  check(control.sendCommand(Control::CMD_SHUTTER_PRESS) == pdFALSE,
        "a press is refused while the queue has free slots");
  check(control.sendCommand(Control::CMD_SHUTTER_RELEASE) == pdFALSE,
        "a release is refused while the queue has free slots");

  Furble::TestSync::release("disconnect_teardown_queued");
  Furble::TestSync::release("target_command_complete");
  disconnector.join();
  check(disconnected.load(), "the teardown reaches the target task and completes");
  check(waitForState(Control::STATE_IDLE, 5000), "disconnect returns to idle");

  // A burst drained entirely through getCommand()'s fast path must clear the
  // wake flag, or the next empty call sees the stale flag and returns CMD_ERROR
  // at once instead of waiting out the 250 ms idle tick.
  {
    Control::Target burstTarget(camera);
    for (int i = 0; i < 3; i++) {
      check(burstTarget.sendCommand(Control::CMD_SHUTTER_PRESS) == pdTRUE,
            "a burst command enters the target queue");
    }
    for (int i = 0; i < 3; i++) {
      check(burstTarget.getCommand() == Control::CMD_SHUTTER_PRESS,
            "a burst command is dequeued through the fast path");
    }
    const uint32_t start = nowMs();
    check(burstTarget.getCommand() == Control::CMD_ERROR,
          "an empty target queue returns CMD_ERROR");
    const uint32_t elapsed = nowMs() - start;
    check(elapsed >= 200, "an empty target queue after a burst waits the full 250 ms idle tick");
  }

  // A timed-out barrier means a parked thread was never released. That is a
  // test bug and must fail loudly, never hang the suite.
  check(!Furble::TestSync::anyTimedOut(), "no sync point timed out");

  if (g_Failures != 0) {
    std::cout << "control-release-durability: FAIL (" << g_Failures << " checks)\n";
    return 1;
  }
  std::cout << "control-release-durability: PASS\n";
  return 0;
}
