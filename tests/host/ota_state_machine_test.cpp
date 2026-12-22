// Host coverage for the transport-independent OTA lifecycle.
//
// The mock below is deliberately small. It records the lifecycle calls,
// exposes absolute byte checkpoints, and lets each test choose the result of
// every download poll. No ESP-IDF or network dependency is needed.

#include <cstddef>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "FurbleOTA.h"
#include "FurbleWatchdog.h"

namespace OTA = Furble::OTA;

namespace {

int g_Failures = 0;

bool check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "  FAIL: " << message << '\n';
    g_Failures++;
  }
  return condition;
}

struct Poll {
  OTA::DownloadResult result;
  size_t bytesDownloaded;
  size_t totalBytes = 0;
};

class MockTransport final: public OTA::Transport {
 public:
  size_t totalBytes = 100;
  bool checkSucceeds = true;
  bool verifySucceeds = true;
  bool applySucceeds = true;
  std::vector<Poll> plan;
  std::vector<size_t> checkOffsets;
  std::vector<std::string> checkUrls;
  size_t checkCalls = 0;
  size_t downloadCalls = 0;
  size_t verifyCalls = 0;
  size_t applyCalls = 0;
  size_t abortCalls = 0;

  bool check(const char *url, size_t resumeOffset, size_t &total) override {
    checkCalls++;
    checkOffsets.push_back(resumeOffset);
    checkUrls.emplace_back(url == nullptr ? "" : url);
    planIndex = 0;
    total = totalBytes;
    return checkSucceeds;
  }

  OTA::DownloadProgress download() override {
    downloadCalls++;
    OTA::DownloadProgress progress;
    if (planIndex >= plan.size()) {
      progress.result = OTA::DownloadResult::Failed;
      return progress;
    }

    const Poll poll = plan[planIndex++];
    progress.result = poll.result;
    progress.bytesDownloaded = poll.bytesDownloaded;
    progress.totalBytes = poll.totalBytes == 0 ? totalBytes : poll.totalBytes;
    return progress;
  }

  bool verify() override {
    verifyCalls++;
    return verifySucceeds;
  }

  bool apply() override {
    applyCalls++;
    return applySucceeds;
  }

  void abort() override { abortCalls++; }

 private:
  size_t planIndex = 0;
};

bool runToTerminal(OTA::Engine &engine) {
  size_t steps = 0;
  while (engine.busy() && (steps++ < 32)) {
    engine.step();
  }
  return !engine.busy();
}

bool testCleanSuccessAndBusyRejection() {
  std::cout << "test: a clean download verifies, applies, and reaches done\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.plan = {
      {OTA::DownloadResult::InProgress, 25 },
      {OTA::DownloadResult::InProgress, 60 },
      {OTA::DownloadResult::Complete,   100},
  };
  OTA::Engine engine(transport);

  check(engine.begin("https://example.invalid/firmware.bin"), "begin accepts a URL");
  check(engine.snapshot().state == OTA::State::Checking, "begin enters checking");
  check(!engine.begin("https://example.invalid/duplicate.bin"),
        "a second begin is rejected while running");
  check(engine.lastError() == OTA::Error::Busy, "duplicate begin reports busy");
  check(engine.snapshot().state == OTA::State::Checking,
        "duplicate begin does not disrupt the active update");

  check(engine.step(), "checking step succeeds");
  check(engine.snapshot().state == OTA::State::Downloading, "successful check enters downloading");
  check(engine.step(), "first download chunk is accepted");
  check(engine.step(), "second download chunk is accepted");
  check(engine.step(), "final download chunk is accepted");
  check(engine.snapshot().state == OTA::State::Verifying, "complete download enters verifying");
  check(engine.step(), "verification step succeeds");
  check(engine.snapshot().state == OTA::State::Applying, "successful verification enters applying");
  check(engine.step(), "apply step succeeds");
  check(!engine.busy(), "clean update reaches a terminal state");
  check(engine.snapshot().state == OTA::State::Done, "clean update reaches done");
  check(engine.snapshot().error == OTA::Error::None, "clean update has no error");
  check(engine.snapshot().progress == 100, "clean update reports 100 percent");
  check(engine.snapshot().bytesDownloaded == 100, "clean update reports all bytes");
  check(engine.lastError() == OTA::Error::None, "successful completion clears transient errors");
  check(transport.checkCalls == 1, "transport check runs once");
  check(transport.downloadCalls == 3, "transport is polled once per planned chunk");
  check(transport.verifyCalls == 1, "transport verify runs once");
  check(transport.applyCalls == 1, "transport apply runs once");
  check(transport.abortCalls == 0, "successful update is not aborted");
  check(transport.checkUrls.front() == "https://example.invalid/firmware.bin",
        "transport receives the requested URL");

  return g_Failures == before;
}

