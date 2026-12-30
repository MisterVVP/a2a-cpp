// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <vector>

#include "a2a/server/engine/async_server_stream_session.h"
#include "a2a/server/engine/request_execution.h"

namespace a2a::server::engine {

class ReadyFiniteStreamProducer {
 public:
  using FiniteResult = core::Result<std::vector<lf::a2a::v1::StreamResponse>>;

  virtual ~ReadyFiniteStreamProducer() = default;
  [[nodiscard]] virtual std::optional<FiniteResult> TryProduceFiniteStream(
      const lf::a2a::v1::SendMessageRequest& request, const RequestExecutionContext& context) = 0;
};

class InitialStreamPair : public AsyncServerStreamSession {
 public:
  using PendingWrite = std::optional<boost::asio::awaitable<core::Result<void>>>;

  virtual PendingWrite TryWriteInitialPair(const lf::a2a::v1::StreamResponse& first,
                                           const lf::a2a::v1::StreamResponse& second) = 0;
  [[nodiscard]] virtual bool StageFinitePair(const lf::a2a::v1::StreamResponse& /*first*/,
                                             const lf::a2a::v1::StreamResponse& /*second*/) {
    return false;
  }
};

}  // namespace a2a::server::engine
