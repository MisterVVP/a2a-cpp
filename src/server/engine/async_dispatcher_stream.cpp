// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "a2a/core/protocol_error_messages.h"
#include "a2a/server/engine/async_server_stream_session.h"
#include "server/engine/async_dispatcher_result.h"
#include "server/engine/async_dispatcher_state.h"
#include "server/engine/initial_stream_pair.h"

namespace a2a::server::engine {
namespace {
constexpr auto kConcurrentWrite = "Only one stream write may be outstanding";

class CheckedStream final : public AsyncServerStreamSession {
 public:
  CheckedStream(std::shared_ptr<AsyncServerStreamSession> sink, std::shared_ptr<RequestExecution> source,
                std::shared_ptr<const DispatchSecurity> security, std::shared_ptr<const AdmissionCounts> admission,
                const RequestContext& context, const DispatchRequest& request)
      : sink_(std::move(sink)),
        source_(std::move(source)),
        security_(std::move(security)),
        admission_(std::move(admission)),
        initial_pair_(request.operation == DispatcherOperation::kSendStreamingMessage && !security_
                          ? dynamic_cast<InitialStreamPair*>(sink_.get())
                          : nullptr),
        context_(security_ != nullptr ? context : RequestContext{}) {
    if (const auto* get = std::get_if<lf::a2a::v1::GetTaskRequest>(&request.payload)) {
      task_id_ = get->id();
    } else if (const auto* send = std::get_if<lf::a2a::v1::SendMessageRequest>(&request.payload)) {
      task_id_ = send->message().task_id();
    }
  }
  boost::asio::awaitable<core::Result<void>> Write(lf::a2a::v1::StreamResponse event) override {
    if (writing_.exchange(true)) {
      co_return Reject(core::Error::Validation(kConcurrentWrite));
    }
    const Reservation reservation{.writing = writing_};
    if (auto ready = CheckEvent(event); !ready.ok()) {
      co_return ready;
    }
    auto result = co_await sink_->Write(std::move(event));
    co_return MarkWrite(std::move(result));
  }
  boost::asio::awaitable<core::Result<void>> WriteBatch(std::vector<lf::a2a::v1::StreamResponse> events) override {
    if (events.empty()) {
      co_return core::Result<void>{};
    }
    if (events.size() > kMaxBatchEvents) {
      co_return Reject(core::Error::Validation(kBatchTooLarge));
    }
    if (writing_.exchange(true)) {
      co_return Reject(core::Error::Validation(kConcurrentWrite));
    }
    const Reservation reservation{.writing = writing_};
    if (events.size() == 2 && CanPair()) {
      if (auto ready = CheckWrite(); !ready.ok()) {
        co_return ready;
      }
      if (auto write = initial_pair_->TryWriteInitialPair(events.front(), events.back())) {
        co_return MarkWrite(co_await std::move(*write));
      }
    }
    for (auto event = events.begin(); event != events.end(); ++event) {
      if (auto ready = CheckEvent(*event); !ready.ok()) {
        co_return ready;
      }
      if (wrote_event_ && security_ == nullptr && events.end() - event > 1 &&
          admission_->active.load(std::memory_order_relaxed) == 1) {
        events.erase(events.begin(), event);
        co_return MarkWrite(co_await sink_->WriteBatch(std::move(events)));
      }
      auto result = MarkWrite(co_await sink_->Write(std::move(*event)));
      if (!result.ok()) {
        co_return result;
      }
    }
    co_return core::Result<void>{};
  }
  [[nodiscard]] bool CanPair() const {
    return !wrote_event_ && initial_pair_ != nullptr && admission_->active.load(std::memory_order_relaxed) == 1 &&
           !source_->Context().Deadline().has_value();
  }

  [[nodiscard]] bool StageFinitePair(const std::vector<lf::a2a::v1::StreamResponse>& events) {
    return events.size() == 2 && CanPair() && source_->Context().Outcome() == RequestOutcome::kPending &&
           initial_pair_->StageFinitePair(events.front(), events.back());
  }

  std::optional<core::Error> Failure() {
    std::lock_guard lock(mutex_);
    return failure_;
  }