bool testMidDownloadFailure() {
  std::cout << "test: a mid-download transport failure reaches error\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.plan = {
      {OTA::DownloadResult::InProgress, 32},
      {OTA::DownloadResult::Failed,     32},
  };
  OTA::Engine engine(transport);

  check(engine.begin("https://example.invalid/broken.bin"), "failure case begins");
  check(engine.step(), "failure case completes checking");
  check(engine.step(), "first download chunk is accepted");
  check(engine.snapshot().progress == 32, "failure case preserves its checkpoint");
  check(!engine.step(), "failed download step returns false");
  check(engine.snapshot().state == OTA::State::Error, "failed download reaches error");
  check(engine.snapshot().error == OTA::Error::DownloadFailed,
        "failed download reports download_failed");
  check(transport.abortCalls == 1, "failed download aborts the transport");
  check(transport.verifyCalls == 0, "failed download never verifies");
  check(transport.applyCalls == 0, "failed download never applies");

  return g_Failures == before;
}

bool testVerificationFailure() {
  std::cout << "test: a verification failure reaches error without applying\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.verifySucceeds = false;
  transport.plan = {
      {OTA::DownloadResult::Complete, 100}
  };
  OTA::Engine engine(transport);

  check(engine.begin("https://example.invalid/unsigned.bin"), "verify case begins");
  check(runToTerminal(engine), "verify failure reaches a terminal state");
  check(engine.snapshot().state == OTA::State::Error, "verify failure reaches error");
  check(engine.snapshot().error == OTA::Error::VerificationFailed,
        "verify failure reports verification_failed");
  check(transport.verifyCalls == 1, "transport verify runs once on failure");
  check(transport.applyCalls == 0, "verification failure never applies the image");
  check(transport.abortCalls == 1, "verification failure aborts the transport");

  return g_Failures == before;
}

bool testProgressIsMonotonic() {
  std::cout << "test: reported progress never moves backwards\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.plan = {
      {OTA::DownloadResult::InProgress, 7  },
      {OTA::DownloadResult::InProgress, 34 },
      {OTA::DownloadResult::InProgress, 65 },
      {OTA::DownloadResult::Complete,   100},
  };
  OTA::Engine engine(transport);
  check(engine.begin("https://example.invalid/monotonic.bin"), "progress case begins");

  uint8_t previous = engine.snapshot().progress;
  size_t steps = 0;
  while (engine.busy() && (steps++ < 32)) {
    check(engine.step(), "progress step is accepted");
    const uint8_t current = engine.snapshot().progress;
    check(current >= previous, "progress is monotonic");
    previous = current;
  }
  check(engine.snapshot().state == OTA::State::Done, "progress case reaches done");
  check(previous == 100, "progress case ends at 100 percent");

  return g_Failures == before;
}

bool testResumeFromCheckpoint() {
  std::cout << "test: a later attempt resumes from the failed checkpoint\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.plan = {
      {OTA::DownloadResult::InProgress, 32},
      {OTA::DownloadResult::Failed,     32},
  };
  OTA::Engine engine(transport);
  check(engine.begin("https://example.invalid/resume.bin"), "resume case begins");
  check(engine.step(), "resume case completes checking");
  check(engine.step(), "resume case records the first chunk");
  check(!engine.step(), "resume case records the failed chunk");
  const size_t checkpoint = engine.snapshot().bytesDownloaded;
  check(checkpoint == 32, "resume case exposes the failed checkpoint");

  transport.plan = {
      {OTA::DownloadResult::InProgress, 64 },
      {OTA::DownloadResult::Complete,   100},
  };
  check(engine.begin("https://example.invalid/resume.bin", checkpoint),
        "a new attempt accepts the checkpoint");
  check(runToTerminal(engine), "resumed update reaches a terminal state");
  check(engine.snapshot().state == OTA::State::Done, "resumed update reaches done");
  check(engine.snapshot().progress == 100, "resumed update reports 100 percent");
  check(transport.checkCalls == 2, "resume uses two transport checks total");
  check(transport.checkOffsets.size() == 2, "resume records both offsets");
  check(transport.checkOffsets[0] == 0, "first attempt starts at zero");
  check(transport.checkOffsets[1] == checkpoint, "second attempt starts at checkpoint");

  return g_Failures == before;
}

