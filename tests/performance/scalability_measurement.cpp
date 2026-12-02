// SPDX-License-Identifier: Apache-2.0

#include "scalability_measurement.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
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
constexpr int kMaxAttempts = std::numeric_limits<int>::max();

enum class Outcome : std::uint8_t { kSuccess, kOverload, kClientError, kResourceError, kDeadline, kOtherError };
enum class NoticeKind : std::uint8_t { kFirstEvent, kComplete };

Outcome Classify(const core::Error& error, bool submission) {
  const auto message = error.message();
  if (message.find(kTooManyFiles) != std::string_view::npos ||
      message.find(kResourceUnavailable) != std::string_view::npos ||
      message.find(kOutOfMemory) != std::string_view::npos || message == kGrpcThreadpoolExhausted) {
    return Outcome::kResourceError;
  }
  if (submission || message == kAsyncOperationCapacity || message == kHttpClientCapacity) {
    return Outcome::kClientError;
  }
  const bool grpc = error.transport() == kGrpcTransport;
  if (error.http_status() == core::http::kStatusServiceUnavailable ||
      error.http_status() == core::http::kStatusTooManyRequests || (grpc && error.protocol_code() == kGrpcOverload) ||
      message == kDispatcherAdmission || message == kDispatcherPending) {
    return Outcome::kOverload;
  }
  if (error.protocol_code() == core::AsyncHandle::kDeadlineExceeded ||
      (grpc && error.protocol_code() == kGrpcDeadline)) {
    return Outcome::kDeadline;
  }
  return Outcome::kOtherError;
}

struct Notice final {
  std::size_t lane;
  NoticeKind kind;
  Time time;
  Outcome outcome = Outcome::kSuccess;
  int events = 0;
  Time first_event = Time::min();
};

class NoticeQueue final {
 public:
  void Begin() {
    std::lock_guard lock(mutex_);
    peak_ = std::max(peak_, ++outstanding_);
  }

  void Push(Notice notice) {
    std::lock_guard lock(mutex_);
    if (notice.kind == NoticeKind::kComplete) {
      --outstanding_;
    }
    queue_.push_back(notice);
    ready_.notify_one();
  }

  std::optional<Notice> Next(Time deadline) {
    std::unique_lock lock(mutex_);
    const auto pending = [this] { return !queue_.empty(); };
    if (deadline == Time::max()) {
      ready_.wait(lock, pending);
    } else if (!ready_.wait_until(lock, deadline, pending)) {
      return std::nullopt;
    }
    const auto notice = queue_.front();
    queue_.pop_front();
    return notice;
  }

