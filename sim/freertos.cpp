#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>

#include "clock.h"
#include "driver.h"
#include "heap_count.h"
#include "heap_model.h"
#include "power_profiler.h"
#include "watchdog.h"

struct FurbleSimQueue {
  FurbleSimQueue(size_t length, size_t itemSize) : capacity {length}, item_size {itemSize} {}

  const size_t capacity;
  const size_t item_size;
  std::deque<std::vector<uint8_t>> items;
  bool deleted = false;
  size_t active_users = 0;
  FurbleSimQueueResetCallback reset_callback = nullptr;
};

namespace {

struct SimTaskExit: std::exception {};

enum class SimTaskLifecycle : uint8_t {
  running,
  stop_requested,
  finished,
  joining,
  joined,
};

enum class SimWaitKind : uint8_t {
  none,
  delay,
  queue_send,
  queue_receive,
  notification,
  mutex,
  condition,
};

enum class SimWaitResult : uint8_t {
  none,
  ready,
  timeout,
  cancelled,
};

struct SimTask {
  std::thread worker;
  std::atomic<bool> stopping {false};
  UBaseType_t priority = 0;
  uint64_t creation_order = 0;
  uint64_t ready_order = 0;
  uint64_t wait_order = 0;
  SimTaskLifecycle lifecycle = SimTaskLifecycle::running;
  bool blocked = false;
  bool runnable = false;
  // Parked outside the scheduler only for uninstrumented host waits.
  // Camera::m_Mutex uses SchedulerMutex in FURBLE_SIM, so its contended wait
  // reports a scheduler boundary. A task that still stalls the turn past the
  // fallback bound is parked so the rest of the system keeps running; it
  // un-parks at its next scheduler boundary.
  bool parked = false;
  SimWaitKind wait_kind = SimWaitKind::none;
  SimWaitResult wait_result = SimWaitResult::none;
  FurbleSimQueue *wait_queue = nullptr;
  uint32_t wait_deadline = 0;
  bool wait_has_deadline = false;
  bool failed = false;
  std::exception_ptr failure;
  // Callers waiting for the worker to finish and the single join claimant.
  size_t join_waiters = 0;
  bool join_claimed = false;
  uint32_t notification_count = 0;
  // Modelled internal-heap charge for this task's stack and TCB. Released
  // exactly once when the task finishes.
  std::string name;
  uint32_t stack_bytes = 0;
  size_t heap_bytes = 0;
  bool heap_charged = false;
  bool heap_external = false;
  bool heap_counted = false;
};

class QueueUse {
 public:
  explicit QueueUse(FurbleSimQueue *queue) : queue_ {queue} { queue_->active_users++; }
  ~QueueUse() {
    queue_->active_users--;
    Furble::Sim::schedulerCondition().notify_all();
  }

  QueueUse(const QueueUse &) = delete;
  QueueUse &operator=(const QueueUse &) = delete;

