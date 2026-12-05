// SPDX-License-Identifier: Apache-2.0

#include "scalability_measurement.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#if defined(__linux__)
#include <ctime>
#endif
#include <utility>
#include <vector>

#include "a2a/client/async_client.h"
#include "a2a/core/http_constants.h"

namespace a2a::tests::performance {
namespace {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
constexpr auto kGrpcOverload = "8";
constexpr auto kGrpcDeadline = "4";
constexpr auto kGrpcThreadpoolExhausted = "Server Threadpool Exhausted";
constexpr auto kResourceUnavailable = "Resource temporarily unavailable";
constexpr auto kTooManyFiles = "Too many open files";
constexpr auto kOutOfMemory = "Cannot allocate memory";
constexpr auto kDispatcherAdmission = "Async dispatcher capacity exceeded";
constexpr auto kDispatcherPending = "Async dispatcher coroutine capacity exceeded";
constexpr auto kAsyncOperationCapacity = "async operation capacity exceeded";
constexpr auto kHttpClientCapacity = "HTTP async request capacity exceeded";
constexpr std::size_t kMaxErrorSamples = 8;
constexpr int kMaxAttempts = std::numeric_limits<int>::max();

enum class NoticeKind : std::uint8_t { kFirstEvent, kComplete };

ErrorClass Classify(const core::Error& error, bool submission) {
  const auto message = error.message();
  if (message == kGrpcThreadpoolExhausted) {
    return ErrorClass::kServerResource;
  }
  if (message.find(kTooManyFiles) != std::string_view::npos ||
      message.find(kResourceUnavailable) != std::string_view::npos ||
      message.find(kOutOfMemory) != std::string_view::npos) {
    return ErrorClass::kResource;
  }
  if (submission || message == kAsyncOperationCapacity || message == kHttpClientCapacity) {
    return ErrorClass::kClient;
  }
  const bool grpc = error.transport() == kGrpcTransport;
  if (error.http_status() == core::http::kStatusServiceUnavailable ||
      error.http_status() == core::http::kStatusTooManyRequests || (grpc && error.protocol_code() == kGrpcOverload) ||
      message == kDispatcherAdmission || message == kDispatcherPending) {
    return ErrorClass::kOverload;
  }
  if (error.protocol_code() == core::AsyncHandle::kDeadlineExceeded ||
      (grpc && error.protocol_code() == kGrpcDeadline)) {
    return ErrorClass::kDeadline;
  }
  return ErrorClass::kOther;
}

struct Notice final {
  std::size_t lane;
  NoticeKind kind;
  Time time;
  int events = 0;
  Time first_event = Time::min();
  bool failed = false;
  bool submission_failed = false;
  std::optional<core::Error> error = std::nullopt;
};

class PeakCount final {
 public:
  void Add() noexcept {
    const auto count = current_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto peak = peak_.load(std::memory_order_relaxed);
    while (count > peak && !peak_.compare_exchange_weak(peak, count, std::memory_order_relaxed)) {
    }
  }

  void Remove() noexcept { current_.fetch_sub(1, std::memory_order_relaxed); }

  [[nodiscard]] int peak() const noexcept { return peak_.load(std::memory_order_relaxed); }

 private:
  std::atomic_int current_{0};
  std::atomic_int peak_{0};
};

struct ClientConcurrency final {
  PeakCount outstanding;
  PeakCount established;
};

class NoticeQueue final {
 public:
  NoticeQueue(std::shared_ptr<ClientConcurrency> counts, Time deadline, bool subscription, std::size_t lanes)
      : counts_(std::move(counts)), deadline_(deadline), subscription_(subscription) {
    pending_.reserve(lanes);
    batch_.reserve(lanes);
  }

  void Begin() { counts_->outstanding.Add(); }

  void Push(Notice notice) {
    bool wake = false;
    {
      std::lock_guard lock(mutex_);
      if (notice.kind == NoticeKind::kFirstEvent && notice.time < deadline_) {
        counts_->established.Add();
      }
      if (notice.kind == NoticeKind::kComplete) {
        counts_->outstanding.Remove();
        if (notice.first_event < deadline_ && notice.first_event != Time::min() && subscription_) {
          counts_->established.Remove();
        }
      }
      wake = pending_.empty();
      pending_.push_back(std::move(notice));
    }
    if (wake) {
      ready_.notify_one();
    }
  }

