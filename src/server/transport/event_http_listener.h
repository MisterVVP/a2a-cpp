// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <boost/asio/any_io_executor.hpp>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "a2a/server/event_http_server.h"
#include "event_http_native_handler.h"

namespace a2a::server::http_runtime {

using NativeLane = std::pair<boost::asio::any_io_executor, std::optional<std::size_t>>;
using SelectNativeLane = std::function<NativeLane()>;

struct SocketWriteProbe final {
  std::function<void(std::size_t total_bytes, std::size_t transferred_bytes)> progress;
  int send_buffer_bytes = 0;
};

class EventHttpListener final {
 public:
  EventHttpListener(EventHttpServer::AsyncHandler handler, NativeHttpHandler native_handler,
                    EventHttpServerOptions options, SelectNativeLane select_lane = {}, SocketWriteProbe probe = {});
  ~EventHttpListener();

  [[nodiscard]] core::Result<void> Start();
  [[nodiscard]] std::uint16_t port() const noexcept;
  [[nodiscard]] std::size_t network_workers() const noexcept;
  void Shutdown();
  void Join();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace a2a::server::http_runtime