 private:
  FurbleSimQueue *queue_;
};

// Keep joined records in the registry so a TaskHandle_t remains an observable,
// inert record after reset. They are reclaimed with the process, not while a
// caller may still retain a simulator handle.
std::vector<std::shared_ptr<SimTask>> tasks;
uint64_t nextTaskOrder = 0;
uint64_t nextReadyOrder = 0;
SimTask *runningTask = nullptr;
SimTask timerServiceTask;
bool timerServiceExecuting = false;
// Fallback deadlock breaker, not a time slice. Camera::m_Mutex uses
// SchedulerMutex in FURBLE_SIM, so a contended camera wait is visible to the
// scheduler. Other plain host mutexes can still leave a task holding the turn
// until another task frees it. FreeRTOS would have yielded there.
//
// Two conditions must both hold before the turn is taken away, so a merely
// slow host can never trigger it:
//
//   1. schedulerProgress has not moved for the whole bound. Every dispatch,
//      block, release and boundary entry bumps it, so an unchanged counter
//      means nothing in the scheduler moved at all, not just that this waiter
//      was unlucky.
//   2. the bound itself has elapsed. It is deliberately far above any
//      legitimate handoff, which is microseconds even on a loaded runner.
constexpr std::chrono::milliseconds SCHEDULER_STALL_BOUND {2000};
std::atomic<uint64_t> schedulerProgress {0};
thread_local SimTask *currentTask = nullptr;
thread_local const char *simTaskName = "ui";

void releaseTaskLocked(SimTask &task, SimWaitResult result);
void reportTasksLocked(std::string &out);

// Scheduler trace, a diagnostic for issue 289. With FURBLE_SIM_SCHED_TRACE set
// to anything but 0, the scheduler prints the task table and a native
// backtrace of a task each time it stops waiting for that task: the stall
// breaker parks the turn holder, or a UI handoff runs out its host bound while
// a task still holds or wants the turn. Either one lets the virtual clock move
// while the task makes no progress, so the backtrace names a wait the
// scheduler cannot see, or shows that the host has not woken the task yet.
// Off by default and read once. The snapshot is taken under the scheduler lock
// and printed after it is released, so the dump never holds that lock; the
// trace still costs host time while it prints, so it is not timing-neutral.
bool schedTraceEnabled(void) {
  static const bool enabled = []() {
    const char *value = std::getenv("FURBLE_SIM_SCHED_TRACE");
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

struct TurnLossTrace {
  bool active = false;
  std::string text;
  std::string name;
  bool hasThread = false;
  pthread_t thread {};
};

TurnLossTrace snapshotTurnLossLocked(const char *event, SimTask &task) {
  TurnLossTrace trace;
  if (!schedTraceEnabled()) {
    return trace;
  }
  // Diagnostic host memory, never part of the modelled device heap.
  const Furble::Sim::HostAllocScope scope;
  trace.active = true;
  trace.name = task.name;
  trace.text = "SIM SCHED TRACE: " + std::string(event) + " task=" + task.name
               + " clock_ms=" + std::to_string(Furble::Sim::clockMillis()) + '\n';
  reportTasksLocked(trace.text);
  if (task.worker.joinable()) {
    trace.hasThread = true;
    trace.thread = task.worker.native_handle();
  }
  return trace;
}

// Call without the scheduler lock. The thread dump waits up to its ack bound.
void emitTurnLoss(const TurnLossTrace &trace) {
  if (!trace.active) {
    return;
  }
  const Furble::Sim::HostAllocScope scope;
  std::fflush(stdout);
  std::fputs(trace.text.c_str(), stderr);
  if (trace.hasThread) {
    Furble::Sim::watchdogDumpThread(trace.thread, trace.name.c_str());
  }
  std::fflush(stderr);
}

bool taskStopping(void) {
  return currentTask != nullptr && currentTask->stopping.load();
}

std::shared_ptr<SimTask> findTaskLocked(SimTask *task) {
  if (task == nullptr) {
    return nullptr;
  }
  for (const auto &record : tasks) {
    if (record.get() == task) {
      return record;
    }
  }
  return nullptr;
}

void requestTaskStopLocked(const std::shared_ptr<SimTask> &task) {
  task->stopping.store(true);
  if (task->blocked) {
    releaseTaskLocked(*task, SimWaitResult::cancelled);
  }
  task->runnable = false;
  if (runningTask == task.get()) {
    runningTask = nullptr;
  }
  if (task->lifecycle == SimTaskLifecycle::running) {
    task->lifecycle = SimTaskLifecycle::stop_requested;
  }
}

void exitStoppedTask(void) {
  if (currentTask != nullptr
      && (currentTask->stopping.load() || Furble::Sim::schedulerStopping())) {
    throw SimTaskExit {};
  }
}

bool taskReadyForDispatch(const SimTask &task) {
  return task.runnable && !task.blocked && !task.parked && !task.stopping.load()
         && !Furble::Sim::schedulerStopping() && task.lifecycle == SimTaskLifecycle::running;
}

SimTask *nextRunnableTaskLocked(void) {
  SimTask *next = nullptr;
  const auto consider = [&next](SimTask *candidate) {
    if (!taskReadyForDispatch(*candidate)) {
      return;
    }
    if (next == nullptr || candidate->priority > next->priority
        || (candidate->priority == next->priority && candidate->ready_order < next->ready_order)) {
      next = candidate;
    }
  };
  for (const auto &candidate : tasks) {
    consider(candidate.get());
  }
  consider(&timerServiceTask);
  return next;
}

void dispatchNextLocked(void) {
  if (runningTask != nullptr) {
    return;
  }
  SimTask *next = nextRunnableTaskLocked();
  if (next != nullptr) {
    schedulerProgress++;
  }
  runningTask = next;
}

// Host ceiling on one UI-thread handoff. This is load bearing, not a safety
// net, so do not lower it casually.
//
// Most handoffs end in microseconds: the tasks released by the clock advance
// take their turns and block again, which clears `runnable` and satisfies the
// wait. The remaining case is an uninstrumented plain host mutex. A task
// blocked on it is still `runnable`, because `runnable` is only cleared by an
// explicit scheduler boundary, so the wait cannot observe it finishing and
// runs the full ceiling. SchedulerMutex avoids that path for instrumented
// locks.
//
// The ceiling remains a fallback for uninstrumented host-mutex holders.
// Lowering it can re-starve a holder; raising it only costs runtime. An
// instrumented SchedulerMutex wait ends on a real scheduler event. Remaining
// plain host locks should be migrated to that adapter instead of tuning this
// timeout.
constexpr std::chrono::milliseconds UI_HANDOFF_BOUND {250};

void waitForTurnLocked(std::unique_lock<std::mutex> &lock) {
  if (currentTask == nullptr) {
    return;
  }
  // Reaching a scheduler boundary un-parks this task and is progress.
  currentTask->parked = false;
  schedulerProgress++;
  dispatchNextLocked();

  const auto ready = []() {
    if (Furble::Sim::schedulerStopping() || taskStopping()) {
      return true;
    }
    dispatchNextLocked();
    return runningTask == currentTask;
  };

  while (!ready()) {
    const uint64_t progress = schedulerProgress.load();
    if (Furble::Sim::schedulerCondition().wait_for(lock, SCHEDULER_STALL_BOUND, ready)) {
      return;
    }
    if (schedulerProgress.load() != progress) {
      // The scheduler moved while we waited, so this is a slow host, not a
      // deadlock. Keep waiting for our turn and leave the order alone.
      continue;
    }
    // Nothing in the scheduler moved for the whole bound and the turn holder
    // still has not reached a boundary. It is blocked on something the
    // scheduler cannot see and only another task can free it, so hand the turn
    // on rather than hanging the process.
    if (runningTask != nullptr && runningTask != currentTask) {
      const TurnLossTrace trace = snapshotTurnLossLocked("stall breaker parked", *runningTask);
      runningTask->parked = true;
      runningTask = nullptr;
      schedulerProgress++;
      dispatchNextLocked();
      Furble::Sim::schedulerCondition().notify_all();
      if (trace.active) {
        lock.unlock();
        emitTurnLoss(trace);
        lock.lock();
      }
    }
  }
}

void preemptForHigherPriorityLocked(std::unique_lock<std::mutex> &lock) {
  if (currentTask == nullptr || runningTask != currentTask) {
    return;
  }
  SimTask *next = nextRunnableTaskLocked();
  if (next == nullptr || next == currentTask || next->priority <= currentTask->priority) {
    return;
  }
  currentTask->ready_order = nextReadyOrder++;
  runningTask = nullptr;
  dispatchNextLocked();
  Furble::Sim::schedulerCondition().notify_all();
  waitForTurnLocked(lock);
}

void setTaskBlockedLocked(bool blocked) {
  if (currentTask != nullptr) {
    currentTask->parked = false;
    schedulerProgress++;
    if (blocked) {
      currentTask->blocked = true;
      currentTask->runnable = false;
      if (runningTask == currentTask) {
        runningTask = nullptr;
      }
      currentTask->wait_order = nextReadyOrder++;
      dispatchNextLocked();
    } else if (currentTask->blocked) {
      currentTask->blocked = false;
      currentTask->runnable = true;
      currentTask->ready_order = currentTask->wait_order;
      currentTask->wait_kind = SimWaitKind::none;
      currentTask->wait_result = SimWaitResult::none;
      currentTask->wait_queue = nullptr;
      currentTask->wait_has_deadline = false;
      dispatchNextLocked();
    }
    Furble::Sim::schedulerCondition().notify_all();
  }
}

void setTaskWaitLocked(SimWaitKind kind,
                       FurbleSimQueue *queue,
                       bool hasDeadline,
                       uint32_t deadline) {
  if (currentTask == nullptr) {
    return;
  }
  currentTask->wait_kind = kind;
  currentTask->wait_result = SimWaitResult::none;
  currentTask->wait_queue = queue;
  currentTask->wait_has_deadline = hasDeadline;
  currentTask->wait_deadline = deadline;
}

void releaseTaskLocked(SimTask &task, SimWaitResult result) {
  schedulerProgress++;
  task.blocked = false;
  task.runnable = true;
  task.ready_order = task.wait_order;
  task.wait_kind = SimWaitKind::none;
  task.wait_result = result;
  task.wait_queue = nullptr;
  task.wait_has_deadline = false;
}

void releaseDueWaitersLocked(void) {
  const uint32_t now = Furble::Sim::clockMillis();
  for (const auto &task : tasks) {
    if (task->blocked && task->wait_has_deadline
        && Furble::Sim::clockDeadlineReached(now, task->wait_deadline)) {
      releaseTaskLocked(*task, SimWaitResult::timeout);
    }
  }
  Furble::Sim::schedulerCondition().notify_all();
}

void releaseQueueWaiterLocked(FurbleSimQueue *queue, SimWaitKind kind) {
  SimTask *selected = nullptr;
  for (const auto &task : tasks) {
    if (!task->blocked || task->wait_queue != queue || task->wait_kind != kind) {
      continue;
    }
    if (selected == nullptr || task->priority > selected->priority
        || (task->priority == selected->priority && task->wait_order < selected->wait_order)) {
      selected = task.get();
    }
  }
  if (selected != nullptr) {
    releaseTaskLocked(*selected, SimWaitResult::ready);
    Furble::Sim::schedulerCondition().notify_all();
  }
}

void releaseNotificationWaiterLocked(SimTask &task) {
  if (task.blocked && task.wait_kind == SimWaitKind::notification) {
    releaseTaskLocked(task, SimWaitResult::ready);
    Furble::Sim::schedulerCondition().notify_all();
  }
}

void releaseAllQueueWaitersLocked(FurbleSimQueue *queue) {
  for (const auto &task : tasks) {
    if (task->blocked && task->wait_queue == queue) {
      releaseTaskLocked(*task, SimWaitResult::cancelled);
    }
  }
  dispatchNextLocked();
  Furble::Sim::schedulerCondition().notify_all();
}

void schedulerClockAdvanced(void) {
  // clock.cpp invokes this while holding schedulerMutex. Releasing every due
  // waiter as one batch makes a same-tick deadline an ordered scheduler event,
  // rather than whichever host thread wins the condition-variable wake race.
  releaseDueWaitersLocked();
  Furble::Sim::schedulerTimerDueChanged(furbleSimNextDueTimerLocked() != nullptr);
}

bool waitUntilLocked(std::unique_lock<std::mutex> &lock,
                     TickType_t ticks,
                     const std::function<bool()> &ready,
                     FurbleSimQueue *queue = nullptr,
                     SimWaitKind waitKind = SimWaitKind::none) {
  if (ready() || ticks == 0) {
    return ready();
  }
  if (ticks == portMAX_DELAY) {
    setTaskWaitLocked(waitKind, queue, false, 0);
    setTaskBlockedLocked(true);
    const bool schedulerWait = currentTask != nullptr && waitKind != SimWaitKind::none;
    Furble::Sim::schedulerCondition().wait(lock, [&ready, schedulerWait]() {
      return Furble::Sim::schedulerStopping() || taskStopping()
             || (schedulerWait ? currentTask->wait_result != SimWaitResult::none : ready());
    });
    SimWaitResult result = SimWaitResult::cancelled;
    if (currentTask == nullptr) {
      result = ready() ? SimWaitResult::ready : SimWaitResult::cancelled;
    } else {
      result = currentTask->wait_result;
      if (result == SimWaitResult::none) {
        result = SimWaitResult::cancelled;
      }
    }
    setTaskBlockedLocked(false);
    waitForTurnLocked(lock);
    if (currentTask != nullptr) {
      currentTask->wait_result = SimWaitResult::none;
    }
    return result == SimWaitResult::ready;
  }

  const uint32_t deadline = Furble::Sim::clockMillis() + ticks;
  setTaskWaitLocked(waitKind, queue, true, deadline);
  setTaskBlockedLocked(true);
  const bool schedulerWait = currentTask != nullptr && waitKind != SimWaitKind::none;
  Furble::Sim::schedulerCondition().wait(lock, [&ready, deadline, schedulerWait]() {
    return Furble::Sim::schedulerStopping() || taskStopping()
           || (schedulerWait
                   ? currentTask->wait_result != SimWaitResult::none
                   : Furble::Sim::clockDeadlineReached(Furble::Sim::clockMillis(), deadline)
                         || ready());
  });
  SimWaitResult result = SimWaitResult::timeout;
  if (currentTask == nullptr) {
    result = ready() ? SimWaitResult::ready : SimWaitResult::timeout;
  } else {
    result = currentTask->wait_result;
    if (result == SimWaitResult::none) {
      result = SimWaitResult::timeout;
    }
  }
  setTaskBlockedLocked(false);
  waitForTurnLocked(lock);
  if (currentTask != nullptr) {
    currentTask->wait_result = SimWaitResult::none;
  }
  return result == SimWaitResult::ready;
}

void markTaskFinished(const std::shared_ptr<SimTask> &task) {
  size_t heapBytes = 0;
  bool heapIsExternal = false;
  bool heapIsCounted = false;
  {
    const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
    task->blocked = false;
    task->runnable = false;
    if (runningTask == task.get()) {
      runningTask = nullptr;
    }
    dispatchNextLocked();
    if (task->lifecycle == SimTaskLifecycle::running
        || task->lifecycle == SimTaskLifecycle::stop_requested) {
      task->lifecycle = SimTaskLifecycle::finished;
    }
    if (task->heap_charged) {
      heapBytes = task->heap_bytes;
      heapIsExternal = task->heap_external;
      heapIsCounted = task->heap_counted;
      task->heap_charged = false;
      task->heap_bytes = 0;
      task->heap_external = false;
      task->heap_counted = false;
    }
    Furble::Sim::schedulerCondition().notify_all();
  }
  // Released outside the scheduler lock. The heap model has its own leaf lock.
  if (heapBytes != 0) {
    Furble::Sim::heapReleaseTask(heapBytes, heapIsExternal, heapIsCounted);
  }
}

void joinTask(const std::shared_ptr<SimTask> &task) {
  std::thread worker;
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  if (task->worker.joinable() && task->worker.get_id() == std::this_thread::get_id()) {
    return;
  }

  for (;;) {
    if (task->lifecycle == SimTaskLifecycle::joined) {
      return;
    }
    if (task->lifecycle == SimTaskLifecycle::joining) {
      ++task->join_waiters;
      Furble::Sim::schedulerCondition().notify_all();
      Furble::Sim::schedulerCondition().wait(
          lock, [&task]() { return task->lifecycle == SimTaskLifecycle::joined; });
      --task->join_waiters;
      Furble::Sim::schedulerCondition().notify_all();
      return;
    }
    if (task->lifecycle != SimTaskLifecycle::finished) {
      ++task->join_waiters;
      Furble::Sim::schedulerCondition().notify_all();
      Furble::Sim::schedulerCondition().wait(lock, [&task]() {
        return task->lifecycle == SimTaskLifecycle::finished
               || task->lifecycle == SimTaskLifecycle::joining
               || task->lifecycle == SimTaskLifecycle::joined;
      });
      --task->join_waiters;
      Furble::Sim::schedulerCondition().notify_all();
      continue;
    }

    task->lifecycle = SimTaskLifecycle::joining;
    task->join_claimed = true;
    worker = std::move(task->worker);
    break;
  }

  lock.unlock();
  if (worker.joinable()) {
    worker.join();
  }
  lock.lock();
  task->lifecycle = SimTaskLifecycle::joined;
  Furble::Sim::schedulerCondition().notify_all();
}

BaseType_t queueSend(QueueHandle_t queue, const void *item, TickType_t ticksToWait, bool front) {
  // Device queues copy into preallocated storage; the host item vector is not
  // device memory.
  const Furble::Sim::HostAllocScope scope;
  exitStoppedTask();
  if (queue == nullptr || item == nullptr) {
    return pdFALSE;
  }

  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  QueueUse use {queue};
  const bool available = waitUntilLocked(
      lock, ticksToWait,
      [queue]() { return queue->deleted || queue->items.size() < queue->capacity; }, queue,
      SimWaitKind::queue_send);
  exitStoppedTask();
  if (Furble::Sim::schedulerStopping() || queue->deleted || !available) {
    return pdFALSE;
  }

  std::vector<uint8_t> value(queue->item_size);
  std::memcpy(value.data(), item, queue->item_size);
  if (front) {
    queue->items.push_front(std::move(value));
  } else {
    queue->items.push_back(std::move(value));
  }
  releaseQueueWaiterLocked(queue, SimWaitKind::queue_receive);
  dispatchNextLocked();
  preemptForHigherPriorityLocked(lock);
  Furble::Sim::schedulerCondition().notify_all();
  return pdTRUE;
}

}  // namespace

namespace Furble::Sim {
namespace {
std::atomic<bool> interactivePacingEnabled {false};
}

void setInteractivePacing(bool enabled) {
  interactivePacingEnabled.store(enabled, std::memory_order_release);
}

bool interactivePacing(void) {
  return interactivePacingEnabled.load(std::memory_order_acquire);
}

void schedulerTimerDueChanged(bool due) {
  timerServiceTask.priority = ESP_TASK_TIMER_PRIO;
  if (due) {
    if (!timerServiceTask.runnable) {
      timerServiceTask.runnable = true;
      timerServiceTask.ready_order = nextReadyOrder++;
    }
  } else if (!timerServiceExecuting) {
    timerServiceTask.runnable = false;
    if (runningTask == &timerServiceTask) {
      runningTask = nullptr;
    }
  }
  dispatchNextLocked();
  schedulerCondition().notify_all();
}

void runSchedulerTimerCallback(SchedulerCallback callback, void *argument) {
  if (callback == nullptr) {
    return;
  }

  SimTask *previousTask = currentTask;
  const char *previousName = simTaskName;
  currentTask = &timerServiceTask;
  simTaskName = "timer";
  // esp_timer callbacks are firmware running in the timer service task.
  Furble::Sim::heapMarkDeviceThread("timer");

  std::unique_lock<std::mutex> lock(schedulerMutex());
  timerServiceTask.priority = ESP_TASK_TIMER_PRIO;
  if (!timerServiceTask.runnable) {
    timerServiceTask.runnable = true;
    timerServiceTask.ready_order = nextReadyOrder++;
  }
  waitForTurnLocked(lock);
  const bool admitted = !schedulerStopping() && !timerServiceTask.stopping.load();
  timerServiceExecuting = admitted;
  lock.unlock();

  if (admitted) {
    try {
      callback(argument);
    } catch (...) {
      requestFailureExit();
      schedulerStop();
    }
  }

  lock.lock();
  timerServiceExecuting = false;
  timerServiceTask.runnable = furbleSimNextDueTimerLocked() != nullptr;
  timerServiceTask.blocked = false;
  timerServiceTask.wait_kind = SimWaitKind::none;
  timerServiceTask.wait_result = SimWaitResult::none;
  if (runningTask == &timerServiceTask) {
    runningTask = nullptr;
  }
  dispatchNextLocked();
  schedulerCondition().notify_all();
  lock.unlock();

  currentTask = previousTask;
  simTaskName = previousName;
}

struct SchedulerMutexWaiter {
  SimTask *task = nullptr;
  uint64_t order = 0;
  bool granted = false;
  SchedulerMutexWaiter *next = nullptr;
};

void SchedulerMutex::unlinkWaiterLocked(SchedulerMutexWaiter *waiter) {
  SchedulerMutexWaiter **link = &m_Waiters;
  while (*link != nullptr) {
    if (*link == waiter) {
      *link = waiter->next;
      waiter->next = nullptr;
      return;
    }
    link = &(*link)->next;
  }
}

void SchedulerMutex::releaseLocked(void) {
  SchedulerMutexWaiter *selected = nullptr;
  for (SchedulerMutexWaiter *waiter = m_Waiters; waiter != nullptr; waiter = waiter->next) {
    if (waiter->task != nullptr && waiter->task->stopping.load()) {
      continue;
    }
    const UBaseType_t priority = waiter->task == nullptr ? 0 : waiter->task->priority;
    const UBaseType_t selectedPriority =
        selected == nullptr || selected->task == nullptr ? 0 : selected->task->priority;
    if (selected == nullptr || priority > selectedPriority
        || (priority == selectedPriority && waiter->order < selected->order)) {
      selected = waiter;
    }
  }

  if (selected == nullptr) {
    m_Locked = false;
    Furble::Sim::schedulerCondition().notify_all();
    return;
  }

  // Reserve ownership before publishing the wake. A new try_lock therefore
  // cannot barge into the native-wake gap that used to let the UI conclude the
  // scheduler was quiescent while this waiter had not made itself runnable yet.
  unlinkWaiterLocked(selected);
  selected->granted = true;
  if (selected->task != nullptr) {
    releaseTaskLocked(*selected->task, SimWaitResult::ready);
    dispatchNextLocked();
  }
  Furble::Sim::schedulerCondition().notify_all();
}

void SchedulerMutex::lock(void) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  if (!m_Locked) {
    m_Locked = true;
    return;
  }

  SchedulerMutexWaiter waiter;
  waiter.task = currentTask;
  waiter.next = m_Waiters;
  // The waiter is stack owned and stays linked only until this blocking lock
  // either receives the grant or unlinks itself below before lock() returns.
  // cppcheck-suppress danglingLifetime
  m_Waiters = &waiter;
  if (currentTask != nullptr) {
    setTaskBlockedLocked(true);
    setTaskWaitLocked(SimWaitKind::mutex, nullptr, false, 0);
    waiter.order = currentTask->wait_order;
  } else {
    waiter.order = nextReadyOrder++;
  }

  Furble::Sim::schedulerCondition().wait(lock, [&waiter]() {
    return waiter.granted || Furble::Sim::schedulerStopping()
           || (waiter.task != nullptr && waiter.task->stopping.load());
  });

  if (Furble::Sim::schedulerStopping()
      || (waiter.task != nullptr && waiter.task->stopping.load())) {
    if (waiter.granted) {
      releaseLocked();
    } else {
      unlinkWaiterLocked(&waiter);
    }
    if (waiter.task != nullptr) {
      throw SimTaskExit {};
    }
    throw SchedulerStopped {};
  }

  if (currentTask != nullptr) {
    waitForTurnLocked(lock);
    if (currentTask->stopping.load() || Furble::Sim::schedulerStopping()) {
      releaseLocked();
      throw SimTaskExit {};
    }
  }
}

bool SchedulerMutex::try_lock(void) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  if (m_Locked) {
    return false;
  }
  m_Locked = true;
  return true;
}

void SchedulerMutex::unlock(void) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  releaseLocked();
  preemptForHigherPriorityLocked(lock);
}