  std::optional<Notice> Next(Time deadline) {
    if (next_ == batch_.size() && !WaitForBatch(deadline)) {
      return std::nullopt;
    }
    return std::move(batch_[next_++]);
  }

 private:
  bool WaitForBatch(Time deadline) {
    batch_.clear();
    next_ = 0;
    std::unique_lock lock(mutex_);
    const auto pending = [this] { return !pending_.empty(); };
    if (deadline == Time::max()) {
      ready_.wait(lock, pending);
    } else if (!ready_.wait_until(lock, deadline, pending)) {
      return false;
    }
    batch_.swap(pending_);
    return true;
  }

  const std::shared_ptr<ClientConcurrency> counts_;
  const Time deadline_;
  const bool subscription_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<Notice> pending_;
  std::vector<Notice> batch_;
  std::size_t next_ = 0;
};

double ThreadCpuSeconds() {
#if defined(__linux__)
  timespec usage{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &usage) == 0) {
    return static_cast<double>(usage.tv_sec) +
           std::chrono::duration<double>(std::chrono::nanoseconds(usage.tv_nsec)).count();
  }
#endif
  return 0.0;
}

class StreamAttempt final : public client::StreamObserver {
 public:
  StreamAttempt(NoticeQueue& queue, std::size_t lane, bool subscription)
      : queue_(queue), lane_(lane), subscription_(subscription) {}

  void OnEvent(const lf::a2a::v1::StreamResponse& /*event*/) override {
    if (++events_ == 1) {
      first_event_ = Clock::now();
      if (subscription_) {
        queue_.Push({.lane = lane_, .kind = NoticeKind::kFirstEvent, .time = first_event_});
      }
    }
  }

  void OnError(const core::Error& error) override { Finish(true, &error); }

  void OnCompleted() override { Finish(subscription_ || events_ == 0); }

  void Finish(bool failed, const core::Error* error = nullptr, bool submission_failed = false) {
    if (!finished_.exchange(true, std::memory_order_relaxed)) {
      queue_.Push({.lane = lane_,
                   .kind = NoticeKind::kComplete,
                   .time = Clock::now(),
                   .events = events_,
                   .first_event = first_event_,
                   .failed = failed,
                   .submission_failed = submission_failed,
                   .error = error != nullptr ? std::optional(*error) : std::nullopt});
    }
  }

 private:
  NoticeQueue& queue_;
  std::size_t lane_;
  bool subscription_;
  int events_ = 0;
  Time first_event_ = Time::min();
  std::atomic_bool finished_{false};
};

struct Lane final {
  Time started;
  std::unique_ptr<StreamAttempt> observer;
  std::unique_ptr<client::StreamHandle> stream;
};

struct Hold final {
  Time expires;
  std::size_t lane;
  bool operator<(const Hold& other) const { return expires > other.expires; }
};

void RecordSample(ErrorStats& stats, core::Error error, int count) {
  const auto found = std::ranges::find_if(stats.samples, [&](const ErrorSample& sample) {
    return sample.error.code() == error.code() && sample.error.transport() == error.transport() &&
           sample.error.protocol_code() == error.protocol_code() && sample.error.http_status() == error.http_status() &&
           sample.error.message() == error.message();
  });
  if (found != stats.samples.end()) {
    found->count += count;
  } else if (stats.samples.size() < kMaxErrorSamples) {
    stats.samples.push_back({.error = std::move(error), .count = count});
  }
}

void CountError(ScalabilityResult& result, Notice& notice) {
  ++result.result.errors;
  const auto category = notice.error ? Classify(*notice.error, notice.submission_failed) : ErrorClass::kOther;
  auto& stats = result.errors[static_cast<std::size_t>(category)];
  ++stats.count;
  if (notice.error) {
    RecordSample(stats, std::move(*notice.error), 1);
  }
}

class Measurement final {
 public:
  Measurement(const ScalabilityMeasurementOptions& options,
              const std::vector<std::unique_ptr<client::A2AClient>>& clients, const client::CallOptions& call_options,
              Time deadline, const std::shared_ptr<ClientConcurrency>& counts, int coordinator)
      : options_(options),
        clients_(clients),
        call_options_(call_options),
        subscription_(options.scenario == kScenarioLongLivedSubscription),
        deadline_(deadline),
        coordinator_(coordinator),
        queue_(std::make_shared<NoticeQueue>(counts, deadline, subscription_,
                                             static_cast<std::size_t>(options.concurrency))),
        lanes_(static_cast<std::size_t>(options.concurrency)) {
    message_prefix_.append(std::to_string(coordinator_));
    request_.set_id(std::string(options.task_id));
  }

