#include "FurbleOTA.h"

#include <cstring>

#if defined(ESP_PLATFORM)
#include <esp_flash_partitions.h>

static_assert(ESP_OTA_IMG_NEW == 0U && ESP_OTA_IMG_PENDING_VERIFY == 1U && ESP_OTA_IMG_VALID == 2U
                  && ESP_OTA_IMG_INVALID == 3U && ESP_OTA_IMG_ABORTED == 4U
                  && ESP_OTA_IMG_UNDEFINED == 0xFFFFFFFFU,
              "Update rollbackStateFromIdf() for the selected ESP-IDF");
#endif

namespace Furble {
namespace OTA {

namespace {

uint8_t percentage(size_t bytesDownloaded, size_t totalBytes) {
  if (totalBytes == 0) {
    return 0;
  }

  // Keep the multiplication bounded even if a future transport reports a
  // very large image size.
  const size_t whole = bytesDownloaded / totalBytes;
  const size_t remainder = bytesDownloaded % totalBytes;
  const size_t value = (whole * 100) + ((remainder * 100) / totalBytes);
  return static_cast<uint8_t>(value > 100 ? 100 : value);
}

}  // namespace

Engine::Engine(Transport &transport) : m_Transport(transport) {}

RollbackState rollbackStateFromIdf(bool readSucceeded, uint32_t stateValue) {
  if (!readSucceeded) {
    return RollbackState::ReadError;
  }
  switch (stateValue) {
    case 0U:
      return RollbackState::New;
    case 1U:
      return RollbackState::PendingVerify;
    case 2U:
      return RollbackState::Valid;
    case 3U:
      return RollbackState::Invalid;
    case 4U:
      return RollbackState::Aborted;
    case UINT32_MAX:
      return RollbackState::Undefined;
    default:
      return RollbackState::ReadError;
  }
}

RollbackState rollbackStateFromSlotRead(SlotRead read, uint32_t stateValue) {
  switch (read) {
    case SlotRead::Ok:
      return rollbackStateFromIdf(true, stateValue);
    case SlotRead::NotOta:
    case SlotRead::NoRecord:
      return RollbackState::Undefined;
    case SlotRead::Failed:
      break;
  }
  return RollbackState::ReadError;
}

void BootMonitor::countServiceTick(void) {
  if (!m_Settled && (m_ServiceTicks < UINT32_MAX)) {
    m_ServiceTicks++;
  }
}

BootDecision BootMonitor::poll(BootHealth probes, uint32_t elapsedMs) {
  if (m_Settled) {
    return {BootAction::NoAction, BootFailure::None};
  }
  probes.rollbackState = m_State;
  probes.serviceTicks = m_ServiceTicks;
  probes.uptimeSoaked = (elapsedMs >= BootHealth::MIN_UPTIME_MS);
  probes.validationDeadlineReached = BootHealth::deadlineReached(elapsedMs);
  const BootDecision decision = evaluateBootHealth(probes);
  m_Settled = (decision.action != BootAction::WaitForHealth);
  return decision;
}

BootDecision evaluateBootHealth(const BootHealth &health) {
  switch (health.rollbackState) {
    // Neither state proves the running slot is the pending one, and
    // esp_ota_mark_app_invalid_rollback() rewrites the active otadata entry,
    // which could be a VALID record of the other slot (esp_ota_ops.c
    // esp_ota_current_ota_is_workable()). Report the state and write nothing.
    case RollbackState::ReadError:
      return {BootAction::NoAction, BootFailure::StateRead};
    case RollbackState::New:
      return {BootAction::NoAction, BootFailure::UnexpectedState};
    case RollbackState::Undefined:
    case RollbackState::Valid:
    case RollbackState::Invalid:
    case RollbackState::Aborted:
      return {BootAction::NoAction, BootFailure::NotPending};
    case RollbackState::PendingVerify:
      break;
  }

  BootFailure failure = BootFailure::None;
  if (!health.nvsReady) {
    failure = BootFailure::Nvs;
  } else if (!health.platformReady) {
    failure = BootFailure::Platform;
  } else if (!health.bleReady) {
    failure = BootFailure::Ble;
  } else if (!health.controlReady) {
    failure = BootFailure::Control;
  } else if (health.serviceTicks < BootHealth::MIN_SERVICE_TICKS) {
    failure = BootFailure::ServiceLoop;
  } else if ((health.heapFloor == 0) || (health.freeHeap < health.heapFloor)
             || ((health.largestBlockFloor != 0)
                 && (health.largestBlock < health.largestBlockFloor))) {
    failure = BootFailure::Heap;
  } else if (!health.uptimeSoaked) {
    // The reset reason is deliberately not a gate: a pending image boots once,
    // so esp_reset_reason() describes how the previous image shut down.
    failure = BootFailure::Soak;
  }

  if (failure == BootFailure::None) {
    return {BootAction::MarkValid, BootFailure::None};
  }
  if (!health.validationDeadlineReached) {
    return {BootAction::WaitForHealth, failure};
  }
  return {BootAction::MarkInvalidRollbackAndReboot, failure};
}

const char *bootFailureName(BootFailure failure) {
  switch (failure) {
    case BootFailure::None:
      return "none";
    case BootFailure::NotPending:
      return "not-pending";
    case BootFailure::StateRead:
      return "state-read";
    case BootFailure::UnexpectedState:
      return "unexpected-state";
    case BootFailure::Nvs:
      return "nvs";
    case BootFailure::Platform:
      return "platform";
    case BootFailure::Ble:
      return "ble";
    case BootFailure::Control:
      return "control";
    case BootFailure::ServiceLoop:
      return "service-loop";
    case BootFailure::Heap:
      return "heap";
    case BootFailure::Soak:
      return "soak";
  }
  return "unknown";
}

bool Engine::begin(const char *url, size_t resumeOffset) {
  if (busy()) {
    m_LastError = Error::Busy;
    return false;
  }

  if ((url == nullptr) || (url[0] == '\0')) {
    m_Snapshot = {};
    m_Snapshot.state = State::Error;
    m_Snapshot.error = Error::InvalidRequest;
    m_LastError = Error::InvalidRequest;
    return false;
  }

  const size_t length = std::strlen(url);
  if (length >= MAX_URL_LENGTH) {
    m_Snapshot = {};
    m_Snapshot.state = State::Error;
    m_Snapshot.error = Error::InvalidRequest;
    m_LastError = Error::InvalidRequest;
    return false;
  }

  std::memcpy(m_Url, url, length + 1);
  m_Snapshot = {};
  m_Snapshot.state = State::Checking;
  m_Snapshot.resumeOffset = resumeOffset;
  m_Snapshot.bytesDownloaded = resumeOffset;
  m_LastError = Error::None;
  return true;
}

bool Engine::step() {
  switch (m_Snapshot.state) {
    case State::Checking:
    {
      size_t totalBytes = 0;
      if (!m_Transport.check(m_Url, m_Snapshot.resumeOffset, totalBytes)) {
        return fail(Error::CheckFailed);
      }

      if ((totalBytes != 0) && (m_Snapshot.resumeOffset > totalBytes)) {
        return fail(Error::InvalidResume);
      }

      m_Snapshot.totalBytes = totalBytes;
      updateProgress(m_Snapshot.resumeOffset, totalBytes);
      if ((totalBytes != 0) && (m_Snapshot.resumeOffset == totalBytes)) {
        m_Snapshot.progress = 100;
        m_Snapshot.state = State::Verifying;
      } else {
        m_Snapshot.state = State::Downloading;
      }
      return true;
    }

    case State::Downloading:
    {
      const DownloadProgress progress = m_Transport.download();
      size_t totalBytes = m_Snapshot.totalBytes;
      if (progress.totalBytes != 0) {
        if ((totalBytes != 0) && (progress.totalBytes != totalBytes)) {
          return fail(Error::DownloadFailed);
        }
        totalBytes = progress.totalBytes;
      }

      const size_t bytesDownloaded = progress.bytesDownloaded < m_Snapshot.bytesDownloaded
                                         ? m_Snapshot.bytesDownloaded
                                         : progress.bytesDownloaded;
      if ((progress.result != DownloadResult::Failed)
          && (progress.bytesDownloaded < m_Snapshot.bytesDownloaded)) {
        return fail(Error::DownloadFailed);
      }
      if ((totalBytes != 0) && (bytesDownloaded > totalBytes)) {
        return fail(Error::DownloadFailed);
      }

      updateProgress(bytesDownloaded, totalBytes);
      if (progress.result == DownloadResult::Failed) {
        return fail(Error::DownloadFailed);
      }

      if (progress.result == DownloadResult::Complete) {
        if ((totalBytes != 0) && (bytesDownloaded != totalBytes)) {
          return fail(Error::DownloadFailed);
        }
        m_Snapshot.progress = 100;
        m_Snapshot.state = State::Verifying;
      }
      return true;
    }

    case State::Verifying:
      if (!m_Transport.verify()) {
        return fail(Error::VerificationFailed);
      }
      m_Snapshot.state = State::Applying;
      return true;

    case State::Applying:
      if (!m_Transport.apply()) {
        return fail(Error::ApplyFailed);
      }
      m_Snapshot.progress = 100;
      m_Snapshot.state = State::Done;
      m_LastError = Error::None;
      return true;

    case State::Idle:
    case State::Done:
    case State::Error:
      return false;
  }

  return false;
}

void Engine::abort() {
  if (!busy()) {
    return;
  }

  m_Transport.abort();
  m_Snapshot.state = State::Error;
  m_Snapshot.error = Error::Aborted;
  m_LastError = Error::Aborted;
}

bool Engine::busy() const {
  return (m_Snapshot.state == State::Checking) || (m_Snapshot.state == State::Downloading)
         || (m_Snapshot.state == State::Verifying) || (m_Snapshot.state == State::Applying);
}

const Snapshot &Engine::snapshot() const {
  return m_Snapshot;
}

Error Engine::lastError() const {
  return m_LastError;
}

bool Engine::fail(Error error) {
  m_Transport.abort();
  m_Snapshot.state = State::Error;
  m_Snapshot.error = error;
  m_LastError = error;
  return false;
}

void Engine::updateProgress(size_t bytesDownloaded, size_t totalBytes) {
  m_Snapshot.bytesDownloaded = bytesDownloaded;
  if (totalBytes != 0) {
    m_Snapshot.totalBytes = totalBytes;
    const uint8_t next = percentage(bytesDownloaded, totalBytes);
    if (next > m_Snapshot.progress) {
      m_Snapshot.progress = next;
    }
  }
}

const char *stateName(State state) {
  switch (state) {
    case State::Idle:
      return "idle";
    case State::Checking:
      return "checking";
    case State::Downloading:
      return "downloading";
    case State::Verifying:
      return "verifying";
    case State::Applying:
      return "applying";
    case State::Done:
      return "done";
    case State::Error:
      return "error";
  }
  return "unknown";
}

const char *errorName(Error error) {
  switch (error) {
    case Error::None:
      return "none";
    case Error::Busy:
      return "busy";
    case Error::InvalidRequest:
      return "invalid_request";
    case Error::InvalidResume:
      return "invalid_resume";
    case Error::CheckFailed:
      return "check_failed";
    case Error::DownloadFailed:
      return "download_failed";
    case Error::VerificationFailed:
      return "verification_failed";
    case Error::ApplyFailed:
      return "apply_failed";
    case Error::Aborted:
      return "aborted";
  }
  return "unknown";
}

}  // namespace OTA
}  // namespace Furble
