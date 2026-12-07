// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include "a2a/core/async_operation.h"

#if defined(A2A_ENABLE_BENCHMARK_SUPPORT)
#include <algorithm>

#include "async_operation_benchmark.h"
#endif
#include <array>
#include <cstddef>
#include <deque>
#include <exception>
#include <map>
#include <thread>
#include <unordered_map>
#include <vector>

namespace a2a::core {
namespace {
constexpr std::size_t kCompletionWorkers = 4;
constexpr std::size_t kMaximumOperations = 4096;
constexpr const char* kCancelledMessage = "async call cancelled";
constexpr const char* kShutdown = "async client shut down";
constexpr const char* kDeadline = "async call deadline exceeded";
constexpr const char* kRuntimeUnavailable = "async completion runtime is unavailable";
constexpr const char* kOverloaded = "async operation capacity exceeded";
constexpr auto kCancellationCode = AsyncHandle::kCancelled;
constexpr auto kDeadlineCode = AsyncHandle::kDeadlineExceeded;
thread_local bool g_completion_worker = false;
thread_local std::size_t g_callback_depth = 0;
thread_local std::size_t g_initiation_depth = 0;
using Clock = std::chrono::steady_clock;

void InvokeCallback(const std::function<void()>& callback) noexcept {
  try {
    callback();
  } catch (...) {
    // Contain application/cancellation exceptions while preserving cleanup.
    return;
  }
}

class CompletionRuntime final : private NonCopyableOrMovable {
 public:
  CompletionRuntime() = default;
  void StartThreads() {
    try {
      for (auto& worker : workers_) {
        worker = std::thread([this] { Run(); });
      }
      timer_ = std::thread([this] { RunTimer(); });
    } catch (...) {
      Stop();
      throw;
    }
  }
  ~CompletionRuntime() { Stop(); }

#if defined(A2A_ENABLE_BENCHMARK_SUPPORT)
  void IncreaseOperationCapacity(std::size_t capacity) {
    std::lock_guard lock(operations_mutex_);
    operation_capacity_ = std::max(capacity, operation_capacity_);
  }
#endif

  bool Admit(const std::shared_ptr<async_detail::Operation>& operation, std::chrono::milliseconds timeout) {
    std::call_once(started_, [this] {
      try {
        StartThreads();
      } catch (...) {
        startup_error_ = std::current_exception();
      }
    });
    if (startup_error_) {
      std::rethrow_exception(startup_error_);
    }
    std::lock_guard lock(operations_mutex_);
    if (operations_.size() >= operation_capacity_) {
      return false;
    }
    const auto now = Clock::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    const auto expires =
        timeout <= std::chrono::milliseconds::zero() || timeout >= maximum ? Clock::time_point::max() : now + timeout;
    auto deadline = deadlines_.emplace(expires, operation);
    try {
      operations_.emplace(operation.get(), deadline);
    } catch (...) {
      // Rejected admission must not leave a timer that can deliver a callback.
      deadlines_.erase(deadline);
      throw;
    }
    if (expires < timer_deadline_) {
      deadlines_changed_.notify_one();
    }
    return true;
  }
  void Submit(std::function<void()> task) {
    {
      std::lock_guard lock(tasks_mutex_);
      tasks_.push_back(std::move(task));
    }
    tasks_available_.notify_one();
  }
  void Release(async_detail::Operation* operation) {
    std::lock_guard lock(operations_mutex_);
    const auto found = operations_.find(operation);
    if (found != operations_.end()) {
      deadlines_.erase(found->second);
      operations_.erase(found);
    }
  }