  ScalabilityResult Run() {
    const auto cpu_start = ThreadCpuSeconds();
    for (std::size_t lane = 0; lane < lanes_.size(); ++lane) {
      Start(lane);
    }
    while (active_ > 0) {
      const auto expiry = holds_.empty() ? Time::max() : holds_.top().expires;
      if (expiry != Time::max() && expiry <= Clock::now()) {
        CancelHeld();
      } else if (auto notice = queue_->Next(expiry)) {
        Process(*notice);
      }
    }
    result_.coordinator_cpu_seconds = ThreadCpuSeconds() - cpu_start;
    return Summarize();
  }

 private:
  void Start(std::size_t index) {
    auto& lane = lanes_[index];
    const auto now = Clock::now();
    const auto limit = options_.requests > 0 ? options_.requests : kMaxAttempts;
    if (now >= deadline_) {
      return;
    }
    if (attempts_ >= limit) {
      result_.request_limit_reached = true;
      return;
    }
    lane.started = now;
    ++attempts_;
    ++active_;
    queue_->Begin();
    const auto client_index =
        (index * static_cast<std::size_t>(options_.coordinators)) + static_cast<std::size_t>(coordinator_);
    auto& client = *clients_[client_index % clients_.size()];
    if (options_.scenario == kScenarioSendStreamingMessageFiniteStream || subscription_) {
      StartStream(index, client, lane);
    } else {
      StartUnary(index, client);
    }
  }

  void StartUnary(std::size_t index, client::A2AClient& client) {
    const auto started = client.Async().GetTask(
        request_,
        [queue = queue_, index](const core::Result<lf::a2a::v1::Task>& result) {
          queue->Push({.lane = index,
                       .kind = NoticeKind::kComplete,
                       .time = Clock::now(),
                       .failed = !result.ok(),
                       .error = result.ok() ? std::nullopt : std::optional(result.error())});
        },
        call_options_);
    if (!started.ok()) {
      queue_->Push({.lane = index,
                    .kind = NoticeKind::kComplete,
                    .time = Clock::now(),
                    .failed = true,
                    .submission_failed = true,
                    .error = started.error()});
    }
  }

  void StartStream(std::size_t index, client::A2AClient& client, Lane& lane) {
    lane.observer = std::make_unique<StreamAttempt>(*queue_, index, subscription_);
    auto started = subscription_ ? client.SubscribeTask(request_, *lane.observer, call_options_)
                                 : client.SendStreamingMessage(MakeSendRequest(BuildId(message_prefix_, attempts_)),
                                                               *lane.observer, call_options_);
    if (started.ok()) {
      lane.stream = std::move(started.value());
    } else {
      lane.observer->Finish(true, &started.error(), true);
    }
  }

  void CancelHeld() {
    const auto hold = holds_.top();
    holds_.pop();
    auto& lane = lanes_[hold.lane];
    if (lane.stream) {
      const bool active = lane.stream->IsActive();
      lane.stream->Cancel();
      lane.observer->Finish(!active);
    }
  }

  void Process(Notice& notice) {
    auto& lane = lanes_[notice.lane];
    if (notice.kind == NoticeKind::kFirstEvent) {
      holds_.push({.expires = std::max(deadline_, notice.time + options_.stream_hold), .lane = notice.lane});
      return;
    }
    Account(notice, lane.started);
    lane.stream.reset();
    lane.observer.reset();
    --active_;
    if (!subscription_) {
      Start(notice.lane);
    }
  }