bool testAbortPreservesCheckpoint() {
  std::cout << "test: abort stops the transfer and preserves its checkpoint\n";
  const int before = g_Failures;

  MockTransport transport;
  transport.plan = {
      {OTA::DownloadResult::InProgress, 28},
      {OTA::DownloadResult::InProgress, 56},
  };
  OTA::Engine engine(transport);
  check(engine.begin("https://example.invalid/abort.bin"), "abort case begins");
  check(engine.step(), "abort case completes checking");
  check(engine.step(), "abort case records its checkpoint");
  engine.abort();

  check(!engine.busy(), "aborted update is no longer busy");
  check(engine.snapshot().state == OTA::State::Error, "aborted update reaches error");
  check(engine.snapshot().error == OTA::Error::Aborted, "abort reports aborted");
  check(engine.snapshot().bytesDownloaded == 28, "abort preserves the checkpoint");
  check(transport.abortCalls == 1, "abort calls the transport once");
  check(!engine.step(), "an aborted update does not continue downloading");

  return g_Failures == before;
}

bool testInvalidRequestsNeverReachTransport() {
  std::cout << "test: invalid requests fail before touching the transport\n";
  const int before = g_Failures;

  MockTransport transport;
  OTA::Engine engine(transport);
  check(!engine.begin(nullptr), "null URL is rejected");
  check(engine.snapshot().error == OTA::Error::InvalidRequest, "null URL reports invalid request");
  check(!engine.begin(""), "empty URL is rejected");
  const std::string tooLong(OTA::Engine::MAX_URL_LENGTH, 'x');
  check(!engine.begin(tooLong.c_str()), "URL at the storage bound is rejected");
  check(transport.checkCalls == 0, "invalid requests never check the transport");
  check(transport.abortCalls == 0, "invalid requests never abort an unopened transport");

  return g_Failures == before;
}

bool testCheckAndResumeFailuresAbort() {
  std::cout << "test: check and resume validation failures abort safely\n";
  const int before = g_Failures;

  MockTransport checkFailure;
  checkFailure.checkSucceeds = false;
  OTA::Engine first(checkFailure);
  check(first.begin("source"), "check failure case begins");
  check(!first.step(), "failed check returns false");
  check(first.snapshot().error == OTA::Error::CheckFailed, "failed check reports check_failed");
  check(checkFailure.abortCalls == 1, "failed check aborts the transport");

  MockTransport invalidResume;
  invalidResume.totalBytes = 40;
  OTA::Engine second(invalidResume);
  check(second.begin("source", 41), "resume validation is deferred until size is known");
  check(!second.step(), "resume beyond the image is rejected");
  check(second.snapshot().error == OTA::Error::InvalidResume,
        "oversized checkpoint reports invalid_resume");
  check(invalidResume.abortCalls == 1, "invalid resume aborts the transport");

  return g_Failures == before;
}

bool testDownloadInvariants() {
  std::cout << "test: inconsistent transport progress is rejected\n";
  const int before = g_Failures;

  const auto expectDownloadFailure = [](std::vector<Poll> plan, const char *message) {
    MockTransport transport;
    transport.plan = std::move(plan);
    OTA::Engine engine(transport);
    check(engine.begin("source"), "invariant case begins");
    check(engine.step(), "invariant case completes checking");
    while (engine.busy()) {
      if (!engine.step()) {
        break;
      }
    }
    check(engine.snapshot().error == OTA::Error::DownloadFailed, message);
    check(transport.abortCalls == 1, "invariant failure aborts the transport");
  };

  expectDownloadFailure(
      {
          {OTA::DownloadResult::InProgress, 50},
          {OTA::DownloadResult::InProgress, 49}
  },
      "regressing byte count fails");
  expectDownloadFailure(
      {
          {OTA::DownloadResult::InProgress, 50, 101}
  },
      "changing total size fails");
  expectDownloadFailure(
      {
          {OTA::DownloadResult::InProgress, 101}
  },
      "byte count beyond total fails");
  expectDownloadFailure(
      {
          {OTA::DownloadResult::Complete, 99}
  },
      "early completion fails");

  return g_Failures == before;
}