 private:
  void Stop() {
    {
      std::scoped_lock lock(operations_mutex_, tasks_mutex_);
      stopping_ = true;
    }
    tasks_available_.notify_all();
    deadlines_changed_.notify_all();
    if (timer_.joinable()) {
      timer_.join();
    }
    for (auto& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }
  void Run() {
    g_completion_worker = true;
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock lock(tasks_mutex_);
        tasks_available_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
        if (tasks_.empty() && stopping_) {
          return;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task();
    }
  }
  void RunTimer() {
    std::unique_lock lock(operations_mutex_);
    while (!stopping_) {
      // max() also marks expired calls awaiting callback cleanup. Converting it
      // to a system-clock timed wait can overflow on older standard libraries.
      if (deadlines_.empty() || deadlines_.begin()->first == Clock::time_point::max()) {
        timer_deadline_ = Clock::time_point::max();
        deadlines_changed_.wait(lock);
      } else if (deadlines_.begin()->first > Clock::now()) {
        timer_deadline_ = deadlines_.begin()->first;
        deadlines_changed_.wait_until(lock, timer_deadline_);
      } else {
        auto node = deadlines_.extract(deadlines_.begin());
        const auto operation = node.mapped();
        // Keep an inert deadline entry until the callback releases admission.
        // Reuse the admitted node so expiry needs no replacement allocation.
        node.key() = Clock::time_point::max();
        const auto deadline = deadlines_.insert(std::move(node));
        operations_.at(operation.get()) = deadline;
        lock.unlock();
        operation->Cancel(Error::Network(kDeadline).WithProtocolCode(kDeadlineCode));
        lock.lock();
      }
    }
  }
  std::once_flag started_;
  std::exception_ptr startup_error_;
  std::mutex tasks_mutex_;
  std::condition_variable tasks_available_;
  std::deque<std::function<void()>> tasks_;
  std::mutex operations_mutex_;
  std::condition_variable deadlines_changed_;
  std::multimap<Clock::time_point, std::shared_ptr<async_detail::Operation>> deadlines_;
  Clock::time_point timer_deadline_ = Clock::time_point::max();
  std::unordered_map<async_detail::Operation*, decltype(deadlines_)::iterator> operations_;
  std::array<std::thread, kCompletionWorkers> workers_;
  std::thread timer_;
  bool stopping_ = false;
#if defined(A2A_ENABLE_BENCHMARK_SUPPORT)
  std::size_t operation_capacity_ = kMaximumOperations;
#else
  static constexpr std::size_t operation_capacity_ = kMaximumOperations;
#endif
};
CompletionRuntime& Runtime() {
  static CompletionRuntime runtime;
  return runtime;
}
}  // namespace

namespace async_detail {
#if defined(A2A_ENABLE_BENCHMARK_SUPPORT)
void IncreaseOperationCapacityForBenchmark(std::size_t capacity) { Runtime().IncreaseOperationCapacity(capacity); }
#endif

InitiationScope::InitiationScope() noexcept { ++g_initiation_depth; }
InitiationScope::~InitiationScope() { --g_initiation_depth; }
void EnterCallback() noexcept { ++g_callback_depth; }
void LeaveCallback() noexcept { --g_callback_depth; }
bool IsCallbackThread() noexcept { return g_completion_worker || g_callback_depth != 0U; }

struct ScopeState final {
  std::mutex mutex;
  std::condition_variable finished;
  std::unordered_map<Operation*, std::shared_ptr<Operation>> operations;
  bool closed = false;
};

bool Operation::Claim() {
  std::lock_guard lock(mutex_);
  if (state_ != State::kActive) {
    return false;
  }
  state_ = State::kCompleted;
  cancel_ = {};
  return true;
}
void Operation::Dispatch(std::function<void()> callback, CompletionDelivery delivery) {
  auto deliver = [self = shared_from_this(), callback = std::move(callback)] {
    InvokeCallback(callback);
    if (auto scope = self->owner.lock()) {
      {
        std::lock_guard lock(scope->mutex);
        scope->operations.erase(self.get());
      }
      scope->finished.notify_all();
    }
    Runtime().Release(self.get());
    {
      std::lock_guard lock(self->mutex_);
      self->callback_finished_ = true;
    }
    self->finished_.notify_all();
  };
  if (delivery == CompletionDelivery::kContinuation && g_completion_worker && g_initiation_depth == 0U) {
    deliver();
  } else {
    Runtime().Submit(std::move(deliver));
  }
}
void Operation::Cancel(Error error) {
  std::function<void()> cancel;
  {
    std::lock_guard lock(mutex_);
    if (state_ != State::kActive) {
      return;
    }
    state_ = State::kCancelled;
    cancel = std::move(cancel_);
  }
  DispatchCancellation(std::move(error));
  if (cancel) {
    InvokeCallback(cancel);
  }
}
void Operation::RegisterCancellation(const std::function<void()>& cancel) {
  bool invoke = false;
  {
    std::lock_guard lock(mutex_);
    invoke = state_ == State::kCancelled;
    if (state_ == State::kActive) {
      cancel_ = cancel;
    }
  }
  if (invoke && cancel) {
    InvokeCallback(cancel);
  }
}
bool Operation::IsActive() const {
  std::lock_guard lock(mutex_);
  return state_ == State::kActive;
}
void Operation::Wait() const {
  if (IsCallbackThread()) {
    return;
  }
  std::unique_lock lock(mutex_);
  finished_.wait(lock, [this] { return callback_finished_; });
}
}  // namespace async_detail

void AsyncHandle::Cancel() const {
  if (state_) {
    state_->Cancel(Error::Network(kCancelledMessage).WithProtocolCode(kCancellationCode));
  }
}
AsyncScope::AsyncScope() : state_(std::make_shared<async_detail::ScopeState>()) { (void)Runtime(); }
AsyncScope::~AsyncScope() { Shutdown(); }
Result<void> AsyncScope::Admit(const std::shared_ptr<async_detail::Operation>& operation,
                               std::chrono::milliseconds timeout) const {
  std::lock_guard lock(state_->mutex);
  if (state_->closed) {
    return Error::Network(kShutdown).WithProtocolCode(kCancellationCode);
  }
  operation->owner = state_;
  state_->operations.emplace(operation.get(), operation);
  try {
    if (!Runtime().Admit(operation, timeout)) {
      state_->operations.erase(operation.get());
      return Error::Network(kOverloaded);
    }
  } catch (...) {
    state_->operations.erase(operation.get());
    return Error::Internal(kRuntimeUnavailable);
  }
  if (timeout <= std::chrono::milliseconds::zero()) {
    operation->Cancel(Error::Network(kDeadline).WithProtocolCode(kDeadlineCode));
  }
  return {};
}
void AsyncScope::Shutdown() const {
  if (!state_) {
    return;
  }
  std::vector<std::shared_ptr<async_detail::Operation>> operations;
  {
    std::lock_guard lock(state_->mutex);
    state_->closed = true;
    operations.reserve(state_->operations.size());
    for (const auto& [key, operation] : state_->operations) {
      (void)key;
      operations.push_back(operation);
    }
  }
  for (const auto& operation : operations) {
    operation->Cancel(Error::Network(kShutdown).WithProtocolCode(kCancellationCode));
  }
  if (!async_detail::IsCallbackThread()) {
    std::unique_lock lock(state_->mutex);
    state_->finished.wait(lock, [this] { return state_->operations.empty(); });
  }
}
}  // namespace a2a::core