struct SchedulerConditionWaiter {
  SimTask *task = nullptr;
  uint64_t order = 0;
  bool notified = false;
  SchedulerConditionWaiter *next = nullptr;
};

void SchedulerConditionVariable::wait(std::unique_lock<std::mutex> &userLock) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  SchedulerConditionWaiter waiter;
  waiter.task = currentTask;
  waiter.next = m_Waiters;
  // Stack owned, linked only until a notify takes it or the wait unlinks it
  // below before returning.
  // cppcheck-suppress danglingLifetime
  m_Waiters = &waiter;
  if (currentTask != nullptr) {
    setTaskBlockedLocked(true);
    setTaskWaitLocked(SimWaitKind::condition, nullptr, false, 0);
    waiter.order = currentTask->wait_order;
  } else {
    waiter.order = nextReadyOrder++;
    // A host thread holds no turn. Hand it on so the notifier can run.
    dispatchNextLocked();
    Furble::Sim::schedulerCondition().notify_all();
  }
  // Registered under the scheduler lock first, so a notify made under the
  // caller's lock after this point cannot be lost.
  userLock.unlock();

  Furble::Sim::schedulerCondition().wait(lock, [&waiter]() {
    return waiter.notified || Furble::Sim::schedulerStopping()
           || (waiter.task != nullptr && waiter.task->stopping.load());
  });

  const bool stopping =
      Furble::Sim::schedulerStopping() || (waiter.task != nullptr && waiter.task->stopping.load());
  if (!waiter.notified) {
    SchedulerConditionWaiter **link = &m_Waiters;
    while (*link != nullptr) {
      if (*link == &waiter) {
        *link = waiter.next;
        break;
      }
      link = &(*link)->next;
    }
  }
  if (stopping) {
    if (waiter.task != nullptr) {
      throw SimTaskExit {};
    }
    throw SchedulerStopped {};
  }
  if (currentTask != nullptr) {
    waitForTurnLocked(lock);
    if (currentTask->stopping.load() || Furble::Sim::schedulerStopping()) {
      throw SimTaskExit {};
    }
  }
  lock.unlock();
  userLock.lock();
}