bool testUnknownSizeAndApplyFailure() {
  std::cout << "test: unknown sizes and apply failures remain deterministic\n";
  const int before = g_Failures;

  MockTransport unknownSize;
  unknownSize.totalBytes = 0;
  unknownSize.plan = {
      {OTA::DownloadResult::InProgress, 25,  100},
      {OTA::DownloadResult::Complete,   100, 100},
  };
  OTA::Engine first(unknownSize);
  check(first.begin("source"), "unknown-size case begins");
  check(runToTerminal(first), "unknown-size case terminates");
  check(first.snapshot().state == OTA::State::Done, "transport may reveal size during download");
  check(first.snapshot().totalBytes == 100, "revealed size is retained");

  MockTransport applyFailure;
  applyFailure.applySucceeds = false;
  applyFailure.plan = {
      {OTA::DownloadResult::Complete, 100}
  };
  OTA::Engine second(applyFailure);
  check(second.begin("source"), "apply failure case begins");
  check(runToTerminal(second), "apply failure reaches a terminal state");
  check(second.snapshot().error == OTA::Error::ApplyFailed, "apply failure is reported");
  check(applyFailure.abortCalls == 1, "apply failure aborts the transport");

  MockTransport idleAbort;
  OTA::Engine third(idleAbort);
  third.abort();
  check(third.snapshot().state == OTA::State::Idle, "idle abort is a no-op");
  check(idleAbort.abortCalls == 0, "idle abort does not touch the transport");

  return g_Failures == before;
}

bool testRollbackHealthContract() {
  std::cout << "test: pending OTA images require every boot health gate\n";
  const int before = g_Failures;

  OTA::BootHealth healthy;
  healthy.rollbackState = OTA::RollbackState::PendingVerify;
  healthy.nvsReady = true;
  healthy.platformReady = true;
  healthy.bleReady = true;
  healthy.controlReady = true;
  healthy.serviceTicks = OTA::BootHealth::MIN_SERVICE_TICKS;
  healthy.freeHeap = 50000;
  healthy.heapFloor = 40000;
  healthy.largestBlock = 10000;
  healthy.largestBlockFloor = 6144;
  healthy.uptimeSoaked = true;
  const OTA::BootDecision accepted = OTA::evaluateBootHealth(healthy);
  check(accepted.action == OTA::BootAction::MarkValid, "a healthy pending image is marked valid");
  check(accepted.failure == OTA::BootFailure::None, "healthy boot has no failure");

  const auto expectFailure = [](OTA::BootHealth input, OTA::BootFailure expectedFailure,
                                const char *message) {
    const OTA::BootDecision waiting = OTA::evaluateBootHealth(input);
    check(waiting.action == OTA::BootAction::WaitForHealth,
          "a failed gate waits during the validation window");
    check(waiting.failure == expectedFailure, "waiting preserves the diagnostic reason");
    input.validationDeadlineReached = true;
    const OTA::BootDecision expired = OTA::evaluateBootHealth(input);
    check(expired.action == OTA::BootAction::MarkInvalidRollbackAndReboot, message);
    check(expired.failure == expectedFailure, "rollback preserves the diagnostic reason");
  };

  OTA::BootHealth failed = healthy;
  failed.nvsReady = false;
  expectFailure(failed, OTA::BootFailure::Nvs, "NVS failure rolls back at the deadline");
  failed = healthy;
  failed.platformReady = false;
  expectFailure(failed, OTA::BootFailure::Platform, "platform failure rolls back at the deadline");
  failed = healthy;
  failed.bleReady = false;
  expectFailure(failed, OTA::BootFailure::Ble, "BLE failure rolls back at the deadline");
  failed = healthy;
  failed.controlReady = false;
  expectFailure(failed, OTA::BootFailure::Control,
                "control task failure rolls back at the deadline");
  failed = healthy;
  failed.serviceTicks = OTA::BootHealth::MIN_SERVICE_TICKS - 1;
  expectFailure(failed, OTA::BootFailure::ServiceLoop,
                "service loop failure rolls back at the deadline");
  failed = healthy;
  failed.freeHeap = failed.heapFloor - 1;
  expectFailure(failed, OTA::BootFailure::Heap, "heap floor failure rolls back at the deadline");
  failed = healthy;
  failed.heapFloor = 0;
  expectFailure(failed, OTA::BootFailure::Heap, "missing heap floor rolls back at the deadline");
  failed = healthy;
  failed.largestBlock = failed.largestBlockFloor - 1;
  expectFailure(failed, OTA::BootFailure::Heap,
                "fragmented heap below largest-block floor rolls back at the deadline");
  failed = healthy;
  failed.uptimeSoaked = false;
  const OTA::BootDecision soaking = OTA::evaluateBootHealth(failed);
  check(soaking.action == OTA::BootAction::WaitForHealth,
        "a healthy image is not marked valid before the soak uptime");
  check(soaking.failure == OTA::BootFailure::Soak, "the soak is the named waiting gate");

  return g_Failures == before;
}

