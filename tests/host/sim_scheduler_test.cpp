#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock.h"

namespace Furble::Sim {

std::atomic<int> requestedExit {-1};

void requestExit(int result) {
  int unset = -1;
  requestedExit.compare_exchange_strong(unset, result);
}

void requestFailureExit(void) {
  int result = requestedExit.load();
  while (result == -1 || result == 0) {
    if (requestedExit.compare_exchange_weak(result, 1)) {
      return;
    }
  }
}

void profilerQueueReceive(const char *, bool) {}
void profilerTaskDelay(const char *, uint32_t) {}

}  // namespace Furble::Sim

namespace {

class TestEvent {
 public:
  void signal() {
    const std::lock_guard<std::mutex> lock(mutex_);
    signaled_ = true;
    condition_.notify_all();
  }

  void wait(void) {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this]() { return signaled_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool signaled_ = false;
};

class TestBarrier {
 public:
  explicit TestBarrier(size_t parties) : parties_ {parties} {}

  void arriveAndWait(void) {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    condition_.notify_all();
    condition_.wait(lock, [this]() { return open_; });
  }

  void waitForAll(void) {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this]() { return arrived_ == parties_; });
  }

  void open(void) {
    const std::lock_guard<std::mutex> lock(mutex_);
    open_ = true;
    condition_.notify_all();
  }

 private:
  const size_t parties_;
  std::mutex mutex_;
  std::condition_variable condition_;
  size_t arrived_ = 0;
  bool open_ = false;
};

int fail(int line) {
  std::cerr << "sim scheduler failure at line " << line << '\n';
  return 1;
}

// These match the production task priorities in src/main.cpp and the
// connection task declarations. Keep scheduler tests tied to real firmware
// values instead of synthetic priority bands.
constexpr UBaseType_t kControlPriority = 4;
constexpr UBaseType_t kGpsPriority = 3;
constexpr UBaseType_t kCompanionPriority = 2;

// Every wait below is a real wait with a real deadline, and every caller must
// check the result.
//
// The original helpers spun on std::this_thread::yield() for a fixed 10000
// iterations and returned void. That is a spin budget, not a wait: on a loaded
// host, yield() returns immediately when the runnable set is already full, so
// the budget can be spent long before the thread being waited for is scheduled
// at all. The caller then continued as if the wait had succeeded. Where the
// next statement was advanceClock(), the virtual clock moved past a deadline
// the task had not yet registered, the task parked on a deadline nothing would
// ever reach, and the test hung until the ctest timeout killed it.
//
// kWaitTimeoutMs is a backstop for a genuinely wedged scheduler, not a race
// margin: a condition variable wait returns as soon as the predicate holds, so
// a healthy run never approaches it. It stays below the ctest TIMEOUT for this
// test so a wedge reports the wait that failed rather than an anonymous kill.
constexpr uint32_t kWaitTimeoutMs = 5000;

// Wait for a plain test-owned value. There is no scheduler event to wait on
// for these, so this polls, but against a wall-clock deadline rather than an
// iteration count, and it sleeps rather than yielding so a loaded host does not
// spend the whole deadline spinning against the thread it is waiting for.
template <typename Predicate>
bool waitUntil(const char *what, Predicate predicate) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kWaitTimeoutMs);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      std::cerr << "sim scheduler wait timed out: " << what << '\n';
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return true;
}

bool waitFor(const std::atomic<bool> &value) {
  return waitUntil("test flag", [&value]() { return value.load(); });
}

bool waitForBlocked(TaskHandle_t task) {
  if (furble_sim_wait_task_blocked(task, kWaitTimeoutMs)) {
    return true;
  }
  std::cerr << "sim scheduler blocked wait timed out\n";
  return false;
}

bool waitForLifecycle(TaskHandle_t task, FurbleSimTaskLifecycle expected) {
  if (furble_sim_wait_task_lifecycle(task, expected, kWaitTimeoutMs)) {
    return true;
  }
  std::cerr << "sim scheduler lifecycle wait timed out: expected " << static_cast<int>(expected)
            << " got " << static_cast<int>(furble_sim_task_lifecycle(task)) << '\n';
  return false;
}

bool waitForJoinWaiters(TaskHandle_t task, size_t expected) {
  if (furble_sim_wait_task_join_waiters(task, expected, kWaitTimeoutMs)) {
    return true;
  }
  std::cerr << "sim scheduler join-waiter wait timed out: expected at least " << expected << " got "
            << furble_sim_task_join_waiters(task) << '\n';
  return false;
}

struct DelayState {
  std::atomic<bool> started {false};
  std::atomic<bool> completed {false};
  std::atomic<uint32_t> completedAt {0};
};

struct NotificationState {
  std::atomic<bool> started {false};
  TestEvent finished;
  std::atomic<uint32_t> first {0};
  std::atomic<uint32_t> second {0};
  std::atomic<uint32_t> third {0};
  std::atomic<bool> caughtShutdown {false};
  TaskHandle_t *self = nullptr;
  BaseType_t clearCountOnExit = pdTRUE;
  TickType_t ticksToWait = portMAX_DELAY;
};

void notificationTask(void *argument) {
  auto &state = *static_cast<NotificationState *>(argument);
  state.started.store(true);
  try {
    state.first.store(ulTaskNotifyTake(state.clearCountOnExit, state.ticksToWait));
  } catch (...) {
    state.caughtShutdown.store(true);
  }
  state.finished.signal();
}

void selfNotifyingTask(void *argument) {
  auto &state = *static_cast<NotificationState *>(argument);
  state.started.store(true);
  xTaskNotifyGive(*state.self);
  xTaskNotifyGive(*state.self);
  xTaskNotifyGive(*state.self);
  state.first.store(ulTaskNotifyTake(state.clearCountOnExit, 0));
  state.second.store(ulTaskNotifyTake(state.clearCountOnExit, 0));
  state.third.store(ulTaskNotifyTake(state.clearCountOnExit, 0));
  state.finished.signal();
}

struct NotificationHoldState {
  TestEvent entered;
  TestEvent release;
};

void notificationHoldTask(void *argument) {
  auto &state = *static_cast<NotificationHoldState *>(argument);
  state.entered.signal();
  state.release.wait();
}

void delayedTask(void *argument) {
  auto &state = *static_cast<DelayState *>(argument);
  state.started.store(true);
  vTaskDelay(5);
  state.completedAt.store(xTaskGetTickCount());
  state.completed.store(true);
}

struct QueueWaitState {
  std::atomic<bool> started {false};
  std::atomic<bool> returned {false};
  std::atomic<BaseType_t> result {pdTRUE};
};

struct WaitArgument {
  QueueWaitState *state;
  QueueHandle_t queue;
};

void queueWaitTask(void *argument) {
  auto &wait = *static_cast<WaitArgument *>(argument);
  wait.state->started.store(true);
  uint32_t item = 0;
  wait.state->result.store(xQueueReceive(wait.queue, &item, portMAX_DELAY));
  wait.state->returned.store(true);
}

struct TimedWaitArgument {
  QueueWaitState *state;
  QueueHandle_t queue;
  TickType_t timeout;
};

void timedQueueWaitTask(void *argument) {
  auto &wait = *static_cast<TimedWaitArgument *>(argument);
  wait.state->started.store(true);
  uint32_t item = 0;
  wait.state->result.store(xQueueReceive(wait.queue, &item, wait.timeout));
  wait.state->returned.store(true);
}

struct BlockingDelayState {
  TestEvent entered;
};

void blockingDelayTask(void *argument) {
  auto &state = *static_cast<BlockingDelayState *>(argument);
  state.entered.signal();
  vTaskDelay(60000);
}

struct LoopWaitState {
  std::atomic<bool> started {false};
  std::atomic<uint32_t> falseReturns {0};
  QueueHandle_t queue = nullptr;
};

void loopingQueueWaitTask(void *argument) {
  auto &state = *static_cast<LoopWaitState *>(argument);
  state.started.store(true);
  for (;;) {
    uint32_t item = 0;
    if (xQueueReceive(state.queue, &item, portMAX_DELAY) == pdFALSE) {
      state.falseReturns.fetch_add(1);
    }
  }
}

struct YieldState {
  std::atomic<bool> started {false};
};

void yieldingTask(void *argument) {
  auto &state = *static_cast<YieldState *>(argument);
  state.started.store(true);
  for (;;) {
    vTaskDelay(0);
  }
}

struct DeleteOtherState {
  TestEvent entered;
  TestEvent release;
  TestEvent quiesced;
  TestEvent finish;
  std::atomic<bool> exited {false};
};

void deleteOtherTask(void *argument) {
  auto &state = *static_cast<DeleteOtherState *>(argument);
  state.entered.signal();
  state.release.wait();
  state.exited.store(true);
  state.quiesced.signal();
  state.finish.wait();
}

struct SelfDeleteState {
  std::atomic<bool> started {false};
  std::atomic<bool> returnedFromDelete {false};
};

