// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>
#include <exception>
#include <utility>

#include "a2a/core/result.h"
#include "a2a/server/engine/request_execution.h"
#include "server/engine/dispatch_pipeline.h"

namespace a2a::server::engine {
inline constexpr auto kClientCancelled = "Request cancelled by client";
inline constexpr auto kDeadlineExceeded = "Request deadline exceeded";
inline constexpr auto kServerShutdown = "Request cancelled by server shutdown";

inline core::Error CancellationError(RequestOutcome outcome) {
  switch (outcome) {
    case RequestOutcome::kDeadlineExceeded:
      return core::Error::Network(kDeadlineExceeded);
    case RequestOutcome::kServerShutdown:
      return core::Error::Network(kServerShutdown);
    default:
      return core::Error::Network(kClientCancelled);
  }
}

inline core::Error CoroutineError(const std::exception_ptr& exception) {
  try {
    std::rethrow_exception(exception);
  } catch (const boost::system::system_error& error) {
    return error.code() == boost::asio::error::operation_aborted ? core::Error::Network(kClientCancelled)
                                                                 : core::Error::Internal(kDispatchException);
  } catch (...) {
    return core::Error::Internal(kDispatchException);
  }
}

struct CoroutineDispatchResult final {
  using ReturnType = boost::asio::awaitable<core::Result<DispatchResponse>>;
  template <typename T>
  ReturnType operator()(boost::asio::awaitable<core::Result<T>> operation) const {
#if defined(__clang_analyzer__)
    (void)operation;
    co_return core::Error::Internal(kDispatchException);
#else
    auto result = co_await std::move(operation);
    co_return ToDispatchResponse(std::move(result));
#endif
  }
  ReturnType operator()(core::Result<DispatchResponse> result) const { co_return std::move(result); }
};

inline constexpr auto kMissingStream = "Streaming dispatch requires a stream operation and sink";
}  // namespace a2a::server::engine