bool testRollbackHealthNoOpOutsidePending() {
  std::cout << "test: rollback health does not rewrite settled images\n";
  const int before = g_Failures;

  OTA::BootHealth input;
  for (const OTA::RollbackState state :
       {OTA::RollbackState::Undefined, OTA::RollbackState::Valid, OTA::RollbackState::Invalid,
        OTA::RollbackState::Aborted}) {
    input.rollbackState = state;
    const OTA::BootDecision settled = OTA::evaluateBootHealth(input);
    check(settled.action == OTA::BootAction::NoAction,
          "a settled image is not changed by health validation");
    check(settled.failure == OTA::BootFailure::NotPending,
          "settled image reports that validation is not pending");
  }

  // A mark would rewrite the active otadata entry, which need not be the
  // running slot, so an unreadable or NEW state is reported and left alone.
  struct UnusableCase {
    OTA::RollbackState state;
    OTA::BootFailure failure;
  };
  for (const UnusableCase entry : {
           UnusableCase {OTA::RollbackState::ReadError, OTA::BootFailure::StateRead      },
           UnusableCase {OTA::RollbackState::New,       OTA::BootFailure::UnexpectedState}
  }) {
    input.rollbackState = entry.state;
    for (const bool deadline : {false, true}) {
      input.validationDeadlineReached = deadline;
      const OTA::BootDecision decision = OTA::evaluateBootHealth(input);
      check(decision.action == OTA::BootAction::NoAction,
            "an unusable rollback state never marks the image, even at the deadline");
      check(decision.failure == entry.failure,
            "an unusable rollback state is diagnosed distinctly");
    }
  }

  return g_Failures == before;
}

bool testRollbackHealthTimingContract() {
  std::cout << "test: rollback deadline has an explicit timing contract\n";
  const int before = g_Failures;

  check(!OTA::BootHealth::deadlineReached(0), "a new boot is inside the validation window");
  check(!OTA::BootHealth::deadlineReached(OTA::BootHealth::VALIDATION_WINDOW_MS - 1),
        "the last millisecond is inside the validation window");
  check(OTA::BootHealth::deadlineReached(OTA::BootHealth::VALIDATION_WINDOW_MS),
        "the deadline is reached at the configured window");
  check(OTA::BootHealth::deadlineReached(OTA::BootHealth::VALIDATION_WINDOW_MS + 1),
        "time after the deadline remains expired");
  check(OTA::BootHealth::MIN_UPTIME_MS == 20000 && OTA::BootHealth::VALIDATION_WINDOW_MS == 60000,
        "the soak and the deadline are the documented 20 s and 60 s");
  // The window outlives the watchdog on purpose: the loop that polls the check
  // feeds it, and a watchdog reset of a pending image is a bootloader rollback.
  check(Furble::Watchdog::PM1_TIMEOUT_MS < OTA::BootHealth::VALIDATION_WINDOW_MS,
        "a wedged pending StickS3 boot is reset by the watchdog before the deadline");

  return g_Failures == before;
}