void selfDeleteTask(void *argument) {
  auto &state = *static_cast<SelfDeleteState *>(argument);
  state.started.store(true);
  vTaskDelete(nullptr);
  state.returnedFromDelete.store(true);
}

struct StopRaceState {
  TestEvent entered;
  TestEvent release;
  TestEvent quiesced;
  TestEvent finish;
};

void stopRaceTask(void *argument) {
  auto &state = *static_cast<StopRaceState *>(argument);
  state.entered.signal();
  state.release.wait();
  state.quiesced.signal();
  state.finish.wait();
}

struct OwnedArgumentState {
  TestEvent entered;
  TestEvent release;
  TestEvent accessed;
  TestEvent finish;
  std::atomic<bool> destroyed {false};
  std::atomic<bool> accessedAfterDestroy {false};

  ~OwnedArgumentState() { destroyed.store(true); }
};

void ownedArgumentTask(void *argument) {
  auto &state = *static_cast<OwnedArgumentState *>(argument);
  state.entered.signal();
  state.release.wait();
  if (state.destroyed.load()) {
    state.accessedAfterDestroy.store(true);
  }
  state.accessed.signal();
  state.finish.wait();
}

struct ThrowingTaskState {
  TestEvent entered;
};

void throwingTask(void *argument) {
  auto &state = *static_cast<ThrowingTaskState *>(argument);
  state.entered.signal();
  throw std::runtime_error("simulated worker failure");
}

struct PriorityTaskState {
  TestEvent finished;
  std::mutex *orderMutex;
  std::vector<int> *order;
  int marker;
  int turns;

  PriorityTaskState(std::mutex *mutex, std::vector<int> *values, int markerValue, int turnCount)
      : orderMutex {mutex}, order {values}, marker {markerValue}, turns {turnCount} {}
};

void priorityTask(void *argument) {
  auto &state = *static_cast<PriorityTaskState *>(argument);
  vTaskDelay(5);
  for (int turn = 0; turn < state.turns; ++turn) {
    {
      const std::lock_guard<std::mutex> lock(*state.orderMutex);
      state.order->push_back(state.marker + turn);
    }
    vTaskDelay(0);
  }
  state.finished.signal();
}

struct OrderedQueueWaitState {
  TestEvent finished;
  QueueHandle_t queue;
  std::mutex *orderMutex;
  std::vector<int> *order;
  int marker;
  std::atomic<BaseType_t> result {pdFALSE};

  OrderedQueueWaitState(QueueHandle_t queueHandle,
                        std::mutex *mutex,
                        std::vector<int> *values,
                        int markerValue)
      : queue {queueHandle}, orderMutex {mutex}, order {values}, marker {markerValue} {}
};

void orderedQueueWaitTask(void *argument) {
  auto &state = *static_cast<OrderedQueueWaitState *>(argument);
  uint32_t value = 0;
  state.result.store(xQueueReceive(state.queue, &value, portMAX_DELAY));
  {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(state.marker);
  }
  state.finished.signal();
}

struct QueueSendPreemptState {
  TestEvent finished;
  QueueHandle_t queue;
  std::mutex *orderMutex;
  std::vector<int> *order;

  QueueSendPreemptState(QueueHandle_t queueHandle, std::mutex *mutex, std::vector<int> *values)
      : queue {queueHandle}, orderMutex {mutex}, order {values} {}
};

void queueSendPreemptTask(void *argument) {
  auto &state = *static_cast<QueueSendPreemptState *>(argument);
  const uint32_t value = 1;
  if (xQueueSend(state.queue, &value, 0) == pdTRUE) {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(2);
  }
  state.finished.signal();
}

struct TimedQueueWaitState {
  TestEvent finished;
  QueueHandle_t queue;
  std::atomic<BaseType_t> result {pdFALSE};
  std::atomic<uint32_t> value {0};

  explicit TimedQueueWaitState(QueueHandle_t queueHandle) : queue {queueHandle} {}
};

void timedQueueWaitOnceTask(void *argument) {
  auto &state = *static_cast<TimedQueueWaitState *>(argument);
  uint32_t value = 0;
  state.result.store(xQueueReceive(state.queue, &value, 5));
  state.value.store(value);
  state.finished.signal();
}

struct QueueOwnerDeleteState {
  TestEvent finished;
  QueueHandle_t queue;

  explicit QueueOwnerDeleteState(QueueHandle_t queueHandle) : queue {queueHandle} {}
};

void queueOwnerDeleteTask(void *argument) {
  auto &state = *static_cast<QueueOwnerDeleteState *>(argument);
  vQueueDelete(state.queue);
  state.finished.signal();
}

std::atomic<bool> timerFired {false};
std::atomic<bool> cancelledTimerFired {false};
std::atomic<int> timerCancellationResult {0};
std::atomic<bool> blockingTimerStarted {false};
std::atomic<bool> blockingTimerRelease {false};
std::atomic<bool> blockingTimerFinished {false};
std::atomic<bool> timerStopStarted {false};
std::atomic<bool> timerStopReturned {false};
esp_timer_handle_t cancellableTimer = nullptr;
esp_timer_handle_t cancellingTimer = nullptr;

void timerCallback(void *) {
  timerFired.store(true);
}

void cancelledTimerCallback(void *) {
  cancelledTimerFired.store(true);
}

void cancellingTimerCallback(void *) {
  const bool stopped = esp_timer_stop(cancellableTimer) == ESP_OK;
  const bool deleted = stopped && esp_timer_delete(cancellableTimer) == ESP_OK;
  if (deleted) {
    cancellableTimer = nullptr;
  }
  const bool deletedSelf = deleted && esp_timer_delete(cancellingTimer) == ESP_OK;
  if (deletedSelf) {
    cancellingTimer = nullptr;
  }
  timerCancellationResult.store(deletedSelf ? 1 : -1);
}

void blockingTimerCallback(void *) {
  blockingTimerStarted.store(true);
  while (!blockingTimerRelease.load()) {
    std::this_thread::yield();
  }
  blockingTimerFinished.store(true);
}

std::atomic<bool> subMillisecondTimerFired {false};
std::mutex timerOrderMutex;
std::vector<int> timerOrder;

void subMillisecondTimerCallback(void *) {
  {
    const std::lock_guard<std::mutex> lock(timerOrderMutex);
    timerOrder.push_back(1);
  }
  subMillisecondTimerFired.store(true);
}

struct TimerTaskState {
  TestEvent finished;
};

void timerOrderTask(void *argument) {
  auto &state = *static_cast<TimerTaskState *>(argument);
  vTaskDelay(5);
  {
    const std::lock_guard<std::mutex> lock(timerOrderMutex);
    timerOrder.push_back(2);
  }
  state.finished.signal();
}

struct CreatePreemptState {
  TestEvent childFinished;
  TestEvent finished;
  std::mutex *orderMutex;
  std::vector<int> *order;
  TaskHandle_t *childHandleStorage = nullptr;
  std::atomic<bool> childSawPublishedHandle {false};

  CreatePreemptState(std::mutex *mutex, std::vector<int> *values)
      : orderMutex {mutex}, order {values} {}
};

void createPreemptChildTask(void *argument) {
  auto &state = *static_cast<CreatePreemptState *>(argument);
  // The ESP-IDF contract publishes the handle before a higher-priority child
  // can run. Check that contract from inside the child, before its parent can
  // observe xTaskCreate returning.
  state.childSawPublishedHandle.store(state.childHandleStorage != nullptr
                                      && *state.childHandleStorage != nullptr);
  {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(1);
  }
  state.childFinished.signal();
}

void createPreemptParentTask(void *argument) {
  auto &state = *static_cast<CreatePreemptState *>(argument);
  TaskHandle_t child = nullptr;
  state.childHandleStorage = &child;
  if (xTaskCreate(createPreemptChildTask, "created-high", 0, &state, kControlPriority, &child)
      != pdPASS) {
    state.finished.signal();
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(2);
  }
  state.finished.signal();
}

struct QueueResetPreemptSenderState {
  TestEvent finished;
  QueueHandle_t queue;
  std::mutex *orderMutex;
  std::vector<int> *order;

  QueueResetPreemptSenderState(QueueHandle_t queueHandle,
                               std::mutex *mutex,
                               std::vector<int> *values)
      : queue {queueHandle}, orderMutex {mutex}, order {values} {}
};

void queueResetPreemptSenderTask(void *argument) {
  auto &state = *static_cast<QueueResetPreemptSenderState *>(argument);
  const uint32_t value = 2;
  if (xQueueSend(state.queue, &value, portMAX_DELAY) == pdTRUE) {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(1);
  }
  state.finished.signal();
}

struct QueueResetPreemptOwnerState {
  TestEvent finished;
  QueueHandle_t queue;
  std::mutex *orderMutex;
  std::vector<int> *order;

  QueueResetPreemptOwnerState(QueueHandle_t queueHandle,
                              std::mutex *mutex,
                              std::vector<int> *values)
      : queue {queueHandle}, orderMutex {mutex}, order {values} {}
};

