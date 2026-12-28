// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#pragma once

#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/post.hpp>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <unordered_map>
#include <utility>
#include <variant>

#include "a2a/server/engine/async_dispatcher.h"
#include "a2a/server/required_extensions_validator.h"
#include "server/engine/dispatch_pipeline.h"

namespace a2a::server::engine {
struct AdmissionCounts final {
  std::atomic_size_t active = 0;
  std::atomic_size_t pending = 0;
};

struct RollbackAdmission final {
  void operator()(AdmissionCounts* counts) const noexcept {
    counts->active.fetch_sub(1);
    counts->pending.fetch_sub(1);
  }
};

using PendingAdmission = std::unique_ptr<AdmissionCounts, RollbackAdmission>;

class AdmissionReservation final : private core::NonCopyableOrMovable {
 public:
  AdmissionReservation(std::shared_ptr<AdmissionCounts> counts, PendingAdmission& pending) noexcept
      : counts_(std::move(counts), pending.release()) {}

  ~AdmissionReservation() {
    ReleaseActive();
    counts_->pending.fetch_sub(1);
  }
  void ReleaseActive() noexcept {
    if (active_) {
      active_ = false;
      counts_->active.fetch_sub(1);
    }
  }
  [[nodiscard]] const std::shared_ptr<AdmissionCounts>& counts() const noexcept { return counts_; }

 private:
  const std::shared_ptr<AdmissionCounts> counts_;
  bool active_ = true;
};

inline constexpr auto kAdmissionClosed = "Async dispatcher is shut down";
inline constexpr auto kAdmissionFull = "Async dispatcher capacity exceeded";
inline constexpr auto kPendingFull = "Async dispatcher coroutine capacity exceeded";

inline bool HasDispatchHooks(const DispatchPipeline& pipeline) noexcept {
  return pipeline.security != nullptr || !pipeline.interceptors.empty();
}

struct AsyncDispatcher::State final {
  struct QueuedCancellation final {
    std::shared_ptr<RequestExecution> execution;
    RequestCancellationReason reason;

    void operator()() const { (void)execution->Cancel(reason); }
  };

  struct Lane final {
    struct Call final {
      struct NotifyStop final {
        std::weak_ptr<Call> call;
        inline void operator()() const;
      };

      Call(boost::asio::any_io_executor worker, Lane& lane, const std::shared_ptr<AdmissionCounts>& counts,
           PendingAdmission& pending, DispatchRequest request, RequestContext metadata, TransportCompletion completion,
           std::optional<RequestExecution::Clock::time_point> deadline,
           std::shared_ptr<const DispatchPipeline> pipeline, std::shared_ptr<AsyncServerStreamSession> stream)
          : worker(std::move(worker)),
            lane(lane),
            admission(counts, pending),
            request(std::move(request)),
            context(HasDispatchHooks(*pipeline) || this->request.operation == DispatcherOperation::kGetExtendedAgentCard
                        ? metadata
                        : RequestContext{}),
            source(std::make_shared<RequestExecution>(std::move(metadata), deadline)),
            completion(std::move(completion)),
            pipeline(std::move(pipeline)),
            session(*this->pipeline, this->request, context),
            stream(std::move(stream)) {}

      inline void Stopped();
      static inline boost::asio::awaitable<void> Run(std::shared_ptr<State> state, std::shared_ptr<Call> call);
      boost::asio::awaitable<core::Result<DispatchResponse>> RunStream(CoroutineAgentExecutor& application,
                                                                       RequestExecutionContext view);
      inline void Finish(core::Result<DispatchResponse> response);

      void ObserveShutdown(bool closed) {
        if (closed) {
          (void)source->Cancel(RequestCancellationReason::kServerShutdown);
        }
      }

      const boost::asio::any_io_executor worker;
      Lane& lane;
      AdmissionReservation admission;
      DispatchRequest request;
      RequestContext context;
      std::shared_ptr<RequestExecution> source;
      TransportCompletion completion;
      const std::shared_ptr<const DispatchPipeline> pipeline;
      DispatchSession session;
      const std::shared_ptr<AsyncServerStreamSession> stream;
      std::weak_ptr<State> owner;
      boost::asio::cancellation_signal cancellation;
      std::optional<std::stop_callback<NotifyStop>> observer;
      bool started = false;
      bool finished = false;
    };

    using QueuedWork = std::variant<std::shared_ptr<Call>, QueuedCancellation>;
    explicit Lane(boost::asio::any_io_executor worker) : worker(std::move(worker)) {}
    boost::asio::any_io_executor worker;
    std::mutex mutex;
    std::unordered_map<Call*, std::shared_ptr<Call>> calls;
    std::mutex work_mutex;
    std::deque<QueuedWork> queued_work;
    bool drain_scheduled = false;
  };

  using Call = Lane::Call;

  State(std::shared_ptr<CoroutineAgentExecutor> application, boost::asio::any_io_executor scheduler,
        AsyncDispatcherOptions options);
  static inline void Start(const std::shared_ptr<Call>& call, const std::shared_ptr<State>& state);
  static inline void QueueStart(const std::shared_ptr<State>& state, const std::shared_ptr<Call>& call);
  static inline void DrainWork(const std::shared_ptr<State>& state, Lane& lane, std::size_t limit);
  void Shutdown();

  core::Result<PendingAdmission> Reserve() {
    std::lock_guard lock(admission_mutex);
    if (closed.load()) {
      return core::Error::Network(kAdmissionClosed);
    }
    if (admission->active.load() >= capacity) {
      return core::Error::Network(kAdmissionFull);
    }
    if (admission->pending.load() >= max_pending) {
      return core::Error::Network(kPendingFull);
    }
    admission->active.fetch_add(1);
    admission->pending.fetch_add(1);
    return PendingAdmission(admission.get());
  }

  const std::shared_ptr<CoroutineAgentExecutor> executor;
  std::deque<Lane> lanes;
  std::atomic_size_t next_lane = 0;
  const std::size_t capacity;
  const std::size_t max_pending;
  const std::shared_ptr<AdmissionCounts> admission = std::make_shared<AdmissionCounts>();
  const std::shared_ptr<const DispatchPipeline> pipeline;
  RequiredExtensionsValidator extensions;
  std::mutex admission_mutex;
  std::atomic_bool closed = false;
  bool worker_affine = false;
};
}  // namespace a2a::server::engine