bool testEspIdfAdaptersAndDiagnostics() {
  std::cout << "test: ESP-IDF values and boot diagnostics have exhaustive stable mappings\n";
  const int before = g_Failures;

  struct RollbackCase {
    uint32_t raw;
    OTA::RollbackState expected;
  };
  const RollbackCase rollbackCases[] = {
      {0U,          OTA::RollbackState::New          },
      {1U,          OTA::RollbackState::PendingVerify},
      {2U,          OTA::RollbackState::Valid        },
      {3U,          OTA::RollbackState::Invalid      },
      {4U,          OTA::RollbackState::Aborted      },
      {0xFFFFFFFFU, OTA::RollbackState::Undefined    },
  };
  for (const RollbackCase &entry : rollbackCases) {
    check(OTA::rollbackStateFromIdf(true, entry.raw) == entry.expected,
          "each documented ESP-IDF OTA state is mapped");
  }
  check(OTA::rollbackStateFromIdf(false, 1U) == OTA::RollbackState::ReadError,
        "a failed OTA-state read is never mistaken for pending verification");
  check(OTA::rollbackStateFromIdf(true, 99U) == OTA::RollbackState::ReadError,
        "future OTA states fail closed as a read error");

  struct FailureCase {
    OTA::BootFailure failure;
    const char *name;
  };
  const FailureCase failureCases[] = {
      {OTA::BootFailure::None,            "none"            },
      {OTA::BootFailure::NotPending,      "not-pending"     },
      {OTA::BootFailure::StateRead,       "state-read"      },
      {OTA::BootFailure::UnexpectedState, "unexpected-state"},
      {OTA::BootFailure::Nvs,             "nvs"             },
      {OTA::BootFailure::Platform,        "platform"        },
      {OTA::BootFailure::Ble,             "ble"             },
      {OTA::BootFailure::Control,         "control"         },
      {OTA::BootFailure::ServiceLoop,     "service-loop"    },
      {OTA::BootFailure::Heap,            "heap"            },
      {OTA::BootFailure::Soak,            "soak"            },
  };
  for (const FailureCase &entry : failureCases) {
    check(std::string(OTA::bootFailureName(entry.failure)) == entry.name,
          "every boot failure has a stable diagnostic name");
  }

  return g_Failures == before;
}

OTA::BootHealth healthyProbes() {
  OTA::BootHealth probes;
  probes.nvsReady = true;
  probes.platformReady = true;
  probes.bleReady = true;
  probes.controlReady = true;
  probes.freeHeap = 50000;
  probes.heapFloor = 40000;
  // poll() owns these four, so stale caller values must not leak through.
  probes.rollbackState = OTA::RollbackState::Valid;
  probes.serviceTicks = UINT32_MAX;
  probes.uptimeSoaked = true;
  probes.validationDeadlineReached = true;
  return probes;
}

