// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include "server/engine/async_dispatcher_state.h"

#include <vector>

namespace a2a::server::engine {
AsyncDispatcher::State::State(std::shared_ptr<CoroutineAgentExecutor> application,
                              boost::asio::any_io_executor scheduler, AsyncDispatcherOptions options)
    : executor(std::move(application)),
      capacity(options.max_in_flight),
      max_pending(options.max_pending),
      pipeline(std::make_shared<const DispatchPipeline>(DispatchPipeline{
          .security = options.security_policy != nullptr
                          ? std::make_shared<DispatchSecurity>(std::move(options.security_policy), options.task_store)
                          : nullptr,
          .interceptors = std::move(options.interceptors),
          .agent_card_provider = std::move(options.agent_card_provider)})),
      extensions(std::move(options.required_extensions)) {
  lanes.emplace_back(std::move(scheduler));
}

void AsyncDispatcher::State::Shutdown() {
  std::vector<std::shared_ptr<Call>> active;
  if (closed.exchange(true)) {
    return;
  }
  for (auto& lane : lanes) {
    std::lock_guard lock(lane.mutex);
    for (const auto& [key, call] : lane.calls) {
      active.push_back(call);
    }
  }
  for (const auto& call : active) {
    boost::asio::post(call->worker, [call] { (void)call->source->Cancel(RequestCancellationReason::kServerShutdown); });
  }
}
}  // namespace a2a::server::engine