bool SchedulerConditionVariable::waitTimed(std::unique_lock<std::mutex> &userLock,
                                           uint32_t deadline,
                                           uint32_t timeout_ms) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  SchedulerConditionWaiter waiter;
  waiter.task = currentTask;
  waiter.next = m_Waiters;
  // Stack owned, linked only until a notify takes it or the wait unlinks it
  // below before returning.
  // cppcheck-suppress danglingLifetime
  m_Waiters = &waiter;
  const bool taskWait = currentTask != nullptr;
  if (taskWait) {
    setTaskBlockedLocked(true);
    setTaskWaitLocked(SimWaitKind::condition, nullptr, true, deadline);
    waiter.order = currentTask->wait_order;
  } else {
    waiter.order = nextReadyOrder++;
    // A host thread holds no turn. Hand it on so the notifier can run.
    dispatchNextLocked();
    Furble::Sim::schedulerCondition().notify_all();
  }
  // Registered under the scheduler lock first, so a notify made under the
  // caller's lock after this point cannot be lost.
  userLock.unlock();

  const auto ready = [&waiter, taskWait, deadline]() {
    if (Furble::Sim::schedulerStopping()) {
      return true;
    }
    if (taskWait) {
      return waiter.notified || waiter.task->stopping.load()
             || waiter.task->wait_result != SimWaitResult::none;
    }
    return waiter.notified
           || Furble::Sim::clockDeadlineReached(Furble::Sim::clockMillis(), deadline);
  };
  if (taskWait) {
    Furble::Sim::schedulerCondition().wait(lock, ready);
  } else {
    Furble::Sim::schedulerCondition().wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
  }

  const bool stopping =
      Furble::Sim::schedulerStopping() || (waiter.task != nullptr && waiter.task->stopping.load());
  if (!waiter.notified) {
    SchedulerConditionWaiter **link = &m_Waiters;
    while (*link != nullptr) {
      if (*link == &waiter) {
        *link = waiter.next;
        break;
      }
      link = &(*link)->next;
    }
  }
  if (stopping) {
    if (waiter.task != nullptr) {
      waiter.task->wait_result = SimWaitResult::none;
      throw SimTaskExit {};
    }
    throw SchedulerStopped {};
  }
  if (taskWait) {
    waitForTurnLocked(lock);
    if (Furble::Sim::schedulerStopping() || currentTask->stopping.load()) {
      currentTask->wait_result = SimWaitResult::none;
      throw SimTaskExit {};
    }
  }
  const bool notified = waiter.notified;
  if (taskWait) {
    currentTask->wait_result = SimWaitResult::none;
  }
  lock.unlock();
  userLock.lock();
  return notified;
}