  void Account(Notice& notice, Time started) {
    const auto clipped_end = std::min(notice.time, deadline_);
    outstanding_seconds_ += std::chrono::duration<double>(clipped_end - started).count();
    if (subscription_ && notice.first_event < clipped_end && notice.events > 0) {
      established_seconds_ += std::chrono::duration<double>(clipped_end - notice.first_event).count();
    }
    auto& result = result_.result;
    ++result.operations;
    result.event_count += notice.events;
    if (notice.events > 0 && (subscription_ || !notice.failed)) {
      result.first_event_latencies.push_back(
          std::chrono::duration<double, std::milli>(notice.first_event - started).count());
    }
    if (notice.failed) {
      CountError(result_, notice);
      return;
    }
    ++result.success;
    const auto completion_for_throughput = subscription_ ? notice.first_event : notice.time;
    if (completion_for_throughput <= deadline_) {
      ++result_.completed_in_window;
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(notice.time - started).count();
    result.latencies.push_back(elapsed);
    if (notice.events > 0) {
      result.completion_latencies.push_back(elapsed);
    }
  }

  ScalabilityResult Summarize() {
    const auto duration = options_.duration.count();
    result_.mean_outstanding = outstanding_seconds_ / duration;
    result_.mean_established = established_seconds_ / duration;
    return std::move(result_);
  }

  const ScalabilityMeasurementOptions& options_;
  const std::vector<std::unique_ptr<client::A2AClient>>& clients_;
  const client::CallOptions& call_options_;
  const bool subscription_;
  lf::a2a::v1::GetTaskRequest request_;
  const Time deadline_;
  const int coordinator_;
  std::string message_prefix_{options_.message_prefix};
  const std::shared_ptr<NoticeQueue> queue_;
  std::vector<Lane> lanes_;
  std::priority_queue<Hold> holds_;
  int attempts_ = 0;
  int active_ = 0;
  double outstanding_seconds_ = 0.0;
  double established_seconds_ = 0.0;
  ScalabilityResult result_;
};
void AppendLatencies(std::vector<double>& all, const std::vector<double>& local) {
  all.insert(all.end(), local.begin(), local.end());
}

void Merge(ScalabilityResult& all, ScalabilityResult& local) {
  all.completed_in_window += local.completed_in_window;
  all.mean_outstanding += local.mean_outstanding;
  all.mean_established += local.mean_established;
  all.request_limit_reached |= local.request_limit_reached;
  all.coordinator_cpu_seconds += local.coordinator_cpu_seconds;
  all.busiest_coordinator_cpu_seconds = std::max(all.busiest_coordinator_cpu_seconds, local.coordinator_cpu_seconds);
  for (std::size_t index = 0; index < all.errors.size(); ++index) {
    all.errors[index].count += local.errors[index].count;
    for (auto& sample : local.errors[index].samples) {
      RecordSample(all.errors[index], std::move(sample.error), sample.count);
    }
  }
  all.result.operations += local.result.operations;
  all.result.success += local.result.success;
  all.result.errors += local.result.errors;
  all.result.event_count += local.result.event_count;
  AppendLatencies(all.result.latencies, local.result.latencies);
  AppendLatencies(all.result.first_event_latencies, local.result.first_event_latencies);
  AppendLatencies(all.result.completion_latencies, local.result.completion_latencies);
}
}  // namespace

ScalabilityResult MeasureScalability(const ScalabilityMeasurementOptions& options,
                                     const std::vector<std::unique_ptr<client::A2AClient>>& clients,
                                     const client::CallOptions& call_options) {
  const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(options.duration);
  const auto counts = std::make_shared<ClientConcurrency>();
  const auto measure = [&](int coordinator) {
    auto local = options;
    local.concurrency =
        options.concurrency / options.coordinators + (coordinator < options.concurrency % options.coordinators ? 1 : 0);
    local.requests =
        options.requests / options.coordinators + (coordinator < options.requests % options.coordinators ? 1 : 0);
    return Measurement(local, clients, call_options, deadline, counts, coordinator).Run();
  };
  std::vector<std::future<ScalabilityResult>> workers;
  workers.reserve(static_cast<std::size_t>(options.coordinators - 1));
  for (int coordinator = 1; coordinator < options.coordinators; ++coordinator) {
    workers.push_back(std::async(std::launch::async, measure, coordinator));
  }
  auto result = measure(0);
  result.busiest_coordinator_cpu_seconds = result.coordinator_cpu_seconds;
  for (auto& worker : workers) {
    auto partial = worker.get();
    Merge(result, partial);
  }
  result.result.scenario = options.scenario;
  result.result.measured_duration_seconds = options.duration.count();
  result.result.throughput = static_cast<double>(result.completed_in_window) / options.duration.count();
  result.peak_outstanding = counts->outstanding.peak();
  result.peak_established = counts->established.peak();
  std::ranges::sort(result.result.latencies);
  std::ranges::sort(result.result.first_event_latencies);
  std::ranges::sort(result.result.completion_latencies);
  return result;
}
}  // namespace a2a::tests::performance
