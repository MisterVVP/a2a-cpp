// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <boost/asio/io_context.hpp>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "a2a/server/event_http_dispatcher.h"
#include "a2a/server/prepared_dispatch.h"

namespace a2a::server::http_runtime {

struct NativeHttpBatchLimits final {
  std::size_t payload_bytes = 0;
  std::size_t id_bytes = 0;
};

class NativeHttpStream : public HttpEventStream {
 public:
  [[nodiscard]] virtual NativeHttpBatchLimits BatchLimits() const noexcept { return {}; }
  virtual boost::asio::awaitable<core::Result<void>> Start(HttpServerResponse response, std::string first_event) = 0;
  virtual void Finish(std::string error_event) = 0;
  virtual void FinishEmpty(HttpServerResponse response) = 0;
  virtual void Abort() = 0;
};

using NativeHttpCompletion = std::function<void(core::Result<HttpServerResponse>)>;
using NativeHttpStreamFactory = std::function<std::shared_ptr<NativeHttpStream>()>;
struct NativeHttpWorkQueue final {
  boost::asio::io_context::executor_type executor;
  std::optional<std::size_t> lane = {};
  [[nodiscard]] core::Result<std::shared_ptr<engine::RequestExecution>> Dispatch(
      engine::AsyncDispatcher& dispatcher, PreparedDispatch<HttpServerResponse>& plan,
      engine::AsyncDispatcher::TransportCompletion complete, std::shared_ptr<engine::AsyncServerStreamSession> stream,
      const std::function<void(const std::shared_ptr<engine::RequestExecution>&)>& admitted) const;
};
class NativeHttpReply final : public std::enable_shared_from_this<NativeHttpReply>, private core::NonCopyableOrMovable {
 public:
  ~NativeHttpReply();
  void SetCompletion(NativeHttpCompletion done);
  void Respond(core::Result<HttpServerResponse> result);
  void Prepare(PreparedDispatch<HttpServerResponse>& plan, std::shared_ptr<std::atomic_size_t> active_unary = {});
  void Bind(const std::shared_ptr<engine::AsyncDispatcher>& dispatcher,
            const std::shared_ptr<engine::RequestExecution>& source);
  void Cancel(engine::RequestCancellationReason reason = engine::RequestCancellationReason::kClientCancelled);
  [[nodiscard]] bool Cancelled() const;
  void Deliver(core::Result<DispatchResponse> result);
  void Schedule(core::Result<DispatchResponse> result, const NativeHttpWorkQueue& work);
  NativeHttpCompletion Claim();

 private:
  core::Result<HttpServerResponse> Encode(core::Result<DispatchResponse> result);
  bool TryClaim();
  void Complete(core::Result<HttpServerResponse> result);
  void ReleaseUnary() noexcept;
  decltype(PreparedDispatch<HttpServerResponse>::complete) serialize_;
  mutable std::mutex mutex_;
  NativeHttpCompletion done_;
  bool claimed_ = false;
  std::shared_ptr<std::atomic_size_t> active_unary_;
  std::shared_ptr<engine::AsyncDispatcher> dispatcher_;
  std::weak_ptr<engine::RequestExecution> source_;
  std::optional<engine::RequestCancellationReason> cancelled_;
};
using NativeHttpHandler = std::function<void(HttpServerRequest, const std::shared_ptr<NativeHttpReply>&,
                                             NativeHttpStreamFactory, NativeHttpWorkQueue)>;

class EventHttpHandlerFactory final {
 public:
  [[nodiscard]] static EventHttpServer::AsyncHandler Coroutine(std::shared_ptr<engine::AsyncDispatcher> dispatcher,
                                                               lf::a2a::v1::AgentCard card,
                                                               const ServerBindingsOptions& options);
  [[nodiscard]] static NativeHttpHandler Native(std::shared_ptr<engine::AsyncDispatcher> dispatcher,
                                                lf::a2a::v1::AgentCard card, const ServerBindingsOptions& options);
};

}  // namespace a2a::server::http_runtime