 private:
  struct Reservation final {
    std::atomic_bool& writing;
    ~Reservation() { writing.store(false); }
  };

  core::Result<void> MarkWrite(core::Result<void> result) {
    if (!result.ok()) {
      return Reject(result.error());
    }
    wrote_event_ = true;
    return result;
  }

  core::Result<void> CheckWrite() {
    if (auto failed = Failure(); failed.has_value()) {
      return failed.value();
    }
    const auto view = source_->Context();
    if (view.Deadline().has_value()) {
      (void)source_->ExpireDeadline();
    }
    const auto outcome = view.Outcome();
    return outcome == RequestOutcome::kPending ? core::Result<void>{} : Reject(CancellationError(outcome));
  }

  core::Result<void> CheckEvent(const lf::a2a::v1::StreamResponse& event) {
    auto ready = CheckWrite();
    if (!ready.ok() || security_ == nullptr) {
      return ready;
    }
    auto authorized = security_->AuthorizeStreamEvent(event, context_, task_id_);
    return authorized.ok() ? authorized : Reject(authorized.error());
  }

  core::Result<void> Reject(const core::Error& error) {
    std::lock_guard lock(mutex_);
    if (failure_.has_value()) {
      return failure_.value();
    }
    failure_ = error;
    return error;
  }
  std::mutex mutex_;
  std::optional<core::Error> failure_;
  const std::shared_ptr<AsyncServerStreamSession> sink_;
  const std::shared_ptr<RequestExecution> source_;
  const std::shared_ptr<const DispatchSecurity> security_;
  const std::shared_ptr<const AdmissionCounts> admission_;
  InitialStreamPair* const initial_pair_;
  const RequestContext context_;
  std::string task_id_;
  std::atomic_bool writing_ = false;
  bool wrote_event_ = false;
};

boost::asio::awaitable<core::Result<void>> StreamResult(core::Result<void> result) { co_return result; }

boost::asio::awaitable<core::Result<void>> RunSendStream(CoroutineAgentExecutor& application,
                                                         const lf::a2a::v1::SendMessageRequest& request,
                                                         const RequestExecutionContext& view,
                                                         const std::shared_ptr<CheckedStream>& stream) {
  auto* producer = stream->CanPair() ? dynamic_cast<ReadyFiniteStreamProducer*>(&application) : nullptr;
  if (producer != nullptr) {
    if (auto result = producer->TryProduceFiniteStream(request, view)) {
      if (!result->ok()) {
        return StreamResult(result->error());
      }
      if (stream->StageFinitePair(result->value())) {
        return StreamResult({});
      }
      return stream->WriteBatch(std::move(result->value()));
    }
  }
  return application.SendStreamingMessage(request, view, stream);
}
}  // namespace

boost::asio::awaitable<core::Result<DispatchResponse>> AsyncDispatcher::State::Call::RunStream(
    CoroutineAgentExecutor& application, RequestExecutionContext view) {
  auto checked =
      std::make_shared<CheckedStream>(stream, source, pipeline->security, admission.counts(), context, request);
  core::Result<DispatchResponse> result = core::Error::Validation(kMissingStream);
  if (request.operation == DispatcherOperation::kSendStreamingMessage) {
    result = co_await RoutePayload<lf::a2a::v1::SendMessageRequest>(
        request, core::protocol_error_messages::kDispatchPayloadTypeMismatchForSendStreamingMessage.data(),
        CoroutineDispatchResult{}, [&](const auto& payload) {
          return CoroutineDispatchResult{}(RunSendStream(application, payload, view, checked));
        });
  } else {
    result = co_await RoutePayload<lf::a2a::v1::GetTaskRequest>(
        request, core::protocol_error_messages::kDispatchPayloadTypeMismatchForGetTask.data(),
        CoroutineDispatchResult{}, [&](const auto& payload) {
          return CoroutineDispatchResult{}(application.SubscribeTask(payload, view, checked));
        });
  }
  if (auto failed = checked->Failure(); failed.has_value()) {
    result = failed.value();
  }
  co_return result;
}
}  // namespace a2a::server::engine