  [[nodiscard]] int peak() const noexcept { return peak_; }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Notice> queue_;
  int outstanding_ = 0;
  int peak_ = 0;
};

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

  void OnError(const core::Error& error) override { Finish(Classify(error, false)); }

  void OnCompleted() override { Finish(!subscription_ && events_ > 0 ? Outcome::kSuccess : Outcome::kOtherError); }

  void Finish(Outcome outcome) {
    if (!finished_.exchange(true, std::memory_order_relaxed)) {
      queue_.Push({.lane = lane_,
                   .kind = NoticeKind::kComplete,
                   .time = Clock::now(),
                   .outcome = outcome,
                   .events = events_,
                   .first_event = first_event_});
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

void CountError(ScalabilityResult& result, Outcome outcome) {
  ++result.result.errors;
  switch (outcome) {
    case Outcome::kOverload:
      ++result.overload_errors;
      break;
    case Outcome::kClientError:
      ++result.client_errors;
      break;
    case Outcome::kResourceError:
      ++result.resource_errors;
      break;
    case Outcome::kDeadline:
      ++result.deadline_errors;
      break;
    default:
      ++result.other_errors;
      break;
  }
}

class Measurement final {
 public:
  Measurement(const ScalabilityMeasurementOptions& options,
              const std::vector<std::unique_ptr<client::A2AClient>>& clients, const client::CallOptions& call_options)
      : options_(options),
        clients_(clients),
        call_options_(call_options),
        subscription_(options.scenario == kScenarioLongLivedSubscription),
        lanes_(static_cast<std::size_t>(options.concurrency)) {
    request_.set_id(std::string(options.task_id));
    result_.result.scenario = options.scenario;
  }

  ScalabilityResult Run() {
    deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(options_.duration);
    for (std::size_t lane = 0; lane < lanes_.size(); ++lane) {
      Start(lane);
    }
    while (active_ > 0) {
      const auto expiry = holds_.empty() ? Time::max() : holds_.top().expires;
      if (expiry <= Clock::now()) {
        CancelHeld();
      } else if (const auto notice = queue_->Next(expiry)) {
        Process(*notice);
      }
    }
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
    auto& client = *clients_[index % clients_.size()];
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
                       .outcome = result.ok() ? Outcome::kSuccess : Classify(result.error(), false)});
        },
        call_options_);
    if (!started.ok()) {
      queue_->Push({.lane = index,
                    .kind = NoticeKind::kComplete,
                    .time = Clock::now(),
                    .outcome = Classify(started.error(), true)});
    }
  }

  void StartStream(std::size_t index, client::A2AClient& client, Lane& lane) {
    lane.observer = std::make_unique<StreamAttempt>(*queue_, index, subscription_);
    auto started = subscription_
                       ? client.SubscribeTask(request_, *lane.observer, call_options_)
                       : client.SendStreamingMessage(MakeSendRequest(BuildId(options_.message_prefix, attempts_)),
                                                     *lane.observer, call_options_);
    if (started.ok()) {
      lane.stream = std::move(started.value());
    } else {
      lane.observer->Finish(Classify(started.error(), true));
    }
  }

  void CancelHeld() {
    const auto hold = holds_.top();
    holds_.pop();
    auto& lane = lanes_[hold.lane];
    if (lane.stream) {
      const auto outcome = lane.stream->IsActive() ? Outcome::kSuccess : Outcome::kOtherError;
      lane.stream->Cancel();
      lane.observer->Finish(outcome);
    }
  }

  void Process(const Notice& notice) {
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

  void Account(const Notice& notice, Time started) {
    const auto clipped_end = std::min(notice.time, deadline_);
    outstanding_seconds_ += std::chrono::duration<double>(clipped_end - started).count();
    if (subscription_ && notice.first_event < clipped_end && notice.events > 0) {
      established_seconds_ += std::chrono::duration<double>(clipped_end - notice.first_event).count();
    }
    auto& result = result_.result;
    ++result.operations;
    result.event_count += notice.events;
    if (notice.outcome != Outcome::kSuccess) {
      CountError(result_, notice.outcome);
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
      result.first_event_latencies.push_back(
          std::chrono::duration<double, std::milli>(notice.first_event - started).count());
      result.completion_latencies.push_back(elapsed);
    }
  }

  ScalabilityResult Summarize() {
    const auto duration = options_.duration.count();
    auto& result = result_.result;
    result.measured_duration_seconds = duration;
    result.throughput = static_cast<double>(result_.completed_in_window) / duration;
    result_.mean_outstanding = outstanding_seconds_ / duration;
    result_.mean_established = established_seconds_ / duration;
    result_.peak_outstanding = queue_->peak();
    std::ranges::sort(result.latencies);
    std::ranges::sort(result.first_event_latencies);
    std::ranges::sort(result.completion_latencies);
    return std::move(result_);
  }

  const ScalabilityMeasurementOptions& options_;
  const std::vector<std::unique_ptr<client::A2AClient>>& clients_;
  const client::CallOptions& call_options_;
  const bool subscription_;
  lf::a2a::v1::GetTaskRequest request_;
  const std::shared_ptr<NoticeQueue> queue_ = std::make_shared<NoticeQueue>();
  std::vector<Lane> lanes_;
  std::priority_queue<Hold> holds_;
  Time deadline_;
  int attempts_ = 0;
  int active_ = 0;
  double outstanding_seconds_ = 0.0;
  double established_seconds_ = 0.0;
  ScalabilityResult result_;
};
}  // namespace

ScalabilityResult MeasureScalability(const ScalabilityMeasurementOptions& options,
                                     const std::vector<std::unique_ptr<client::A2AClient>>& clients,
                                     const client::CallOptions& call_options) {
  return Measurement(options, clients, call_options).Run();
}
}  // namespace a2a::tests::performance