void SchedulerConditionVariable::notify_one(void) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  notifyLocked(false);
}

void SchedulerConditionVariable::notify_all(void) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  notifyLocked(true);
}

void SchedulerConditionVariable::notifyLocked(bool all) {
  while (m_Waiters != nullptr) {
    SchedulerConditionWaiter *selected = nullptr;
    SchedulerConditionWaiter **selectedLink = nullptr;
    for (SchedulerConditionWaiter **link = &m_Waiters; *link != nullptr; link = &(*link)->next) {
      SchedulerConditionWaiter *waiter = *link;
      // A stopping or timed-out waiter unwinds on its own and unlinks itself.
      // Granting it would consume a notify_one meant for a waiter that can use
      // it.
      if (waiter->task != nullptr && (waiter->task->stopping.load() || !waiter->task->blocked)) {
        continue;
      }
      const UBaseType_t priority = waiter->task == nullptr ? 0 : waiter->task->priority;
      const UBaseType_t selectedPriority =
          selected == nullptr || selected->task == nullptr ? 0 : selected->task->priority;
      if (selected == nullptr || priority > selectedPriority
          || (priority == selectedPriority && waiter->order < selected->order)) {
        selected = waiter;
        selectedLink = link;
      }
    }
    if (selected == nullptr) {
      break;
    }
    *selectedLink = selected->next;
    selected->next = nullptr;
    selected->notified = true;
    if (selected->task != nullptr && selected->task->blocked) {
      releaseTaskLocked(*selected->task, SimWaitResult::ready);
    }
    if (!all) {
      break;
    }
  }
  // No preemption here. The notifier still holds the caller's lock, which a
  // woken waiter must take next, so the waiter runs at the notifier's next
  // scheduler boundary.
  dispatchNextLocked();
  Furble::Sim::schedulerCondition().notify_all();
}

}  // namespace Furble::Sim