bool testBootMonitor() {
  std::cout << "test: the boot monitor acts once, only after the health gates\n";
  const int before = g_Failures;

  // The slot read decides what can ever be pending.
  check(OTA::rollbackStateFromSlotRead(OTA::SlotRead::Ok, 1U) == OTA::RollbackState::PendingVerify,
        "an OTA slot read passes the raw state through");
  check(OTA::rollbackStateFromSlotRead(OTA::SlotRead::NotOta, 1U) == OTA::RollbackState::Undefined,
        "a factory image is never pending");
  check(
      OTA::rollbackStateFromSlotRead(OTA::SlotRead::NoRecord, 1U) == OTA::RollbackState::Undefined,
      "a slot without an otadata record is never pending");
  check(OTA::rollbackStateFromSlotRead(OTA::SlotRead::Failed, 1U) == OTA::RollbackState::ReadError,
        "any other read failure stays a read error");

  // Factory, unrecorded and settled images settle at once and are never written.
  for (const OTA::SlotRead read : {OTA::SlotRead::NotOta, OTA::SlotRead::NoRecord}) {
    OTA::BootMonitor monitor(OTA::rollbackStateFromSlotRead(read, 0U));
    const OTA::BootDecision first = monitor.poll(OTA::BootHealth {}, 0);
    check(first.action == OTA::BootAction::NoAction, "a non-OTA boot requests no action");
    check(first.failure == OTA::BootFailure::NotPending, "a non-OTA boot reports not-pending");
    check(monitor.settled(), "a non-OTA boot settles on the first poll");
    check(monitor.poll(OTA::BootHealth {}, OTA::BootHealth::VALIDATION_WINDOW_MS).action
              == OTA::BootAction::NoAction,
          "a non-OTA boot never reaches the deadline action");
  }
  for (const OTA::RollbackState state :
       {OTA::RollbackState::Valid, OTA::RollbackState::Invalid, OTA::RollbackState::Aborted,
        OTA::RollbackState::Undefined}) {
    OTA::BootMonitor monitor(state);
    check(monitor.poll(healthyProbes(), 0).action == OTA::BootAction::NoAction,
          "a settled image is never marked again");
    check(monitor.settled(), "a settled image settles the monitor");
  }

  // A healthy pending image waits for the service loop and the soak, then is
  // marked once.
  {
    OTA::BootMonitor monitor(OTA::RollbackState::PendingVerify);
    for (uint32_t tick = 1; tick < OTA::BootHealth::MIN_SERVICE_TICKS; tick++) {
      monitor.countServiceTick();
      const OTA::BootDecision waiting = monitor.poll(healthyProbes(), tick);
      if (waiting.action != OTA::BootAction::WaitForHealth
          || waiting.failure != OTA::BootFailure::ServiceLoop) {
        check(false, "a pending image is not marked valid before the service loop proves itself");
        break;
      }
    }
    monitor.countServiceTick();
    const OTA::BootDecision soaking = monitor.poll(healthyProbes(), 1000);
    check(soaking.action == OTA::BootAction::WaitForHealth,
          "every gate passing before the soak uptime is not enough");
    check(soaking.failure == OTA::BootFailure::Soak, "the soak is the named waiting gate");
    check(monitor.poll(healthyProbes(), OTA::BootHealth::MIN_UPTIME_MS - 1).action
              == OTA::BootAction::WaitForHealth,
          "the last millisecond of the soak still waits");
    check(!monitor.settled(), "a waiting monitor is not settled");
    const OTA::BootDecision accepted =
        monitor.poll(healthyProbes(), OTA::BootHealth::MIN_UPTIME_MS);
    check(accepted.action == OTA::BootAction::MarkValid,
          "the first poll after the soak with every gate passing marks the image valid");
    check(monitor.settled(), "mark valid settles the monitor");
    monitor.countServiceTick();
    check(monitor.poll(healthyProbes(), OTA::BootHealth::MIN_UPTIME_MS + 1000).action
              == OTA::BootAction::NoAction,
          "mark valid is returned exactly once");
  }

  // The deadline comes from poll(), not from the caller's probe.
  {
    OTA::BootMonitor monitor(OTA::RollbackState::PendingVerify);
    OTA::BootHealth stalled = healthyProbes();
    stalled.controlReady = false;
    for (uint32_t tick = 0; tick < 2 * OTA::BootHealth::MIN_SERVICE_TICKS; tick++) {
      monitor.countServiceTick();
    }
    const OTA::BootDecision waiting =
        monitor.poll(stalled, OTA::BootHealth::VALIDATION_WINDOW_MS - 1);
    check(waiting.action == OTA::BootAction::WaitForHealth,
          "a failing gate waits inside the window");
    check(waiting.failure == OTA::BootFailure::Control, "the waiting gate is named");
    const OTA::BootDecision rollback = monitor.poll(stalled, OTA::BootHealth::VALIDATION_WINDOW_MS);
    check(rollback.action == OTA::BootAction::MarkInvalidRollbackAndReboot,
          "a gate still failing at the deadline rolls back");
    check(rollback.failure == OTA::BootFailure::Control,
          "the rollback carries the failing gate for the log");
    check(monitor.settled(), "a rollback settles the monitor");
    check(monitor.poll(healthyProbes(), OTA::BootHealth::VALIDATION_WINDOW_MS + 1).action
              == OTA::BootAction::NoAction,
          "a rollback is requested exactly once, and a late healthy probe cannot undo it");
  }

  // An unusable slot read settles at once and is never written.
  for (const OTA::RollbackState state : {OTA::RollbackState::ReadError, OTA::RollbackState::New}) {
    OTA::BootMonitor monitor(state);
    check(monitor.poll(healthyProbes(), 0).action == OTA::BootAction::NoAction,
          "an unusable slot read requests no action");
    check(monitor.settled(), "an unusable slot read settles the monitor");
    check(monitor.poll(healthyProbes(), OTA::BootHealth::VALIDATION_WINDOW_MS).action
              == OTA::BootAction::NoAction,
          "an unusable slot read is not rolled back at the deadline");
  }

  // A control task that has not beaten since arm blocks the mark.
  {
    OTA::BootMonitor monitor(OTA::RollbackState::PendingVerify);
    for (uint32_t tick = 0; tick < OTA::BootHealth::MIN_SERVICE_TICKS; tick++) {
      monitor.countServiceTick();
    }
    OTA::BootHealth stalled = healthyProbes();
    stalled.controlReady = false;
    check(
        monitor.poll(stalled, OTA::BootHealth::MIN_UPTIME_MS).failure == OTA::BootFailure::Control,
        "a stalled control task is the named failing gate");
    check(monitor.poll(healthyProbes(), OTA::BootHealth::MIN_UPTIME_MS + 250).action
              == OTA::BootAction::MarkValid,
          "the image is marked once the control task beats");
  }

  // Freshness is an age, not a latch: a beat that arrived and then stopped
  // does not keep the gate open for the rest of the validation window.
  {
    const uint32_t maxAge = OTA::BootHealth::CONTROL_PROGRESS_MAX_AGE_MS;
    check(OTA::BootHealth::controlProgressRecent(10000, 10000),
          "a beat at the decision time is recent");
    check(OTA::BootHealth::controlProgressRecent(maxAge, 0),
          "a beat exactly the maximum age is still recent");
    check(!OTA::BootHealth::controlProgressRecent(maxAge + 1, 0),
          "a beat past the maximum age is stale");
    check(!OTA::BootHealth::controlProgressRecent(OTA::BootHealth::MIN_UPTIME_MS, 0),
          "a beat from arm time cannot pass the soak decision on its own");
    check(OTA::BootHealth::controlProgressRecent(16, 0xFFFFFF00U),
          "the age comparison wraps across the 32-bit millisecond clock");

    OTA::BootMonitor monitor(OTA::RollbackState::PendingVerify);
    for (uint32_t tick = 0; tick < OTA::BootHealth::MIN_SERVICE_TICKS; tick++) {
      monitor.countServiceTick();
    }
    OTA::BootHealth wedged = healthyProbes();
    wedged.controlReady = false;
    const OTA::BootDecision waiting = monitor.poll(wedged, OTA::BootHealth::MIN_UPTIME_MS);
    check(waiting.action == OTA::BootAction::WaitForHealth,
          "a control task wedged after an earlier beat waits inside the window");
    check(waiting.failure == OTA::BootFailure::Control,
          "the wedged control task is the named failing gate");
    const OTA::BootDecision rollback = monitor.poll(wedged, OTA::BootHealth::VALIDATION_WINDOW_MS);
    check(rollback.action == OTA::BootAction::MarkInvalidRollbackAndReboot,
          "a control task still wedged at the deadline rolls the image back");
    check(rollback.failure == OTA::BootFailure::Control, "the rollback names the control gate");
  }

  return g_Failures == before;
}

}  // namespace

int main() {
  testCleanSuccessAndBusyRejection();
  testMidDownloadFailure();
  testVerificationFailure();
  testProgressIsMonotonic();
  testResumeFromCheckpoint();
  testAbortPreservesCheckpoint();
  testInvalidRequestsNeverReachTransport();
  testCheckAndResumeFailuresAbort();
  testDownloadInvariants();
  testUnknownSizeAndApplyFailure();
  testRollbackHealthContract();
  testRollbackHealthNoOpOutsidePending();
  testRollbackHealthTimingContract();
  testEspIdfAdaptersAndDiagnostics();
  testBootMonitor();

  if (g_Failures != 0) {
    std::cout << "ota state machine harness: FAIL (" << g_Failures << " checks)\n";
    return 1;
  }
  std::cout << "ota state machine harness: PASS\n";
  return 0;
}