void queueResetPreemptOwnerTask(void *argument) {
  auto &state = *static_cast<QueueResetPreemptOwnerState *>(argument);
  if (xQueueReset(state.queue) == pdTRUE) {
    const std::lock_guard<std::mutex> lock(*state.orderMutex);
    state.order->push_back(2);
  }
  state.finished.signal();
}

struct MutexWaitState {
  Furble::Sim::SchedulerMutex *mutex;
  std::mutex *orderMutex;
  std::vector<int> *order;
  int marker;
  std::atomic<bool> acquired {false};
  std::atomic<bool> release {true};
  std::atomic<bool> finished {false};
};

void mutexWaitTask(void *argument) {
  auto &state = *static_cast<MutexWaitState *>(argument);
  {
    const std::lock_guard<Furble::Sim::SchedulerMutex> lock(*state.mutex);
    {
      const std::lock_guard<std::mutex> orderLock(*state.orderMutex);
      state.order->push_back(state.marker);
    }
    state.acquired.store(true);
    while (!state.release.load() && !furble_sim_shutdown_requested()) {
      std::this_thread::yield();
    }
  }
  state.finished.store(true);
}

// Issue 289 shape: a higher-priority task waits on a condition that only a
// lower-priority task can make true, as Scan::stop() waits for a callback on
// the radio task.
struct ConditionWaitState {
  Furble::Sim::SchedulerConditionVariable condition;
  std::mutex mutex;
  bool ready = false;
  std::mutex orderMutex;
  std::vector<int> order;
  std::atomic<bool> waiterDone {false};
  std::atomic<bool> notifierDone {false};
  std::atomic<int> woken {0};
};

void conditionWaiterTask(void *argument) {
  auto &state = *static_cast<ConditionWaitState *>(argument);
  {
    std::unique_lock<std::mutex> lock(state.mutex);
    state.condition.wait(lock, [&state]() { return state.ready; });
  }
  {
    const std::lock_guard<std::mutex> orderLock(state.orderMutex);
    state.order.push_back(2);
  }
  state.woken.fetch_add(1);
  state.waiterDone.store(true);
}

void conditionNotifierTask(void *argument) {
  auto &state = *static_cast<ConditionWaitState *>(argument);
  {
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.ready = true;
    state.condition.notify_all();
  }
  // Still this task's turn: a notify does not preempt the notifier.
  {
    const std::lock_guard<std::mutex> orderLock(state.orderMutex);
    state.order.push_back(1);
  }
  state.notifierDone.store(true);
}

struct TimedConditionWaitState {
  Furble::Sim::SchedulerConditionVariable condition;
  std::mutex mutex;
  bool ready = false;
  std::atomic<bool> outcome {false};
  std::atomic<bool> done {false};
};

void timedConditionWaiterTask(void *argument) {
  auto &state = *static_cast<TimedConditionWaitState *>(argument);
  bool outcome = false;
  {
    std::unique_lock<std::mutex> lock(state.mutex);
    outcome = state.condition.wait_for(lock, std::chrono::milliseconds(250),
                                       [&state]() { return state.ready; });
  }
  state.outcome.store(outcome);
  state.done.store(true);
}

}  // namespace