BaseType_t xTaskCreate(TaskFunction_t task,
                       const char *name,
                       uint32_t stack_bytes,
                       void *parameter,
                       UBaseType_t priority,
                       TaskHandle_t *task_handle) {
  if (task == nullptr) {
    return pdFALSE;
  }
  // The scheduler's own bookkeeping below is host memory; the device cost is
  // the stack and TCB charge.
  const Furble::Sim::HostAllocScope scope;

  // Charge the stack to the modelled internal heap before the task is
  // published. A production caller that ignores pdFAIL is the same bug here as
  // on device. Before heapActivate() the seeded measurement already includes
  // the boot tasks, so nothing is charged.
  size_t chargedBytes = 0;
  bool chargedExternal = false;
  bool chargedCounted = false;
  if (!Furble::Sim::heapTaskCreate(name, static_cast<size_t>(stack_bytes), &chargedBytes,
                                   &chargedExternal, &chargedCounted)) {
    if (task_handle != nullptr) {
      *task_handle = nullptr;
    }
    return pdFALSE;
  }

  const auto state = std::make_shared<SimTask>();
  state->name = name == nullptr ? "task" : name;
  state->stack_bytes = stack_bytes;
  state->heap_bytes = chargedBytes;
  state->heap_charged = chargedBytes != 0;
  state->heap_external = chargedExternal;
  state->heap_counted = chargedCounted;
  Furble::Sim::setClockAdvanceHook(schedulerClockAdvanced);
  {
    std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
    if (Furble::Sim::schedulerStopping()) {
      Furble::Sim::heapReleaseTask(state->heap_bytes, state->heap_external, state->heap_counted);
      state->heap_charged = false;
      state->heap_bytes = 0;
      state->heap_external = false;
      return pdFALSE;
    }
    // ESP-IDF publishes the handle before admitting the task. A higher-
    // priority child can run as soon as readiness is published, so the
    // caller's storage must already contain the handle at that boundary.
    if (task_handle != nullptr) {
      *task_handle = static_cast<TaskHandle_t>(state.get());
    }
    state->priority = priority;
    state->creation_order = nextTaskOrder++;
    state->ready_order = nextReadyOrder++;
    // Publish readiness before starting the host worker. The scheduler may
    // therefore make an ordering decision before xTaskCreate returns without
    // depending on when the host thread first acquires schedulerMutex.
    state->runnable = true;
    state->worker = std::thread([state, task, parameter, name]() {
      currentTask = state.get();
      simTaskName = name == nullptr ? "task" : name;
      // Register with the host watchdog first: its registry is host memory.
      Furble::Sim::watchdogRegisterThread(simTaskName);
      if (!Furble::Sim::heapHostOnlyTask(simTaskName)) {
        Furble::Sim::heapMarkDeviceThread(simTaskName);
      }
      bool admitted = false;
      {
        std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
        waitForTurnLocked(lock);
        admitted = !Furble::Sim::schedulerStopping() && !state->stopping.load();
      }
      try {
        if (admitted) {
          task(parameter);
        }
      } catch (const SimTaskExit &) {  // NOLINT(bugprone-empty-catch)
        // Teardown and vTaskDelete(NULL) use the same cooperative exit path.
      } catch (...) {
        {
          const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
          state->failed = true;
          state->failure = std::current_exception();
        }
        Furble::Sim::requestFailureExit();
        Furble::Sim::schedulerStop();
      }
      currentTask = nullptr;
      Furble::Sim::watchdogUnregisterThread();
      markTaskFinished(state);
    });
    tasks.push_back(state);
    preemptForHigherPriorityLocked(lock);
  }

  return pdPASS;
}

void vTaskDelete(TaskHandle_t taskHandle) {
  SimTask *rawTask = taskHandle == nullptr ? currentTask : static_cast<SimTask *>(taskHandle);
  if (rawTask == nullptr) {
    return;
  }
  std::shared_ptr<SimTask> task;
  {
    const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
    task = findTaskLocked(rawTask);
    if (task == nullptr) {
      return;
    }
    requestTaskStopLocked(task);
  }
  Furble::Sim::schedulerCondition().notify_all();
  if (task.get() == currentTask) {
    throw SimTaskExit {};
  }
  joinTask(task);
}

void vTaskDelay(TickType_t ticks) {
  exitStoppedTask();
  // Interactive runs use wall-clock pacing. The deterministic virtual clock is
  // for scripted runs; without pacing, how much LVGL time a human click spans
  // depends on how fast the UI loop happens to run, so a normal click can turn
  // into a repeat or a long hold can never reach the repeat threshold.
  if (Furble::Sim::interactivePacing()) {
    if (ticks == 0) {
      std::this_thread::yield();
      return;
    }
    Furble::Sim::advanceClock(ticks);
    std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
    return;
  }
  if (std::strcmp(simTaskName, "ui") == 0 && currentTask == nullptr) {
    Furble::Sim::profilerTaskDelay(simTaskName, ticks);
    Furble::Sim::advanceClock(ticks);
    // On FreeRTOS this delay blocks the caller and every ready task runs. The
    // UI thread is not a scheduler task, so it has to model that explicitly:
    // hand the scheduler over until nothing is runnable again, meaning every
    // task released by the clock advance has had a turn and blocked on its
    // next deadline or queue.
    //
    // A fixed 50 microsecond host sleep here instead of this handoff starves
    // any task that needs several turns, or one host mutex release, to unwind.
    // It made a camera teardown miss the connect cancellation it was polling
    // for and fall back to its 30 s cap on every fuzz seed.
    //
    // The wait ends early only when every task has reached a scheduler
    // boundary. A task blocked on an uninstrumented plain host mutex has not,
    // and stays `runnable`, so that case runs the full UI_HANDOFF_BOUND and it
    // is the elapsed host time, not the condition, that lets the mutex holder
    // finish. SchedulerMutex waits do not use this fallback.
    // See the comment on UI_HANDOFF_BOUND.
    std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
    const bool settled = Furble::Sim::schedulerCondition().wait_for(lock, UI_HANDOFF_BOUND, []() {
      return Furble::Sim::schedulerStopping() || nextRunnableTaskLocked() == nullptr;
    });
    if (!settled && schedTraceEnabled()) {
      // The turn holder is the task the UI waited for; with no holder, the
      // ready task that would be dispatched next.
      SimTask *pending = runningTask != nullptr ? runningTask : nextRunnableTaskLocked();
      if (pending != nullptr) {
        const TurnLossTrace trace = snapshotTurnLossLocked("ui handoff bound expired", *pending);
        lock.unlock();
        emitTurnLoss(trace);
      }
    }
    return;
  }

  if (ticks == 0) {
    std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
    if (currentTask == nullptr) {
      lock.unlock();
      std::this_thread::yield();
      return;
    }
    // A zero tick delay is a real scheduler yield. Re-queue this task behind
    // all peers at the same priority, while retaining FreeRTOS priority
    // dominance over lower-priority runnable work.
    currentTask->runnable = true;
    currentTask->ready_order = nextReadyOrder++;
    if (runningTask == currentTask) {
      runningTask = nullptr;
    }
    dispatchNextLocked();
    Furble::Sim::schedulerCondition().notify_all();
    waitForTurnLocked(lock);
    return;
  }

  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  const uint32_t deadline = Furble::Sim::clockMillis() + ticks;
  setTaskWaitLocked(SimWaitKind::delay, nullptr, true, deadline);
  Furble::Sim::profilerTaskDelay(simTaskName, ticks);
  setTaskBlockedLocked(true);
  Furble::Sim::schedulerCondition().wait(lock, [deadline]() {
    return Furble::Sim::schedulerStopping() || taskStopping()
           || Furble::Sim::clockDeadlineReached(Furble::Sim::clockMillis(), deadline);
  });
  setTaskBlockedLocked(false);
  waitForTurnLocked(lock);
  exitStoppedTask();
}

TickType_t xTaskGetTickCount(void) {
  return Furble::Sim::clockMillis();
}

BaseType_t xTaskNotifyGive(TaskHandle_t taskHandle) {
  if (taskHandle == nullptr) {
    return pdFALSE;
  }
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  if (task == nullptr) {
    return pdFALSE;
  }
  ++task->notification_count;
  releaseNotificationWaiterLocked(*task);
  dispatchNextLocked();
  preemptForHigherPriorityLocked(lock);
  Furble::Sim::schedulerCondition().notify_all();
  return pdTRUE;
}

char *pcTaskGetName(TaskHandle_t) {
  // The simulator names its worker threads through the thread-local task name.
  // The UI task and other non-FreeRTOS callers keep the default "ui".
  return const_cast<char *>(simTaskName);
}

