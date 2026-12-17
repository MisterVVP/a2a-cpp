// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>

#include "a2a/server/engine/async_server_stream_session.h"

namespace a2a::server::engine {

class InitialStreamPair : public AsyncServerStreamSession {
 public:
  using PendingWrite = std::optional<boost::asio::awaitable<core::Result<void>>>;

  virtual PendingWrite TryWriteInitialPair(const lf::a2a::v1::StreamResponse& first,
                                           const lf::a2a::v1::StreamResponse& second) = 0;
};

}  // namespace a2a::server::engine