int main() {
  using namespace Furble::Sim;
  struct Cleanup {
    ~Cleanup() { furble_sim_reset_tasks(); }
  } cleanup;
  furble_sim_reset_tasks();
  setClockMillis(0);

  QueueHandle_t queue = xQueueCreate(4, sizeof(uint32_t));
  if (queue == nullptr) {
    return fail(__LINE__);
  }
  uint32_t value = 1;
  uint32_t received = 0;
  if (xQueueSend(queue, &value, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  value = 2;
  if (xQueueSend(queue, &value, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  value = 3;
  if (xQueueSendToFront(queue, &value, 0) != pdTRUE || xQueueReceive(queue, &received, 0) != pdTRUE
      || received != 3 || xQueueReceive(queue, &received, 0) != pdTRUE || received != 1) {
    return fail(__LINE__);
  }
  if (xQueueReset(queue) != pdTRUE || xQueueReceive(queue, &received, 0) != pdFALSE) {
    return fail(__LINE__);
  }

  DelayState delay;
  TaskHandle_t delayTask = nullptr;
  if (xTaskCreate(delayedTask, "worker", 0, &delay, 0, &delayTask) != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(delay.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(delayTask)) {
    return fail(__LINE__);
  }
  advanceClock(4);
  if (delay.completed.load()) {
    return fail(__LINE__);
  }
  advanceClock(1);
  if (!waitFor(delay.completed)) {
    return fail(__LINE__);
  }
  if (!delay.completed.load() || delay.completedAt.load() != 5) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  NotificationState notificationWake;
  TaskHandle_t notificationWakeTask = nullptr;
  if (xTaskCreate(notificationTask, "notification-wake", 0, &notificationWake, 0,
                  &notificationWakeTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(notificationWake.started) || !waitForBlocked(notificationWakeTask)) {
    return fail(__LINE__);
  }
  if (xTaskNotifyGive(notificationWakeTask) != pdTRUE) {
    return fail(__LINE__);
  }
  notificationWake.finished.wait();
  if (notificationWake.first.load() != 1 || notificationWake.caughtShutdown.load()) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  setClockMillis(0);
  NotificationState notificationTimeout;
  notificationTimeout.ticksToWait = 5;
  TaskHandle_t notificationTimeoutTask = nullptr;
  if (xTaskCreate(notificationTask, "notification-timeout", 0, &notificationTimeout, 0,
                  &notificationTimeoutTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(notificationTimeout.started) || !waitForBlocked(notificationTimeoutTask)) {
    return fail(__LINE__);
  }
  advanceClock(5);
  notificationTimeout.finished.wait();
  if (notificationTimeout.first.load() != 0 || notificationTimeout.caughtShutdown.load()) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A notification delivered after a deadline is released but before its
  // waiter resumes must still be consumed. Keep the scheduler turn in a
  // higher-priority host-blocked task to make that ordering deterministic.
  setClockMillis(0);
  NotificationState notificationRace;
  notificationRace.ticksToWait = 5;
  TaskHandle_t notificationRaceTask = nullptr;
  if (xTaskCreate(notificationTask, "notification-race", 0, &notificationRace, 0,
                  &notificationRaceTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(notificationRace.started) || !waitForBlocked(notificationRaceTask)) {
    return fail(__LINE__);
  }
  NotificationHoldState notificationHold;
  TaskHandle_t notificationHoldTaskHandle = nullptr;
  if (xTaskCreate(notificationHoldTask, "notification-hold", 0, &notificationHold, 1,
                  &notificationHoldTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  notificationHold.entered.wait();
  advanceClock(5);
  if (xTaskNotifyGive(notificationRaceTask) != pdTRUE) {
    notificationHold.release.signal();
    return fail(__LINE__);
  }
  notificationHold.release.signal();
  notificationRace.finished.wait();
  if (notificationRace.first.load() != 1 || notificationRace.caughtShutdown.load()) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  NotificationState notificationClear;
  TaskHandle_t notificationClearTask = nullptr;
  notificationClear.self = &notificationClearTask;
  notificationClear.clearCountOnExit = pdTRUE;
  if (xTaskCreate(selfNotifyingTask, "notification-clear", 0, &notificationClear, 0,
                  &notificationClearTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  notificationClear.finished.wait();
  if (notificationClear.first.load() != 3 || notificationClear.second.load() != 0
      || notificationClear.third.load() != 0) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  NotificationState notificationDecrement;
  TaskHandle_t notificationDecrementTask = nullptr;
  notificationDecrement.self = &notificationDecrementTask;
  notificationDecrement.clearCountOnExit = pdFALSE;
  if (xTaskCreate(selfNotifyingTask, "notification-decrement", 0, &notificationDecrement, 0,
                  &notificationDecrementTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  notificationDecrement.finished.wait();
  if (notificationDecrement.first.load() != 3 || notificationDecrement.second.load() != 2
      || notificationDecrement.third.load() != 1) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  NotificationState notificationShutdown;
  TaskHandle_t notificationShutdownTask = nullptr;
  if (xTaskCreate(notificationTask, "notification-shutdown", 0, &notificationShutdown, 0,
                  &notificationShutdownTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(notificationShutdown.started) || !waitForBlocked(notificationShutdownTask)) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  if (!notificationShutdown.caughtShutdown.load()
      || furble_sim_task_lifecycle(notificationShutdownTask) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  furble_sim_reset_tasks();

  setClockMillis(UINT32_MAX - 2U);
  DelayState wrapped;
  TaskHandle_t wrappedTask = nullptr;
  if (xTaskCreate(delayedTask, "wrapped", 0, &wrapped, 0, &wrappedTask) != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(wrapped.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(wrappedTask)) {
    return fail(__LINE__);
  }
  advanceClock(4);
  if (wrapped.completed.load()) {
    return fail(__LINE__);
  }
  advanceClock(1);
  if (!waitFor(wrapped.completed)) {
    return fail(__LINE__);
  }
  if (!wrapped.completed.load() || wrapped.completedAt.load() != 2) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A mutex unlock reserves ownership for one scheduler waiter before making
  // it runnable. The higher-priority waiter wins, a newcomer cannot barge, and
  // the scheduler never observes the native-wake gap as quiescent.
  SchedulerMutex schedulerMutex;
  schedulerMutex.lock();
  std::mutex mutexOrderMutex;
  std::vector<int> mutexOrder;
  MutexWaitState mutexLow {&schedulerMutex, &mutexOrderMutex, &mutexOrder, 10};
  MutexWaitState mutexHigh {&schedulerMutex, &mutexOrderMutex, &mutexOrder, 20};
  mutexHigh.release.store(false);
  TaskHandle_t mutexLowTask = nullptr;
  TaskHandle_t mutexHighTask = nullptr;
  if (xTaskCreate(mutexWaitTask, "mutex-low", 0, &mutexLow, kCompanionPriority, &mutexLowTask)
          != pdPASS
      || !waitForBlocked(mutexLowTask)
      || xTaskCreate(mutexWaitTask, "mutex-high", 0, &mutexHigh, kControlPriority, &mutexHighTask)
             != pdPASS
      || !waitForBlocked(mutexHighTask)) {
    return fail(__LINE__);
  }
  std::string mutexDump;
  // report_tasks() takes the scheduler lock with try_lock because it is also a
  // watchdog path. A loaded host can catch that lock held by the scheduler and
  // return the "unavailable" sentence, which is not evidence that the waiter
  // is missing. Retry for the real report instead of failing on one sample.
  const bool mutexReported = waitUntil("mutex waiter report", [&mutexDump]() {
    mutexDump.clear();
    furble_sim_report_tasks(mutexDump);
    return mutexDump.find("wait=mutex") != std::string::npos;
  });
  if (!mutexReported) {
    return fail(__LINE__);
  }
  schedulerMutex.unlock();
  // The selected waiter owns the reservation before it becomes runnable. A
  // try_lock in that native-wake gap must fail instead of starving it.
  if (schedulerMutex.try_lock()) {
    schedulerMutex.unlock();
    return fail(__LINE__);
  }
  if (furble_sim_task_blocked(mutexHighTask)) {
    return fail(__LINE__);
  }
  if (!waitFor(mutexHigh.acquired) || schedulerMutex.try_lock()) {
    return fail(__LINE__);
  }
  mutexHigh.release.store(true);
  if (!waitFor(mutexHigh.finished) || !waitFor(mutexLow.finished)) {
    return fail(__LINE__);
  }
  if (mutexOrder != std::vector<int> {20, 10}) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A condition wait is a scheduler block. The waiter stops being runnable,
  // so the lower-priority notifier gets the turn at once. With a plain
  // std::condition_variable the waiter kept the turn and never showed as
  // blocked, and only the 2 s host stall breaker let the notifier run.
  ConditionWaitState condition;
  TaskHandle_t conditionWaiter = nullptr;
  TaskHandle_t conditionNotifier = nullptr;
  if (xTaskCreate(conditionWaiterTask, "cond-waiter", 0, &condition, kControlPriority,
                  &conditionWaiter)
          != pdPASS
      || !waitForBlocked(conditionWaiter)) {
    return fail(__LINE__);
  }
  std::string conditionDump;
  const bool conditionReported = waitUntil("condition waiter report", [&conditionDump]() {
    conditionDump.clear();
    furble_sim_report_tasks(conditionDump);
    return conditionDump.find("wait=condition") != std::string::npos;
  });
  if (!conditionReported) {
    return fail(__LINE__);
  }
  const uint64_t conditionProgress = furble_sim_scheduler_progress();
  const auto conditionStart = std::chrono::steady_clock::now();
  if (xTaskCreate(conditionNotifierTask, "cond-notifier", 0, &condition, kGpsPriority,
                  &conditionNotifier)
          != pdPASS
      || !waitFor(condition.notifierDone) || !waitFor(condition.waiterDone)) {
    return fail(__LINE__);
  }
  // The handoff is a scheduler event, so it must finish far inside the 2 s
  // stall breaker bound that a plain condition variable needed.
  if (std::chrono::steady_clock::now() - conditionStart >= std::chrono::milliseconds(1000)) {
    return fail(__LINE__);
  }
  if (condition.order != std::vector<int> {1, 2}
      || furble_sim_scheduler_progress() == conditionProgress) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A notify made before the wait is not lost: the predicate is already true,
  // so the waiter returns without blocking. A notify with no waiter is a no-op.
  {
    ConditionWaitState early;
    {
      const std::lock_guard<std::mutex> lock(early.mutex);
      early.ready = true;
      early.condition.notify_all();
    }
    early.condition.notify_one();
    TaskHandle_t earlyWaiter = nullptr;
    if (xTaskCreate(conditionWaiterTask, "cond-early", 0, &early, kControlPriority, &earlyWaiter)
            != pdPASS
        || !waitFor(early.waiterDone) || early.woken.load() != 1) {
      return fail(__LINE__);
    }
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A timed condition wait is a scheduler block too, and its deadline is on
  // the simulator's virtual clock.
  {
    TimedConditionWaitState timed;
    const std::string expectedDeadline =
        "deadline_ms=" + std::to_string(Furble::Sim::clockMillis() + 250);
    TaskHandle_t timedWaiter = nullptr;
    if (xTaskCreate(timedConditionWaiterTask, "cond-timed", 0, &timed, kControlPriority,
                    &timedWaiter)
            != pdPASS
        || !waitForBlocked(timedWaiter)) {
      return fail(__LINE__);
    }
    std::string timedDump;
    const bool timedReported =
        waitUntil("timed condition report", [&timedDump, expectedDeadline]() {
          timedDump.clear();
          furble_sim_report_tasks(timedDump);
          return timedDump.find("wait=condition") != std::string::npos
                 && timedDump.find(expectedDeadline) != std::string::npos;
        });
    if (!timedReported) {
      return fail(__LINE__);
    }
    advanceClock(249);
    if (timed.done.load()) {
      return fail(__LINE__);
    }
    advanceClock(1);
    if (!waitFor(timed.done) || timed.outcome.load()) {
      return fail(__LINE__);
    }
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A notify before the deadline wakes the timed waiter and reports true.
  {
    TimedConditionWaitState notified;
    TaskHandle_t notifiedWaiter = nullptr;
    if (xTaskCreate(timedConditionWaiterTask, "cond-timed-notify", 0, &notified, kControlPriority,
                    &notifiedWaiter)
            != pdPASS
        || !waitForBlocked(notifiedWaiter)) {
      return fail(__LINE__);
    }
    {
      const std::lock_guard<std::mutex> lock(notified.mutex);
      notified.ready = true;
      notified.condition.notify_all();
    }
    if (!waitFor(notified.done) || !notified.outcome.load()) {
      return fail(__LINE__);
    }
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // Cancelling a waiter unwinds it and unlinks its record. A later notify_one
  // reaches the surviving waiter instead of the cancelled one.
  {
    ConditionWaitState cancel;
    TaskHandle_t cancelled = nullptr;
    TaskHandle_t survivor = nullptr;
    if (xTaskCreate(conditionWaiterTask, "cond-cancel", 0, &cancel, kControlPriority, &cancelled)
            != pdPASS
        || !waitForBlocked(cancelled)
        || xTaskCreate(conditionWaiterTask, "cond-survivor", 0, &cancel, kCompanionPriority,
                       &survivor)
               != pdPASS
        || !waitForBlocked(survivor)) {
      return fail(__LINE__);
    }
    vTaskDelete(cancelled);
    if (furble_sim_task_lifecycle(cancelled) != FURBLE_SIM_TASK_JOINED
        || cancel.woken.load() != 0) {
      return fail(__LINE__);
    }
    {
      const std::lock_guard<std::mutex> lock(cancel.mutex);
      cancel.ready = true;
      cancel.condition.notify_one();
    }
    if (!waitFor(cancel.waiterDone) || cancel.woken.load() != 1) {
      return fail(__LINE__);
    }
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A host thread that is not a scheduler task can wait too: a task's notify
  // releases it. A global stop cancels it by exception instead of returning
  // with the predicate false.
  {
    ConditionWaitState host;
    std::atomic<bool> hostReady {false};
    std::atomic<bool> hostStarted {false};
    std::thread hostThread([&]() {
      std::unique_lock<std::mutex> lock(host.mutex);
      hostStarted.store(true);
      host.condition.wait(lock, [&host]() { return host.ready; });
      hostReady.store(true);
    });
    TaskHandle_t hostNotifier = nullptr;
    if (!waitFor(hostStarted)
        || xTaskCreate(conditionNotifierTask, "cond-host-notifier", 0, &host, kGpsPriority,
                       &hostNotifier)
               != pdPASS
        || !waitFor(hostReady)) {
      hostThread.join();
      return fail(__LINE__);
    }
    hostThread.join();
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();
  {
    ConditionWaitState stopped;
    std::atomic<bool> stopStarted {false};
    std::atomic<bool> stopCancelled {false};
    std::thread stopThread([&]() {
      try {
        std::unique_lock<std::mutex> lock(stopped.mutex);
        stopStarted.store(true);
        stopped.condition.wait(lock, [&stopped]() { return stopped.ready; });
      } catch (const SchedulerStopped &) {
        stopCancelled.store(true);
      }
    });
    if (!waitFor(stopStarted)) {
      stopThread.join();
      return fail(__LINE__);
    }
    schedulerStop();
    const bool cancelledByStop = waitFor(stopCancelled);
    stopThread.join();
    schedulerReset();
    if (!cancelledByStop) {
      return fail(__LINE__);
    }
  }

  // Cancelling a registered waiter removes its stack record before the task
  // exits; the remaining waiter receives the next ownership reservation.
  schedulerMutex.lock();
  mutexOrder.clear();
  MutexWaitState mutexCancelled {&schedulerMutex, &mutexOrderMutex, &mutexOrder, 30};
  MutexWaitState mutexSurvivor {&schedulerMutex, &mutexOrderMutex, &mutexOrder, 40};
  TaskHandle_t mutexCancelledTask = nullptr;
  TaskHandle_t mutexSurvivorTask = nullptr;
  if (xTaskCreate(mutexWaitTask, "mutex-cancel", 0, &mutexCancelled, kControlPriority,
                  &mutexCancelledTask)
          != pdPASS
      || !waitForBlocked(mutexCancelledTask)
      || xTaskCreate(mutexWaitTask, "mutex-survivor", 0, &mutexSurvivor, kCompanionPriority,
                     &mutexSurvivorTask)
             != pdPASS
      || !waitForBlocked(mutexSurvivorTask)) {
    return fail(__LINE__);
  }
  vTaskDelete(mutexCancelledTask);
  schedulerMutex.unlock();
  if (!waitFor(mutexSurvivor.finished) || mutexOrder != std::vector<int> {40}) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A global stop cancels an unregistered host/UI waiter by exception; lock()
  // never returns successfully without owning the mutex.
  schedulerMutex.lock();
  std::atomic<bool> hostWaitStarted {false};
  std::atomic<bool> hostWaitCancelled {false};
  std::thread hostWaiter([&]() {
    hostWaitStarted.store(true);
    try {
      schedulerMutex.lock();
      schedulerMutex.unlock();
    } catch (const SchedulerStopped &) {
      hostWaitCancelled.store(true);
    }
  });
  if (!waitFor(hostWaitStarted)) {
    return fail(__LINE__);
  }
  schedulerStop();
  if (!waitFor(hostWaitCancelled)) {
    return fail(__LINE__);
  }
  schedulerMutex.unlock();
  hostWaiter.join();
  schedulerReset();

  // Runnable tasks at one virtual deadline are selected by FreeRTOS priority.
  // A higher-priority task may continue to run through zero-tick yields, while
  // equal-priority tasks rotate in deterministic creation order.
  setClockMillis(0);
  std::vector<int> priorityOrder;
  std::mutex priorityOrderMutex;
  PriorityTaskState highPriority {&priorityOrderMutex, &priorityOrder, 30, 3};
  PriorityTaskState lowPriority {&priorityOrderMutex, &priorityOrder, 10, 3};
  TaskHandle_t highPriorityTask = nullptr;
  TaskHandle_t lowPriorityTask = nullptr;
  if (xTaskCreate(priorityTask, "priority-high", 0, &highPriority, kControlPriority,
                  &highPriorityTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(highPriorityTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(priorityTask, "priority-low", 0, &lowPriority, kCompanionPriority,
                  &lowPriorityTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(lowPriorityTask)) {
    return fail(__LINE__);
  }
  if (furble_sim_task_priority(highPriorityTask) != kControlPriority
      || furble_sim_task_priority(lowPriorityTask) != kCompanionPriority
      || furble_sim_task_creation_order(highPriorityTask)
             >= furble_sim_task_creation_order(lowPriorityTask)) {
    return fail(__LINE__);
  }
  advanceClock(5);
  highPriority.finished.wait();
  lowPriority.finished.wait();
  const std::vector<int> expectedPriorityOrder {30, 31, 32, 10, 11, 12};
  if (priorityOrder != expectedPriorityOrder) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // A queue wake selects the highest-priority waiter, then the oldest waiter
  // among equal priorities. A single item must leave every other waiter
  // blocked until another item arrives.
  setClockMillis(0);
  std::vector<int> queueOrder;
  std::mutex queueOrderMutex;
  QueueHandle_t orderedQueue = xQueueCreate(3, sizeof(uint32_t));
  OrderedQueueWaitState orderedLow {orderedQueue, &queueOrderMutex, &queueOrder, 10};
  OrderedQueueWaitState orderedHighFirst {orderedQueue, &queueOrderMutex, &queueOrder, 20};
  OrderedQueueWaitState orderedHighSecond {orderedQueue, &queueOrderMutex, &queueOrder, 30};
  TaskHandle_t orderedLowTask = nullptr;
  TaskHandle_t orderedHighFirstTask = nullptr;
  TaskHandle_t orderedHighSecondTask = nullptr;
  if (orderedQueue == nullptr
      || xTaskCreate(orderedQueueWaitTask, "ordered-low", 0, &orderedLow, kCompanionPriority,
                     &orderedLowTask)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(orderedLowTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(orderedQueueWaitTask, "ordered-high-first", 0, &orderedHighFirst,
                  kControlPriority, &orderedHighFirstTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(orderedHighFirstTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(orderedQueueWaitTask, "ordered-high-second", 0, &orderedHighSecond,
                  kControlPriority, &orderedHighSecondTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(orderedHighSecondTask)) {
    return fail(__LINE__);
  }
  uint32_t queueValue = 1;
  if (xQueueSend(orderedQueue, &queueValue, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  orderedHighFirst.finished.wait();
  if (orderedLow.result.load() != pdFALSE || orderedHighSecond.result.load() != pdFALSE
      || !furble_sim_task_blocked(orderedLowTask)
      || !furble_sim_task_blocked(orderedHighSecondTask)) {
    return fail(__LINE__);
  }
  queueValue = 2;
  if (xQueueSend(orderedQueue, &queueValue, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  orderedHighSecond.finished.wait();
  queueValue = 3;
  if (xQueueSend(orderedQueue, &queueValue, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  orderedLow.finished.wait();
  if (queueOrder != std::vector<int> {20, 30, 10}) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();
  vQueueDelete(orderedQueue);

  // A send from a lower-priority task must yield at the queue boundary when it
  // wakes a higher-priority receiver. The sender resumes only after receipt.
  setClockMillis(0);
  queueOrder.clear();
  QueueHandle_t preemptQueue = xQueueCreate(1, sizeof(uint32_t));
  OrderedQueueWaitState preemptReceiver {preemptQueue, &queueOrderMutex, &queueOrder, 1};
  QueueSendPreemptState preemptSender {preemptQueue, &queueOrderMutex, &queueOrder};
  TaskHandle_t preemptReceiverTask = nullptr;
  TaskHandle_t preemptSenderTask = nullptr;
  // The receiver must be parked on the empty queue before the sender exists.
  // Creating both at once let the sender win the race and satisfy the receive
  // without the receiver ever blocking, so there was no boundary to yield at
  // and the ordering this checks was decided by the host scheduler.
  if (preemptQueue == nullptr
      || xTaskCreate(orderedQueueWaitTask, "preempt-receiver", 0, &preemptReceiver,
                     kControlPriority, &preemptReceiverTask)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(preemptReceiverTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(queueSendPreemptTask, "preempt-sender", 0, &preemptSender, kCompanionPriority,
                  &preemptSenderTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  preemptSender.finished.wait();
  preemptReceiver.finished.wait();
  if (queueOrder != std::vector<int> {1, 2}) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();
  vQueueDelete(preemptQueue);

  // Creating a higher-priority task from a modeled lower-priority task is a
  // scheduler boundary. The child must run before xTaskCreate returns.
  setClockMillis(0);
  queueOrder.clear();
  CreatePreemptState createPreempt {&queueOrderMutex, &queueOrder};
  TaskHandle_t createParentTaskHandle = nullptr;
  if (xTaskCreate(createPreemptParentTask, "create-parent", 0, &createPreempt, kCompanionPriority,
                  &createParentTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  createPreempt.finished.wait();
  if (queueOrder != std::vector<int> {1, 2} || !createPreempt.childSawPublishedHandle.load()) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  // Resetting a full queue wakes a blocked higher-priority sender. The sender
  // must preempt the lower-priority task at the reset boundary.
  setClockMillis(0);
  queueOrder.clear();
  QueueHandle_t resetQueue = xQueueCreate(1, sizeof(uint32_t));
  const uint32_t queuedValue = 1;
  if (resetQueue == nullptr || xQueueSend(resetQueue, &queuedValue, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  QueueResetPreemptSenderState resetSender {resetQueue, &queueOrderMutex, &queueOrder};
  QueueResetPreemptOwnerState resetOwner {resetQueue, &queueOrderMutex, &queueOrder};
  TaskHandle_t resetSenderTask = nullptr;
  TaskHandle_t resetOwnerTask = nullptr;
  if (xTaskCreate(queueResetPreemptSenderTask, "reset-sender", 0, &resetSender, kControlPriority,
                  &resetSenderTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(resetSenderTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(queueResetPreemptOwnerTask, "reset-owner", 0, &resetOwner, kCompanionPriority,
                  &resetOwnerTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  resetOwner.finished.wait();
  resetSender.finished.wait();
  if (queueOrder != std::vector<int> {1, 2}) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();
  vQueueDelete(resetQueue);

  // A timed receive latches a timeout at the exact deadline. An item sent
  // after that boundary must remain queued and cannot retroactively succeed.
  setClockMillis(0);
  QueueHandle_t deadlineQueue = xQueueCreate(1, sizeof(uint32_t));
  TimedQueueWaitState deadlineWait {deadlineQueue};
  TaskHandle_t deadlineTask = nullptr;
  if (deadlineQueue == nullptr
      || xTaskCreate(timedQueueWaitOnceTask, "deadline-receive", 0, &deadlineWait,
                     kCompanionPriority, &deadlineTask)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(deadlineTask)) {
    return fail(__LINE__);
  }
  advanceClock(5);
  deadlineWait.finished.wait();
  if (deadlineWait.result.load() != pdFALSE) {
    return fail(__LINE__);
  }
  queueValue = 9;
  if (xQueueSend(deadlineQueue, &queueValue, 0) != pdTRUE) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();
  vQueueDelete(deadlineQueue);

  // Queue deletion from a task owner wakes an active blocked user and waits
  // without holding the scheduler turn, so the final QueueUse can drain.
  setClockMillis(0);
  QueueHandle_t ownedQueue = xQueueCreate(1, sizeof(uint32_t));
  QueueWaitState ownedWait;
  WaitArgument ownedWaitArgument {&ownedWait, ownedQueue};
  QueueOwnerDeleteState ownerDelete {ownedQueue};
  TaskHandle_t ownedWaitTask = nullptr;
  TaskHandle_t ownerDeleteTaskHandle = nullptr;
  if (ownedQueue == nullptr
      || xTaskCreate(queueWaitTask, "owned-queue-wait", 0, &ownedWaitArgument, kCompanionPriority,
                     &ownedWaitTask)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(ownedWaitTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(queueOwnerDeleteTask, "owned-queue-delete", 0, &ownerDelete, kControlPriority,
                  &ownerDeleteTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  ownerDelete.finished.wait();
  if (!ownedWait.returned.load() || ownedWait.result.load() != pdFALSE) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  setClockMillis(0);
  priorityOrder.clear();
  PriorityTaskState firstEqual {&priorityOrderMutex, &priorityOrder, 100, 3};
  PriorityTaskState secondEqual {&priorityOrderMutex, &priorityOrder, 200, 3};
  TaskHandle_t firstEqualTask = nullptr;
  TaskHandle_t secondEqualTask = nullptr;
  if (xTaskCreate(priorityTask, "equal-first", 0, &firstEqual, kGpsPriority, &firstEqualTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(firstEqualTask)) {
    return fail(__LINE__);
  }
  if (xTaskCreate(priorityTask, "equal-second", 0, &secondEqual, kGpsPriority, &secondEqualTask)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(secondEqualTask)) {
    return fail(__LINE__);
  }
  advanceClock(5);
  firstEqual.finished.wait();
  secondEqual.finished.wait();
  const std::vector<int> expectedEqualOrder {100, 200, 101, 201, 102, 202};
  if (priorityOrder != expectedEqualOrder) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  setClockMillis(0);
  timerFired.store(false);
  const esp_timer_create_args_t timerArgs = {timerCallback, nullptr, ESP_TIMER_TASK,
                                             "scheduler-test", false};
  esp_timer_handle_t timer = nullptr;
  if (esp_timer_create(&timerArgs, &timer) != ESP_OK
      || esp_timer_start_once(timer, 5000) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClock(4);
  if (timerFired.load()) {
    return fail(__LINE__);
  }
  advanceClock(1);
  if (!waitFor(timerFired)) {
    return fail(__LINE__);
  }
  esp_timer_delete(timer);

  // The FreeRTOS tick remains millisecond based, but esp_timer deadlines are
  // microsecond based and must not be rounded by the scheduler clock API.
  setClockMicros(0);
  subMillisecondTimerFired.store(false);
  const esp_timer_create_args_t subMillisecondArgs = {subMillisecondTimerCallback, nullptr,
                                                      ESP_TIMER_TASK, "sub-ms", false};
  esp_timer_handle_t subMillisecondTimer = nullptr;
  if (esp_timer_create(&subMillisecondArgs, &subMillisecondTimer) != ESP_OK
      || esp_timer_start_once(subMillisecondTimer, 1500) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClockMicros(1499);
  if (subMillisecondTimerFired.load()) {
    return fail(__LINE__);
  }
  advanceClockMicros(1);
  if (!waitFor(subMillisecondTimerFired)) {
    return fail(__LINE__);
  }
  if (!subMillisecondTimerFired.load() || clockMicros() != 1500) {
    return fail(__LINE__);
  }
  esp_timer_delete(subMillisecondTimer);

  // The timer service callback and a task released at the same virtual tick
  // share the scheduler gate. The modeled timer-service priority wins before
  // the task runs, and the callback is never invoked concurrently.
  if (ESP_TASK_TIMER_PRIO != configMAX_PRIORITIES - 3 || ESP_TASK_TIMER_PRIO <= kControlPriority) {
    return fail(__LINE__);
  }
  setClockMillis(0);
  timerOrder.clear();
  subMillisecondTimerFired.store(false);
  TimerTaskState timerTaskState;
  TaskHandle_t timerOrderTaskHandle = nullptr;
  if (xTaskCreate(timerOrderTask, "timer-order-task", 0, &timerTaskState, kControlPriority,
                  &timerOrderTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(timerOrderTaskHandle)) {
    return fail(__LINE__);
  }
  esp_timer_handle_t orderedTimer = nullptr;
  const esp_timer_create_args_t orderedTimerArgs = {subMillisecondTimerCallback, nullptr,
                                                    ESP_TIMER_TASK, "timer-order", false};
  if (esp_timer_create(&orderedTimerArgs, &orderedTimer) != ESP_OK
      || esp_timer_start_once(orderedTimer, 5000) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClock(5);
  if (!waitFor(subMillisecondTimerFired)) {
    return fail(__LINE__);
  }
  timerTaskState.finished.wait();
  if (timerOrder != std::vector<int> {1, 2}) {
    return fail(__LINE__);
  }
  esp_timer_delete(orderedTimer);
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  esp_timer_handle_t stateTimer = nullptr;
  if (esp_timer_create(&timerArgs, &stateTimer) != ESP_OK
      || esp_timer_start_once(stateTimer, 10000) != ESP_OK
      || esp_timer_start_once(stateTimer, 10000) != ESP_ERR_INVALID_STATE
      || esp_timer_delete(stateTimer) != ESP_ERR_INVALID_STATE
      || esp_timer_stop(stateTimer) != ESP_OK || esp_timer_stop(stateTimer) != ESP_ERR_INVALID_STATE
      || esp_timer_delete(stateTimer) != ESP_OK) {
    return fail(__LINE__);
  }

  cancelledTimerFired.store(false);
  timerCancellationResult.store(0);
  const esp_timer_create_args_t cancellingArgs = {cancellingTimerCallback, nullptr, ESP_TIMER_TASK,
                                                  "timer-canceller", false};
  const esp_timer_create_args_t cancelledArgs = {cancelledTimerCallback, nullptr, ESP_TIMER_TASK,
                                                 "timer-cancelled", false};
  if (esp_timer_create(&cancellingArgs, &cancellingTimer) != ESP_OK
      || esp_timer_create(&cancelledArgs, &cancellableTimer) != ESP_OK
      || esp_timer_start_once(cancellingTimer, 5000) != ESP_OK
      || esp_timer_start_once(cancellableTimer, 5000) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClock(5);
  if (!waitUntil("timer cancellation result",
                 []() { return timerCancellationResult.load() != 0; })) {
    return fail(__LINE__);
  }
  if (timerCancellationResult.load() != 1 || cancelledTimerFired.load()) {
    return fail(__LINE__);
  }

  // Owner teardown may free a timer callback argument only after the single
  // dispatcher has joined. Prove stop waits for an in-flight callback instead
  // of returning while that callback can still access owner state.
  const esp_timer_create_args_t blockingArgs = {blockingTimerCallback, nullptr, ESP_TIMER_TASK,
                                                "timer-quiescence", false};
  esp_timer_handle_t blockingTimer = nullptr;
  blockingTimerStarted.store(false);
  blockingTimerRelease.store(false);
  blockingTimerFinished.store(false);
  timerStopStarted.store(false);
  timerStopReturned.store(false);
  if (esp_timer_create(&blockingArgs, &blockingTimer) != ESP_OK
      || esp_timer_start_once(blockingTimer, 1000) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClock(1);
  if (!waitFor(blockingTimerStarted)) {
    return fail(__LINE__);
  }
  std::thread timerStopper([]() {
    timerStopStarted.store(true);
    furble_sim_stop_all_timers();
    timerStopReturned.store(true);
  });
  if (!waitFor(timerStopStarted)) {
    return fail(__LINE__);
  }
  // A one-sided probe: give furble_sim_stop_all_timers() a fixed window to
  // return early while the callback is still blocked. There is nothing to wait
  // for here, because the correct behaviour is that nothing happens, so this
  // cannot be turned into an event wait. It cannot flake either: a window that
  // is too short on a loaded host misses a violation, it never invents one.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const bool returnedBeforeCallback = timerStopReturned.load();
  blockingTimerRelease.store(true);
  timerStopper.join();
  if (returnedBeforeCallback || !blockingTimerFinished.load() || !timerStopReturned.load()
      || esp_timer_delete(blockingTimer) != ESP_OK) {
    return fail(__LINE__);
  }

  esp_timer_handle_t stoppedTimer = nullptr;
  if (esp_timer_create(&timerArgs, &stoppedTimer) != ESP_OK) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  if (esp_timer_start_once(stoppedTimer, 1000) != ESP_FAIL) {
    return fail(__LINE__);
  }
  furble_sim_reset_tasks();
  timerFired.store(false);
  if (esp_timer_start_once(stoppedTimer, 1000) != ESP_OK) {
    return fail(__LINE__);
  }
  advanceClock(1);
  if (!waitFor(timerFired)) {
    return fail(__LINE__);
  }
  esp_timer_delete(stoppedTimer);

  QueueWaitState deleted;
  QueueHandle_t deletedQueue = xQueueCreate(1, sizeof(uint32_t));
  WaitArgument deletedArgument {&deleted, deletedQueue};
  TaskHandle_t deletedTask = nullptr;
  if (deletedQueue == nullptr
      || xTaskCreate(queueWaitTask, "queue-delete", 0, &deletedArgument, 0, &deletedTask)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(deleted.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(deletedTask)) {
    return fail(__LINE__);
  }
  vQueueDelete(deletedQueue);
  if (!waitFor(deleted.returned)) {
    return fail(__LINE__);
  }
  if (!deleted.returned.load() || deleted.result.load() != pdFALSE) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  furble_sim_reset_tasks();

  requestedExit.store(-1);
  requestExit(0);
  ThrowingTaskState throwing;
  TaskHandle_t throwingTaskHandle = nullptr;
  if (xTaskCreate(throwingTask, "throwing", 0, &throwing, 0, &throwingTaskHandle) != pdPASS) {
    return fail(__LINE__);
  }
  throwing.entered.wait();
  vTaskDelete(throwingTaskHandle);
  if (requestedExit.load() != 1 || !furble_sim_shutdown_requested()) {
    return fail(__LINE__);
  }
  furble_sim_reset_tasks();

  // An external delete wakes a task blocked in a finite virtual delay and
  // waits for its worker to finish before returning.
  BlockingDelayState blockingDelay;
  TaskHandle_t blockingDelayTaskHandle = nullptr;
  if (xTaskCreate(blockingDelayTask, "delete-delay", 0, &blockingDelay, 0, &blockingDelayTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  blockingDelay.entered.wait();
  if (!waitForBlocked(blockingDelayTaskHandle)) {
    return fail(__LINE__);
  }
  TestEvent delayDeleteEntered;
  std::atomic<bool> delayDeleteReturned {false};
  std::thread delayDeleter([&]() {
    delayDeleteEntered.signal();
    vTaskDelete(blockingDelayTaskHandle);
    delayDeleteReturned.store(true);
  });
  delayDeleteEntered.wait();
  delayDeleter.join();
  if (!delayDeleteReturned.load() || furble_sim_task_blocked(blockingDelayTaskHandle)
      || furble_sim_task_lifecycle(blockingDelayTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }

  // The same quiescence contract applies to a finite queue receive.
  QueueWaitState finiteQueueWait;
  QueueHandle_t finiteQueue = xQueueCreate(1, sizeof(uint32_t));
  TimedWaitArgument finiteQueueArgument {&finiteQueueWait, finiteQueue, 60000};
  TaskHandle_t finiteQueueTaskHandle = nullptr;
  if (finiteQueue == nullptr
      || xTaskCreate(timedQueueWaitTask, "delete-finite-queue", 0, &finiteQueueArgument, 0,
                     &finiteQueueTaskHandle)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(finiteQueueWait.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(finiteQueueTaskHandle)) {
    return fail(__LINE__);
  }
  TestEvent finiteDeleteEntered;
  std::atomic<bool> finiteDeleteReturned {false};
  std::thread finiteDeleter([&]() {
    finiteDeleteEntered.signal();
    vTaskDelete(finiteQueueTaskHandle);
    finiteDeleteReturned.store(true);
  });
  finiteDeleteEntered.wait();
  finiteDeleter.join();
  if (!finiteDeleteReturned.load() || finiteQueueWait.returned.load()
      || furble_sim_task_lifecycle(finiteQueueTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  vQueueDelete(finiteQueue);

  // A portMAX_DELAY queue receive must also be interrupted by external delete.
  QueueWaitState maxQueueWait;
  QueueHandle_t maxQueue = xQueueCreate(1, sizeof(uint32_t));
  WaitArgument maxQueueArgument {&maxQueueWait, maxQueue};
  TaskHandle_t maxQueueTaskHandle = nullptr;
  if (maxQueue == nullptr
      || xTaskCreate(queueWaitTask, "delete-max-queue", 0, &maxQueueArgument, 0,
                     &maxQueueTaskHandle)
             != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(maxQueueWait.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(maxQueueTaskHandle)) {
    return fail(__LINE__);
  }
  TestEvent maxDeleteEntered;
  std::atomic<bool> maxDeleteReturned {false};
  std::thread maxDeleter([&]() {
    maxDeleteEntered.signal();
    vTaskDelete(maxQueueTaskHandle);
    maxDeleteReturned.store(true);
  });
  maxDeleteEntered.wait();
  maxDeleter.join();
  if (!maxDeleteReturned.load() || maxQueueWait.returned.load()
      || furble_sim_task_lifecycle(maxQueueTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  vQueueDelete(maxQueue);

  // A naturally finished task remains joinable until an external delete claims
  // its join.
  TestEvent naturallyFinished;
  struct NaturalTaskState {
    TestEvent *finished;
  } naturalState {&naturallyFinished};
  auto naturalTask = [](void *argument) {
    auto &state = *static_cast<NaturalTaskState *>(argument);
    state.finished->signal();
  };
  TaskHandle_t naturalTaskHandle = nullptr;
  if (xTaskCreate(naturalTask, "natural-finish", 0, &naturalState, 0, &naturalTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  naturallyFinished.wait();
  if (!waitForLifecycle(naturalTaskHandle, FURBLE_SIM_TASK_FINISHED)) {
    return fail(__LINE__);
  }
  vTaskDelete(naturalTaskHandle);
  if (furble_sim_task_lifecycle(naturalTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }

  // Deleting another task requests cooperative unwind, then waits until the
  // target is quiescent before claiming its join. The entry event and held
  // target gate make the wait observable without a timing assumption.
  DeleteOtherState deleteOther;
  TaskHandle_t deleteOtherTaskHandle = nullptr;
  if (xTaskCreate(deleteOtherTask, "delete-other", 0, &deleteOther, 0, &deleteOtherTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  deleteOther.entered.wait();
  TestEvent deleteOtherEntered;
  std::atomic<bool> deleteOtherReturned {false};
  std::thread deleteOtherCaller([&]() {
    deleteOtherEntered.signal();
    vTaskDelete(deleteOtherTaskHandle);
    deleteOtherReturned.store(true);
  });
  deleteOtherEntered.wait();
  const bool deleteOtherStopRequested =
      waitForLifecycle(deleteOtherTaskHandle, FURBLE_SIM_TASK_STOP_REQUESTED);
  const bool deleteOtherJoinWaiter = waitForJoinWaiters(deleteOtherTaskHandle, 1);
  if (!deleteOtherStopRequested || !deleteOtherJoinWaiter || deleteOtherReturned.load()
      || furble_sim_task_join_claimed(deleteOtherTaskHandle)) {
    deleteOther.release.signal();
    deleteOther.finish.signal();
    deleteOtherCaller.join();
    return fail(__LINE__);
  }
  deleteOther.release.signal();
  deleteOther.quiesced.wait();
  if (deleteOtherReturned.load()
      || furble_sim_task_lifecycle(deleteOtherTaskHandle) != FURBLE_SIM_TASK_STOP_REQUESTED) {
    deleteOther.finish.signal();
    deleteOtherCaller.join();
    return fail(__LINE__);
  }
  deleteOther.finish.signal();
  deleteOtherCaller.join();
  if (!deleteOther.exited.load() || !deleteOtherReturned.load()
      || !furble_sim_task_join_claimed(deleteOtherTaskHandle)
      || furble_sim_task_lifecycle(deleteOtherTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  furble_sim_reset_tasks();
  vTaskDelete(deleteOtherTaskHandle);
  if (!deleteOther.exited.load() || !deleteOtherReturned.load()) {
    return fail(__LINE__);
  }

  // The caller-owned task argument is destroyed only after vTaskDelete has
  // returned. The target performs its final access before a second gate lets
  // it return, so a later access cannot race argument destruction.
  auto ownedArgument = std::make_unique<OwnedArgumentState>();
  TaskHandle_t ownedArgumentTaskHandle = nullptr;
  if (xTaskCreate(ownedArgumentTask, "owned-argument", 0, ownedArgument.get(), 0,
                  &ownedArgumentTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  ownedArgument->entered.wait();
  TestEvent ownedDeleteEntered;
  std::atomic<bool> ownedDeleteReturned {false};
  std::thread ownedDeleter([&]() {
    ownedDeleteEntered.signal();
    vTaskDelete(ownedArgumentTaskHandle);
    ownedDeleteReturned.store(true);
  });
  ownedDeleteEntered.wait();
  const bool ownedStopRequested =
      waitForLifecycle(ownedArgumentTaskHandle, FURBLE_SIM_TASK_STOP_REQUESTED);
  const bool ownedJoinWaiter = waitForJoinWaiters(ownedArgumentTaskHandle, 1);
  if (!ownedStopRequested || !ownedJoinWaiter || ownedDeleteReturned.load()
      || furble_sim_task_join_claimed(ownedArgumentTaskHandle)) {
    ownedArgument->release.signal();
    ownedArgument->finish.signal();
    ownedDeleter.join();
    return fail(__LINE__);
  }
  ownedArgument->release.signal();
  ownedArgument->accessed.wait();
  if (ownedDeleteReturned.load()) {
    ownedArgument->finish.signal();
    ownedDeleter.join();
    return fail(__LINE__);
  }
  const bool ownedStillStopRequested =
      waitForLifecycle(ownedArgumentTaskHandle, FURBLE_SIM_TASK_STOP_REQUESTED);
  const bool ownedStillHasJoinWaiter = waitForJoinWaiters(ownedArgumentTaskHandle, 1);
  if (!ownedStillStopRequested || !ownedStillHasJoinWaiter
      || furble_sim_task_join_claimed(ownedArgumentTaskHandle)) {
    ownedArgument->finish.signal();
    ownedDeleter.join();
    return fail(__LINE__);
  }
  ownedArgument->finish.signal();
  ownedDeleter.join();
  const bool accessedAfterDestroy = ownedArgument->accessedAfterDestroy.load();
  if (!ownedDeleteReturned.load() || accessedAfterDestroy
      || !furble_sim_task_join_claimed(ownedArgumentTaskHandle)
      || furble_sim_task_lifecycle(ownedArgumentTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  ownedArgument.reset();

  // A task deleting itself unwinds at the task boundary. It never attempts to
  // join its own std::thread.
  SelfDeleteState selfDelete;
  TaskHandle_t selfDeleteTaskHandle = nullptr;
  if (xTaskCreate(selfDeleteTask, "self-delete", 0, &selfDelete, 0, &selfDeleteTaskHandle)
      != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(selfDelete.started)) {
    return fail(__LINE__);
  }
  vTaskDelete(selfDeleteTaskHandle);
  if (selfDelete.returnedFromDelete.load()
      || furble_sim_task_lifecycle(selfDeleteTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }
  furble_sim_reset_tasks();
  vTaskDelete(selfDeleteTaskHandle);
  if (furble_sim_task_lifecycle(selfDeleteTaskHandle) != FURBLE_SIM_TASK_JOINED) {
    return fail(__LINE__);
  }

  // Repeat a barrier-controlled race between delete-other and global stop.
  // Both callers are held at the target gate until each has entered its wait.
  for (unsigned int iteration = 0; iteration < 8; ++iteration) {
    furble_sim_reset_tasks();
    StopRaceState stopRace;
    TaskHandle_t stopRaceTaskHandle = nullptr;
    if (xTaskCreate(stopRaceTask, "stop-race", 0, &stopRace, 0, &stopRaceTaskHandle) != pdPASS) {
      return fail(__LINE__);
    }
    stopRace.entered.wait();
    TestBarrier callers {2};
    TestEvent deleteEntered;
    TestEvent stopEntered;
    std::atomic<bool> deleteReturned {false};
    std::atomic<bool> stopReturned {false};
    std::thread stopRaceDelete([&]() {
      callers.arriveAndWait();
      deleteEntered.signal();
      vTaskDelete(stopRaceTaskHandle);
      deleteReturned.store(true);
    });
    std::thread stopRaceStopper([&]() {
      callers.arriveAndWait();
      stopEntered.signal();
      furble_sim_stop_all_tasks();
      stopReturned.store(true);
    });
    callers.waitForAll();
    callers.open();
    deleteEntered.wait();
    stopEntered.wait();
    const bool stopRaceStopRequested =
        waitForLifecycle(stopRaceTaskHandle, FURBLE_SIM_TASK_STOP_REQUESTED);
    const bool stopRaceJoinWaiters = waitForJoinWaiters(stopRaceTaskHandle, 2);
    if (!stopRaceStopRequested || !stopRaceJoinWaiters || deleteReturned.load()
        || stopReturned.load() || furble_sim_task_join_claimed(stopRaceTaskHandle)) {
      stopRace.release.signal();
      stopRace.finish.signal();
      stopRaceDelete.join();
      stopRaceStopper.join();
      return fail(__LINE__);
    }
    stopRace.release.signal();
    stopRace.quiesced.wait();
    if (deleteReturned.load() || stopReturned.load()
        || furble_sim_task_lifecycle(stopRaceTaskHandle) != FURBLE_SIM_TASK_STOP_REQUESTED) {
      stopRace.finish.signal();
      stopRaceDelete.join();
      stopRaceStopper.join();
      return fail(__LINE__);
    }
    stopRace.finish.signal();
    stopRaceDelete.join();
    stopRaceStopper.join();
    if (!deleteReturned.load() || !stopReturned.load()
        || !furble_sim_task_join_claimed(stopRaceTaskHandle)
        || furble_sim_task_lifecycle(stopRaceTaskHandle) != FURBLE_SIM_TASK_JOINED) {
      return fail(__LINE__);
    }
  }
  furble_sim_reset_tasks();

  QueueWaitState shutdown;
  QueueHandle_t shutdownQueue = xQueueCreate(1, sizeof(uint32_t));
  if (shutdownQueue == nullptr) {
    return fail(__LINE__);
  }
  // Use a task-local queue argument while retaining the state for assertions.
  WaitArgument waitArgument {&shutdown, shutdownQueue};
  TaskHandle_t shutdownTask = nullptr;
  if (xTaskCreate(queueWaitTask, "queue-wait", 0, &waitArgument, 0, &shutdownTask) != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(shutdown.started)) {
    return fail(__LINE__);
  }
  if (!shutdown.started.load()) {
    return 1;
  }
  if (!waitForBlocked(shutdownTask)) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  if (shutdown.returned.load() || !furble_sim_shutdown_requested()) {
    return 1;
  }

  vQueueDelete(shutdownQueue);

  furble_sim_reset_tasks();
  LoopWaitState looping;
  looping.queue = xQueueCreate(1, sizeof(uint32_t));
  TaskHandle_t loopingTask = nullptr;
  if (looping.queue == nullptr
      || xTaskCreate(loopingQueueWaitTask, "queue-loop", 0, &looping, 0, &loopingTask) != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(looping.started)) {
    return fail(__LINE__);
  }
  if (!waitForBlocked(loopingTask)) {
    return fail(__LINE__);
  }
  if (!looping.started.load() || !furble_sim_task_blocked(loopingTask)) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();
  if (looping.falseReturns.load() != 0) {
    return fail(__LINE__);
  }
  vQueueDelete(looping.queue);

  furble_sim_reset_tasks();
  YieldState yielding;
  if (xTaskCreate(yieldingTask, "yield-loop", 0, &yielding, 0, nullptr) != pdPASS) {
    return fail(__LINE__);
  }
  if (!waitFor(yielding.started)) {
    return fail(__LINE__);
  }
  furble_sim_stop_all_tasks();

  vQueueDelete(queue);
  furble_sim_reset_tasks();
  return 0;
}
