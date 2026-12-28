// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include "a2a/server/engine/async_dispatcher.h"

#include <algorithm>
#include <array>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>

#include "server/engine/async_dispatcher_result.h"
#include "server/engine/async_dispatcher_state.h"

namespace a2a::server::engine {
namespace {
constexpr auto kInvalidOptions = "Async dispatcher requires an executor, Asio scheduler, and nonzero capacity";
constexpr auto kMissingCompletion = "Transport completion is required";
constexpr std::size_t kMaxStartBatch = 16;
}  // namespace

inline void AsyncDispatcher::State::Call::NotifyStop::operator()() const {
  if (const auto locked = call.lock()) {
    boost::asio::post(locked->worker, [locked] { locked->Stopped(); });
  }
}

inline void AsyncDispatcher::State::Call::Stopped() {
  if (finished) {
    return;
  }
  cancellation.emit(boost::asio::cancellation_type::terminal);
  if (started) {
    Finish(CancellationError(source->Context().Outcome()));
  }
}

inline void AsyncDispatcher::State::Call::Finish(core::Result<DispatchResponse> response) {
  if (finished) {
    return;
  }
  finished = true;
  try {
    if (source->Context().Outcome() == RequestOutcome::kPending) {
      session.Project(response);
    }
  } catch (...) {
    response = CoroutineError(std::current_exception());
  }
  if (!source->TryComplete(response.ok() ? RequestCompletion::kSucceeded : RequestCompletion::kFailed)) {
    response = CancellationError(source->Context().Outcome());
  }
  session.After(response, InterceptorExceptionPolicy::kContain);
  if (const auto state = owner.lock()) {
    std::lock_guard lock(lane.mutex);
    lane.calls.erase(this);
  }
  admission.ReleaseActive();
  auto deliver = std::move(completion);
  try {
    deliver(std::move(response), source->Context());
  } catch (...) {
    return;
  }
}

inline boost::asio::awaitable<void> AsyncDispatcher::State::Call::Run(std::shared_ptr<State> state,
                                                                      std::shared_ptr<Call> call) {
  call->started = true;
  auto view = call->source->Context();
  core::Result<DispatchResponse> response = core::Error::Internal({});
  try {
    const auto valid = state->extensions.Validate(view.Metadata().client_headers);
    if (!valid.ok()) {
      response = valid.error();
    } else {
      const auto before = call->session.Before();
      if (view.Deadline().has_value()) {
        (void)call->source->ExpireDeadline();
      }
      call->ObserveShutdown(state->closed.load());
      if (!before.ok()) {
        response = before.error();
      } else if (const auto outcome = view.Outcome(); outcome != RequestOutcome::kPending) {
        response = CancellationError(outcome);
      } else if (auto handled = call->session.Handle()) {
        response = std::move(*handled);
      } else {
        if (HasDispatchHooks(*call->pipeline)) {
          view = view.WithMetadata(call->context);
        }
        const auto prepared = call->session.Prepare();
        if (call->stream != nullptr) {
          response = co_await call->RunStream(*state->executor, view);
        } else {
          response = co_await RouteDispatch(*state->executor, prepared.has_value() ? *prepared : call->request, view,
                                            CoroutineDispatchResult{});
        }
      }
    }
  } catch (...) {
    response = CoroutineError(std::current_exception());
  }

  call->Finish(std::move(response));
}

inline void AsyncDispatcher::State::Start(const std::shared_ptr<Call>& call, const std::shared_ptr<State>& state) {
  boost::asio::co_spawn(
      call->worker, Call::Run(state, call),
      boost::asio::bind_cancellation_slot(call->cancellation.slot(), [call](const std::exception_ptr& exception) {
        if (exception) {
          call->Finish(CoroutineError(exception));
        }
        call->observer.reset();
      }));
  if (call->finished) {
    return;
  }
  call->owner = state;
  call->observer.emplace(call->source->Context().StopToken(), Call::NotifyStop{.call = call});
  {
    std::lock_guard lock(call->lane.mutex);
    if (!state->closed.load()) {
      call->lane.calls.emplace(call.get(), call);
      return;
    }
  }
  call->ObserveShutdown(true);
}

inline void AsyncDispatcher::State::QueueStart(const std::shared_ptr<State>& state, const std::shared_ptr<Call>& call) {
  auto& lane = call->lane;
  std::lock_guard lock(lane.work_mutex);
  if (lane.drain_scheduled) {
    lane.queued_work.emplace_back(call);
    return;
  }
  boost::asio::post(lane.worker, [state, call] {
    Start(call, state);
    DrainWork(state, call->lane, kMaxStartBatch - 1);
  });
  lane.drain_scheduled = true;
}

inline void AsyncDispatcher::State::DrainWork(const std::shared_ptr<State>& state, Lane& lane, std::size_t limit) {
  std::unique_lock lock(lane.work_mutex);
  if (lane.queued_work.empty()) {
    lane.drain_scheduled = false;
    return;
  }
  std::array<Lane::QueuedWork, kMaxStartBatch> batch;
  const auto size = std::min(limit, lane.queued_work.size());
  for (std::size_t index = 0; index < size; ++index) {
    batch[index] = std::move(lane.queued_work.front());
    lane.queued_work.pop_front();
  }
  const bool more = !lane.queued_work.empty();
  lane.drain_scheduled = more;
  lock.unlock();
  for (std::size_t index = 0; index < size; ++index) {
    auto& work = batch[index];
    if (const auto* call = std::get_if<std::shared_ptr<Call>>(&work)) {
      Start(*call, state);
    } else {
      std::get<QueuedCancellation>(work)();
    }
  }
  if (more) {
    boost::asio::post(lane.worker, [state, &lane] { DrainWork(state, lane, kMaxStartBatch); });
  }
}

AsyncDispatcher::AsyncDispatcher(std::shared_ptr<CoroutineAgentExecutor> executor,
                                 boost::asio::any_io_executor scheduler, AsyncDispatcherOptions options) {
  if (executor == nullptr || !scheduler || options.max_in_flight == 0 || options.max_pending == 0) {
    throw std::invalid_argument(kInvalidOptions);
  }
  state_ = std::make_shared<State>(std::move(executor), std::move(scheduler), std::move(options));
}
AsyncDispatcher::~AsyncDispatcher() {
  try {
    Shutdown();
  } catch (...) {
    std::terminate();
  }
}
void AsyncDispatcher::Shutdown() { state_->Shutdown(); }

void AsyncDispatcher::EnableWorkerLanes(std::vector<boost::asio::any_io_executor> workers) {
  state_->lanes.clear();
  for (auto& worker : workers) {
    state_->lanes.emplace_back(std::move(worker));
  }
  state_->worker_affine = true;
}

std::pair<boost::asio::any_io_executor, std::optional<std::size_t>> AsyncDispatcher::NativeHttpLane() const {
  if (!state_->worker_affine) {
    return {};
  }
  const auto index = state_->next_lane.fetch_add(1, std::memory_order_relaxed) % state_->lanes.size();
  return {state_->lanes[index].worker, index};
}

void AsyncDispatcher::Cancel(std::shared_ptr<RequestExecution> execution, RequestCancellationReason reason) {
  if (execution != nullptr) {
    auto& lane = state_->lanes[execution->Lane() % state_->lanes.size()];
    State::QueuedCancellation cancel{.execution = std::move(execution), .reason = reason};
    std::unique_lock lock(lane.work_mutex, std::defer_lock);
    if (state_->worker_affine) {
      lock.lock();
      if (lane.drain_scheduled) {
        lane.queued_work.emplace_back(std::move(cancel));
        return;
      }
    }
    boost::asio::post(lane.worker, std::move(cancel));
  }
}

core::Result<std::shared_ptr<RequestExecution>> AsyncDispatcher::Dispatch(
    DispatchRequest request, RequestContext metadata, TransportCompletion completion,
    std::optional<RequestExecution::Clock::time_point> deadline) {
  return DispatchImpl(std::move(request), std::move(metadata), std::move(completion), deadline, nullptr);
}

core::Result<std::shared_ptr<RequestExecution>> AsyncDispatcher::DispatchStream(
    DispatchRequest request, RequestContext metadata, std::shared_ptr<AsyncServerStreamSession> stream,
    TransportCompletion completion, std::optional<RequestExecution::Clock::time_point> deadline) {
  if (stream == nullptr || (request.operation != DispatcherOperation::kSendStreamingMessage &&
                            request.operation != DispatcherOperation::kSubscribeTask)) {
    return core::Error::Validation(kMissingStream);
  }
  return DispatchImpl(std::move(request), std::move(metadata), std::move(completion), deadline, std::move(stream));
}

core::Result<std::shared_ptr<RequestExecution>> AsyncDispatcher::DispatchImpl(
    DispatchRequest request, RequestContext metadata, TransportCompletion completion,
    std::optional<RequestExecution::Clock::time_point> deadline, std::shared_ptr<AsyncServerStreamSession> stream,
    std::optional<std::size_t> ingress_lane,
    const std::function<void(const std::shared_ptr<RequestExecution>&)>& admitted, StartScheduling scheduling) {
  if (!completion) {
    return core::Error::Validation(kMissingCompletion);
  }
  const auto state = state_;
  auto index = ingress_lane.value_or(0);
  if (!ingress_lane && state->worker_affine) {
    index = state->next_lane.fetch_add(1, std::memory_order_relaxed) % state->lanes.size();
  }
  auto& lane = state->lanes[index];
  const auto submission_work = boost::asio::make_work_guard(lane.worker);
  auto reserved = state->Reserve();
  if (!reserved.ok()) {
    return reserved.error();
  }
  auto worker =
      state->worker_affine ? lane.worker : boost::asio::any_io_executor(boost::asio::make_strand(lane.worker));
  auto call = std::make_shared<State::Call>(std::move(worker), lane, state->admission, reserved.value(),
                                            std::move(request), std::move(metadata), std::move(completion), deadline,
                                            state->pipeline, std::move(stream));
  call->source->SetLane(index);
  if (admitted) {
    admitted(call->source);
  }
  if (ingress_lane) {
    State::Start(call, state);
  } else if (scheduling == StartScheduling::kBatched && state->worker_affine) {
    State::QueueStart(state, call);
  } else {
    boost::asio::post(call->worker, [state, call] { State::Start(call, state); });
  }
  return call->source;
}
}  // namespace a2a::server::engine