uint32_t ulTaskNotifyTake(BaseType_t clearCountOnExit, TickType_t ticksToWait) {
  exitStoppedTask();
  if (currentTask == nullptr) {
    return 0;
  }

  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  waitUntilLocked(
      lock, ticksToWait, []() { return currentTask->notification_count != 0; }, nullptr,
      SimWaitKind::notification);
  exitStoppedTask();
  if (currentTask->notification_count == 0) {
    return 0;
  }

  const uint32_t count = currentTask->notification_count;
  if (clearCountOnExit != pdFALSE) {
    currentTask->notification_count = 0;
  } else {
    --currentTask->notification_count;
  }
  return count;
}

void furble_sim_stop_all_tasks(void) {
  const Furble::Sim::HostAllocScope hostScope;
  std::vector<std::shared_ptr<SimTask>> snapshot;
  Furble::Sim::schedulerStop();
  {
    const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
    snapshot = tasks;
    for (const auto &task : snapshot) {
      requestTaskStopLocked(task);
    }
  }
  Furble::Sim::schedulerCondition().notify_all();

  for (const auto &task : snapshot) {
    joinTask(task);
  }

  // Task owners can delete their timers while unwinding. Stop and join the
  // remaining timer workers only after those owners have quiesced, so the
  // timer registry cannot hand teardown a pointer concurrently being freed.
  furble_sim_stop_all_timers();
}

void furble_sim_reset_tasks(void) {
  furble_sim_stop_all_tasks();
  {
    const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
    runningTask = nullptr;
    nextTaskOrder = 0;
    nextReadyOrder = 0;
    timerServiceTask.priority = ESP_TASK_TIMER_PRIO;
    timerServiceTask.runnable = false;
    timerServiceTask.blocked = false;
    timerServiceTask.stopping.store(false);
    timerServiceExecuting = false;
    timerServiceTask.wait_kind = SimWaitKind::none;
    timerServiceTask.wait_result = SimWaitResult::none;
  }
  Furble::Sim::schedulerReset();
}

bool furble_sim_shutdown_requested(void) {
  return Furble::Sim::schedulerStopping();
}

bool furble_sim_task_blocked(TaskHandle_t taskHandle) {
  if (taskHandle == nullptr) {
    return false;
  }
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  return task != nullptr && task->blocked;
}

bool furble_sim_wait_task_blocked(TaskHandle_t taskHandle, uint32_t timeoutMs) {
  if (taskHandle == nullptr) {
    return false;
  }
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  return Furble::Sim::schedulerCondition().wait_for(
      lock, std::chrono::milliseconds(timeoutMs), [taskHandle]() {
        const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
        return task != nullptr && task->blocked;
      });
}

namespace {

FurbleSimTaskLifecycle lifecycleLocked(TaskHandle_t taskHandle) {
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  if (task == nullptr) {
    return FURBLE_SIM_TASK_JOINED;
  }
  switch (task->lifecycle) {
    case SimTaskLifecycle::running:
      return FURBLE_SIM_TASK_RUNNING;
    case SimTaskLifecycle::stop_requested:
      return FURBLE_SIM_TASK_STOP_REQUESTED;
    case SimTaskLifecycle::finished:
      return FURBLE_SIM_TASK_FINISHED;
    case SimTaskLifecycle::joining:
      return FURBLE_SIM_TASK_JOINING;
    case SimTaskLifecycle::joined:
      return FURBLE_SIM_TASK_JOINED;
  }
  return FURBLE_SIM_TASK_JOINED;
}

}  // namespace

FurbleSimTaskLifecycle furble_sim_task_lifecycle(TaskHandle_t taskHandle) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  return lifecycleLocked(taskHandle);
}

bool furble_sim_wait_task_lifecycle(TaskHandle_t taskHandle,
                                    FurbleSimTaskLifecycle expected,
                                    uint32_t timeoutMs) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  return Furble::Sim::schedulerCondition().wait_for(
      lock, std::chrono::milliseconds(timeoutMs),
      [taskHandle, expected]() { return lifecycleLocked(taskHandle) == expected; });
}

size_t furble_sim_task_join_waiters(TaskHandle_t taskHandle) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  return task == nullptr ? 0 : task->join_waiters;
}

bool furble_sim_wait_task_join_waiters(TaskHandle_t taskHandle,
                                       size_t expected,
                                       uint32_t timeoutMs) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  return Furble::Sim::schedulerCondition().wait_for(
      lock, std::chrono::milliseconds(timeoutMs), [taskHandle, expected]() {
        const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
        return task != nullptr && task->join_waiters >= expected;
      });
}

UBaseType_t furble_sim_task_priority(TaskHandle_t taskHandle) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  return task == nullptr ? 0 : task->priority;
}

uint64_t furble_sim_task_creation_order(TaskHandle_t taskHandle) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  return task == nullptr ? UINT64_MAX : task->creation_order;
}

uint64_t furble_sim_scheduler_progress(void) {
  return schedulerProgress.load();
}

const char *waitKindName(SimWaitKind kind) {
  switch (kind) {
    case SimWaitKind::none:
      return "none";
    case SimWaitKind::delay:
      return "delay";
    case SimWaitKind::queue_send:
      return "queue_send";
    case SimWaitKind::queue_receive:
      return "queue_receive";
    case SimWaitKind::notification:
      return "notification";
    case SimWaitKind::mutex:
      return "mutex";
    case SimWaitKind::condition:
      return "condition";
  }
  return "unknown";
}

void furble_sim_report_tasks(std::string &out) {
  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex(), std::try_to_lock);
  if (!lock.owns_lock()) {
    out += "SIM WATCHDOG: scheduler lock is held, task table unavailable.\n";
    return;
  }
  reportTasksLocked(out);
}

namespace {
void reportTasksLocked(std::string &out) {
  out += "SIM WATCHDOG: tasks (" + std::to_string(tasks.size()) + ")\n";
  if (runningTask == nullptr) {
    out += "  turn holder: none\n";
  }
  for (const auto &task : tasks) {
    out += "  task prio=" + std::to_string(static_cast<unsigned long>(task->priority))
           + " lifecycle=" + std::to_string(static_cast<unsigned>(task->lifecycle))
           + " running=" + (runningTask == task.get() ? "yes" : "no") + " blocked="
           + (task->blocked ? "yes" : "no") + " runnable=" + (task->runnable ? "yes" : "no")
           + " parked=" + (task->parked ? "yes" : "no") + " wait=" + waitKindName(task->wait_kind);
    if (task->wait_has_deadline) {
      out += " deadline_ms=" + std::to_string(static_cast<unsigned long>(task->wait_deadline));
    }
    out += " name=" + task->name + '\n';
  }
}
}  // namespace

bool furble_sim_task_join_claimed(TaskHandle_t taskHandle) {
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  const auto task = findTaskLocked(static_cast<SimTask *>(taskHandle));
  return task != nullptr && task->join_claimed;
}

