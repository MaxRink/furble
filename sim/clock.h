#ifndef FURBLE_SIM_CLOCK_H
#define FURBLE_SIM_CLOCK_H

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>

#include "FurbleTime.h"

namespace Furble::Sim {

using ClockAdvanceHook = void (*)(void);
using SchedulerCallback = void (*)(void *);

uint32_t clockMillis(void);
uint64_t clockMicros(void);
/** Set virtual time without quantizing sub-millisecond timer deadlines. */
void setClockMicros(uint64_t microseconds);
void setClockMillis(uint32_t milliseconds);
/** Advance virtual time without quantizing sub-millisecond timer deadlines. */
void advanceClockMicros(uint64_t microseconds);
void advanceClock(uint32_t milliseconds);

/** Install the scheduler wake hook used to release due virtual waiters. */
void setClockAdvanceHook(ClockAdvanceHook hook);

/** Run a timer callback through the simulator's serialized scheduler gate. */
void runSchedulerTimerCallback(SchedulerCallback callback, void *argument);

/** Update timer-service readiness while schedulerMutex is already held. */
void schedulerTimerDueChanged(bool due);

/**
 * Return the lock and wakeup primitive shared by virtual-time waiters.
 * Callers must hold schedulerMutex while inspecting their own wait state.
 */
std::mutex &schedulerMutex(void);
std::condition_variable &schedulerCondition(void);

/**
 * A mutex whose contended waits are visible to the simulator scheduler.
 *
 * Ownership and waiter selection are serialized with the scheduler. Unlock
 * reserves ownership for one waiter before publishing it as runnable, so a
 * newly arriving thread cannot barge in and the UI cannot mistake the native
 * wake gap for quiescence. Firmware uses std::mutex instead of this type.
 */
struct SchedulerMutexWaiter;

/** Cooperative unwind for a non-scheduler thread cancelled while locking. */
struct SchedulerStopped: std::exception {
  const char *what() const noexcept override { return "scheduler stopped"; }
};

class SchedulerMutex {
 public:
  SchedulerMutex() = default;
  SchedulerMutex(const SchedulerMutex &) = delete;
  SchedulerMutex(SchedulerMutex &&) = delete;
  SchedulerMutex &operator=(const SchedulerMutex &) = delete;
  SchedulerMutex &operator=(SchedulerMutex &&) = delete;

  void lock(void);
  bool try_lock(void);
  void unlock(void);

 private:
  void unlinkWaiterLocked(SchedulerMutexWaiter *waiter);
  void releaseLocked(void);

  bool m_Locked = false;
  SchedulerMutexWaiter *m_Waiters = nullptr;
};

struct SchedulerConditionWaiter;

/**
 * A condition variable whose waits are visible to the simulator scheduler.
 *
 * A task waiting here stops being runnable, so the task that will notify it
 * gets the turn. A plain std::condition_variable leaves the waiter runnable
 * and holding the turn, and only the stall breaker could free it (issue 289).
 * The wait releases the caller's lock only after it is registered, so a
 * notify made under that lock cannot be lost. A notify releases waiters but
 * does not preempt the notifier: it still holds the caller's lock, which a
 * woken higher-priority waiter must take next, and the simulator has no
 * priority inheritance. The waiter runs at the notifier's next scheduler
 * boundary. Firmware uses std::condition_variable instead of this type.
 */
class SchedulerConditionVariable {
 public:
  SchedulerConditionVariable() = default;
  SchedulerConditionVariable(const SchedulerConditionVariable &) = delete;
  SchedulerConditionVariable &operator=(const SchedulerConditionVariable &) = delete;

  template <typename Predicate>
  void wait(std::unique_lock<std::mutex> &lock, Predicate ready) {
    while (!ready()) {
      wait(lock);
    }
  }
  template <typename Rep, typename Period, typename Predicate>
  bool wait_for(std::unique_lock<std::mutex> &lock,
                const std::chrono::duration<Rep, Period> &rel_time,
                Predicate ready);
  void wait(std::unique_lock<std::mutex> &lock);
  void notify_one(void);
  void notify_all(void);

 private:
  bool waitTimed(std::unique_lock<std::mutex> &lock, uint32_t deadline, uint32_t timeout_ms);
  void notifyLocked(bool all);

  SchedulerConditionWaiter *m_Waiters = nullptr;
};

/** Return true after simulator teardown has begun. */
bool schedulerStopping(void);

/** Request teardown and wake every virtual-time waiter. */
void schedulerStop(void);

/** Clear the teardown flag for an isolated simulator/test run. */
void schedulerReset(void);

/** Return the elapsed milliseconds across the uint32_t clock wrap. */
constexpr uint32_t clockElapsed(uint32_t now, uint32_t since) {
  return Furble::Time::elapsed(now, since);
}

/** Return true when a clock deadline has been reached, including equality. */
constexpr bool clockDeadlineReached(uint32_t now, uint32_t deadline) {
  return Furble::Time::deadlineReached(now, deadline);
}

template <typename Rep, typename Period, typename Predicate>
bool SchedulerConditionVariable::wait_for(std::unique_lock<std::mutex> &lock,
                                          const std::chrono::duration<Rep, Period> &rel_time,
                                          Predicate ready) {
  auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(rel_time);
  if (millis < rel_time) {
    millis += std::chrono::milliseconds(1);
  }
  const long long count = millis.count();
  const uint32_t timeout =
      count <= 0 ? 0
                 : (count > static_cast<long long>(UINT32_MAX) ? UINT32_MAX
                                                               : static_cast<uint32_t>(count));
  if (ready()) {
    return true;
  }
  if (timeout == 0) {
    return false;
  }
  const uint32_t deadline = Furble::Sim::clockMillis() + timeout;
  while (!ready()) {
    if (!waitTimed(lock, deadline, timeout)) {
      return ready();
    }
    if (Furble::Sim::clockDeadlineReached(Furble::Sim::clockMillis(), deadline)) {
      return ready();
    }
  }
  return true;
}

}  // namespace Furble::Sim

#endif