namespace {
// StaticQueue_t on the 32-bit ESP-IDF 5.5 port with queue sets enabled and the
// trace facility off: the control block xQueueGenericCreate allocates in front
// of the item storage.
constexpr size_t QUEUE_CONTROL_BYTES = 84;
// pvPortMalloc is heap_caps_malloc(INTERNAL | 8BIT) in the ESP-IDF port.
constexpr uint32_t QUEUE_DEFAULT_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

struct queue_charge_t {
  size_t charged = 0;
  bool external = false;
};
std::mutex s_QueueChargeMutex;
std::map<QueueHandle_t, queue_charge_t> s_QueueCharges;

QueueHandle_t createQueue(UBaseType_t queueLength,
                          UBaseType_t itemSize,
                          uint32_t caps,
                          bool alwaysCharge) {
  const Furble::Sim::HostAllocScope scope;
  if (queueLength == 0 || itemSize == 0) {
    return nullptr;
  }
  if (Furble::Sim::schedulerStopping()) {
    return nullptr;
  }
  queue_charge_t charge;
  if (alwaysCharge || Furble::Sim::heapCounting()) {
    const char *owner = pcTaskGetName(nullptr);
    if (!Furble::Sim::heapCountedAllocCaps(
            QUEUE_CONTROL_BYTES + static_cast<size_t>(queueLength) * itemSize, caps,
            owner == nullptr ? "queue" : owner, &charge.charged, &charge.external)) {
      return nullptr;
    }
  }
  // A FreeRTOS handle is a raw pointer by API; vQueueDelete owns the delete.
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  QueueHandle_t queue = new FurbleSimQueue(queueLength, itemSize);
  if (charge.charged != 0) {
    const std::lock_guard<std::mutex> lock(s_QueueChargeMutex);
    s_QueueCharges[queue] = charge;
  }
  return queue;
}

void releaseQueueCharge(QueueHandle_t queue) {
  queue_charge_t charge;
  {
    const std::lock_guard<std::mutex> lock(s_QueueChargeMutex);
    const auto found = s_QueueCharges.find(queue);
    if (found == s_QueueCharges.end()) {
      return;
    }
    charge = found->second;
    s_QueueCharges.erase(found);
  }
  Furble::Sim::heapCountedFree(charge.charged, charge.external);
}
}  // namespace

QueueHandle_t xQueueCreate(UBaseType_t queue_length, UBaseType_t item_size) {
  return createQueue(queue_length, item_size, QUEUE_DEFAULT_CAPS, false);
}

QueueHandle_t xQueueCreateWithCaps(UBaseType_t queue_length,
                                   UBaseType_t item_size,
                                   UBaseType_t caps) {
  // A capability-placed queue is charged even before general counting starts,
  // because it is always an explicit placement decision.
  return createQueue(queue_length, item_size, static_cast<uint32_t>(caps), true);
}

void vQueueDeleteWithCaps(QueueHandle_t queue) {
  vQueueDelete(queue);
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t ticksToWait) {
  return queueSend(queue, item, ticksToWait, false);
}

BaseType_t xQueueSendToFront(QueueHandle_t queue, const void *item, TickType_t ticksToWait) {
  return queueSend(queue, item, ticksToWait, true);
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t ticksToWait) {
  const Furble::Sim::HostAllocScope scope;
  exitStoppedTask();
  if (queue == nullptr || item == nullptr) {
    Furble::Sim::profilerQueueReceive("queue", false);
    return pdFALSE;
  }

  std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
  QueueUse use {queue};
  const bool available = waitUntilLocked(
      lock, ticksToWait, [queue]() { return queue->deleted || !queue->items.empty(); }, queue,
      SimWaitKind::queue_receive);
  exitStoppedTask();
  if (Furble::Sim::schedulerStopping() || taskStopping() || queue->deleted || !available
      || queue->items.empty()) {
    Furble::Sim::profilerQueueReceive("queue", false);
    return pdFALSE;
  }

  const auto value = std::move(queue->items.front());
  queue->items.pop_front();
  std::memcpy(item, value.data(), queue->item_size);
  releaseQueueWaiterLocked(queue, SimWaitKind::queue_send);
  dispatchNextLocked();
  preemptForHigherPriorityLocked(lock);
  Furble::Sim::schedulerCondition().notify_all();
  Furble::Sim::profilerQueueReceive("queue", true);
  return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue) {
  if (queue == nullptr) {
    return 0;
  }
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  return static_cast<UBaseType_t>(queue->items.size());
}

BaseType_t xQueueReset(QueueHandle_t queue) {
  exitStoppedTask();
  if (queue == nullptr) {
    return pdFALSE;
  }

  FurbleSimQueueResetCallback callback = nullptr;
  {
    std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
    QueueUse use {queue};
    exitStoppedTask();
    if (queue->deleted) {
      return pdFALSE;
    }
    queue->items.clear();
    releaseQueueWaiterLocked(queue, SimWaitKind::queue_send);
    dispatchNextLocked();
    preemptForHigherPriorityLocked(lock);
    callback = queue->reset_callback;
    Furble::Sim::schedulerCondition().notify_all();
  }
  if (callback != nullptr) {
    callback(queue);
  }
  return pdTRUE;
}

void vQueueDelete(QueueHandle_t queue) {
  if (queue == nullptr) {
    return;
  }
  const Furble::Sim::HostAllocScope scope;
  releaseQueueCharge(queue);
  bool deleteNow = false;
  {
    std::unique_lock<std::mutex> lock(Furble::Sim::schedulerMutex());
    if (queue->deleted) {
      return;
    }
    queue->deleted = true;
    queue->items.clear();
    queue->reset_callback = nullptr;
    releaseAllQueueWaitersLocked(queue);
    Furble::Sim::schedulerCondition().notify_all();
    if (queue->active_users == 0) {
      deleteNow = true;
    } else {
      // A task may own the queue while another task is blocked inside a
      // receive/send. Do not wait while retaining the scheduler turn: the
      // waiter must run its QueueUse destructor to release the last user.
      if (currentTask != nullptr && runningTask == currentTask) {
        currentTask->runnable = false;
        runningTask = nullptr;
        dispatchNextLocked();
        Furble::Sim::schedulerCondition().notify_all();
      }
      Furble::Sim::schedulerCondition().wait(
          lock, [queue]() { return queue->active_users == 0 || Furble::Sim::schedulerStopping(); });
      if (queue->active_users == 0) {
        deleteNow = true;
      }
      if (currentTask != nullptr && !Furble::Sim::schedulerStopping()) {
        currentTask->runnable = true;
        currentTask->ready_order = nextReadyOrder++;
        dispatchNextLocked();
        waitForTurnLocked(lock);
      }
    }
  }
  if (deleteNow) {
    delete queue;  // NOLINT(cppcoreguidelines-owning-memory): the handle from xQueueCreate
  }
}

void furble_sim_queue_set_reset_callback(QueueHandle_t queue,
                                         FurbleSimQueueResetCallback callback) {
  if (queue == nullptr) {
    return;
  }
  const std::lock_guard<std::mutex> lock(Furble::Sim::schedulerMutex());
  QueueUse use {queue};
  if (!queue->deleted) {
    queue->reset_callback = callback;
  }
}

namespace Furble::Sim {

std::string schedulerTaskReport(void) {
  const std::lock_guard<std::mutex> lock(schedulerMutex());
  std::string report;
  for (const auto &task : tasks) {
    if (task->lifecycle == SimTaskLifecycle::joined) {
      continue;
    }
    if (!report.empty()) {
      report += ',';
    }
    report += task->name;
    report += ':';
    report += std::to_string(task->stack_bytes);
    if (task->heap_external) {
      report += ":psram";
    }
  }
  return report;
}

}  // namespace Furble::Sim
