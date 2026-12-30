// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include <grpcpp/server_context.h>
#include <grpcpp/support/server_interceptor.h>
#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "a2a/server/engine/async_runtime.h"
#include "a2a/server/server_bindings.h"
#include "support/asio_test_support.h"
#include "support/async_unary_test_support.h"

namespace {
using namespace a2a;
using namespace a2a::server;
using namespace a2a::server::engine;
using namespace a2a::test;
constexpr auto kCoroutineDeadline = std::chrono::seconds(1);
constexpr auto kRaceParticipants = 2;
constexpr auto kRequestIdHeader = "x-request-id";
constexpr std::size_t kQueuedRequests = 32;
constexpr std::size_t kSingleWorker = 1;
constexpr std::size_t kTunedGrpcWorkers = 6;

struct AdmissionProbe final {
  void Observe(const ::grpc::Status& status) {
    if (status.error_code() == ::grpc::StatusCode::UNAVAILABLE && !observed.test_and_set()) {
      rejected.set_value();
    }
  }
  std::promise<void> rejected;
  std::atomic_flag observed;
};

class FirstDispatchGate final : public ServerInterceptor {
 public:
  a2a::core::Result<void> BeforeDispatch([[maybe_unused]] const DispatchRequest& request,
                                         [[maybe_unused]] RequestContext& context) override {
    if (!entered_.test_and_set()) {
      started.set_value();
      release.get_future().wait();
    }
    return {};
  }
  std::promise<void> started;
  std::promise<void> release;

 private:
  std::atomic_flag entered_;
};

using GrpcDeadline = std::chrono::system_clock::time_point;

class ServerDeadlineCapture final : public ::grpc::experimental::ServerInterceptorFactoryInterface {
 public:
  explicit ServerDeadlineCapture(std::promise<GrpcDeadline>& observed) : observed_(observed) {}

  ::grpc::experimental::Interceptor* CreateServerInterceptor(::grpc::experimental::ServerRpcInfo* rpc) override {
    const auto deadline = rpc->server_context()->deadline();
    if (deadline != GrpcDeadline::max() && !captured_.test_and_set()) {
      observed_.set_value(deadline);
    }
    return nullptr;
  }

 private:
  std::promise<GrpcDeadline>& observed_;
  std::atomic_flag captured_;
};

struct GrpcReply final {
  ::grpc::ClientContext context;
  lf::a2a::v1::GetTaskRequest request;
  lf::a2a::v1::Task response;
  std::promise<::grpc::Status> completion;
  std::future<::grpc::Status> result = completion.get_future();
};

class AsioGrpcServer final {
 public:
  explicit AsioGrpcServer(CoroutineBehavior behavior = CoroutineBehavior::kImmediate,
                          ServerBindingsOptions options = {}, AsyncDispatcherOptions execution = {},
                          AsyncRuntimeOptions runtime = {},
                          std::unique_ptr<::grpc::experimental::ServerInterceptorFactoryInterface> interceptor = {})
      : application(std::make_shared<CoroutineBackend>(behavior)),
        runtime_(application, std::move(execution), runtime),
        service_(runtime_.dispatcher(), lf::a2a::v1::AgentCard{}, std::move(options)) {
    ::grpc::ServerBuilder builder;
    if (interceptor != nullptr) {
      std::vector<std::unique_ptr<::grpc::experimental::ServerInterceptorFactoryInterface>> interceptors;
      interceptors.push_back(std::move(interceptor));
      builder.experimental().SetInterceptorCreators(std::move(interceptors));
    }
    builder.AddListeningPort(kLoopbackBind, ::grpc::InsecureServerCredentials(), &port_);
    builder.RegisterService(&service_.grpc_service());
    server_ = builder.BuildAndStart();
    std::string endpoint(kLoopbackPrefix);
    endpoint.append(std::to_string(port_));
    stub_ = lf::a2a::v1::A2AService::NewStub(::grpc::CreateChannel(endpoint, ::grpc::InsecureChannelCredentials()));
  }
  ~AsioGrpcServer() {
    try {
      service_.Shutdown();
      application->Release();
      if (server_ != nullptr) {
        server_->Shutdown();
        server_->Wait();
      }
      runtime_.Join();
    } catch (...) {
      std::terminate();
    }
  }
  [[nodiscard]] bool Ready() const { return server_ != nullptr && port_ != 0; }
  void Shutdown() { service_.Shutdown(); }
  auto Route(const HttpServerRequest& request) const { return service_.http_mux().RouteRequest(request); }
  std::shared_ptr<GrpcReply> GetTask(bool deadline = false, std::string_view extensions = {},
                                     std::shared_ptr<AdmissionProbe> admission = nullptr) {
    const auto reply = std::make_shared<GrpcReply>();
    reply->request.set_id(kCoroutineTaskId);
    reply->context.AddMetadata(kRequestIdHeader, kCoroutineRequestId);
    reply->context.AddMetadata(std::string(GrpcServerTransport::kVersionMetadataKey),
                               std::string(core::Version::kProtocolVersion));
    if (!extensions.empty()) {
      constexpr auto kExtensionsHeader = "a2a-extensions";
      reply->context.AddMetadata(kExtensionsHeader, std::string(extensions));
    }
    if (deadline) {
      reply->context.set_deadline(std::chrono::system_clock::now() + kCoroutineDeadline);
    }
    client_.GetTask(*stub_, reply->context, reply->request, reply->response,
                    [reply, admission = std::move(admission)](auto status) {
                      if (admission != nullptr) {
                        admission->Observe(status);
                      }
                      reply->completion.set_value(std::move(status));
                    });
    return reply;
  }
  static ::grpc::Status Receive(const std::shared_ptr<GrpcReply>& reply) {
    if (reply->result.wait_for(kCoroutineWait) != std::future_status::ready) {
      ADD_FAILURE() << kCoroutineFailure;
      reply->context.TryCancel();
      return {::grpc::StatusCode::DEADLINE_EXCEEDED, kCoroutineFailure};
    }
    return reply->result.get();
  }
  const std::shared_ptr<CoroutineBackend> application;

 private:
  AsyncRuntime runtime_;
  ServerBindings service_;
  std::unique_ptr<::grpc::Server> server_;
  int port_ = 0;
  std::unique_ptr<lf::a2a::v1::A2AService::Stub> stub_;
  UnaryGrpcClient client_;
};

void ExpectSuccessfulReply(const ::grpc::Status& status, const GrpcReply& reply) {
  EXPECT_TRUE(status.ok()) << status.error_message();
  EXPECT_EQ(reply.response.id(), kCoroutineTaskId);
}

void ExpectSuccessfulReply(const std::shared_ptr<GrpcReply>& reply) {
  ExpectSuccessfulReply(AsioGrpcServer::Receive(reply), *reply);
}

void ExpectRouteStatus(const AsioGrpcServer& server, std::string_view path, int expected_status) {
  HttpServerRequest request;
  request.method = core::http::kMethodGet;
  request.target = path;
  const auto response = server.Route(request);
  ASSERT_TRUE(response.ok());
  EXPECT_EQ(response.value().status_code, expected_status);
}

TEST(AsioGrpcServer, BindingsExposeDiscoveryAndKeepAsyncHttpOperationsUnavailable) {
  AsioGrpcServer server;
  ASSERT_TRUE(server.Ready());
  for (const auto path : {RestServerTransport::kAgentCardPath, RestServerTransport::kLegacyAgentCardPath}) {
    ExpectRouteStatus(server, path, core::http::kStatusOk);
  }
  constexpr auto kTaskPath = "/a2a/tasks/absent";
  constexpr auto kRpcPath = "/rpc";
  for (const auto* path : {kTaskPath, kRpcPath}) {
    ExpectRouteStatus(server, path, core::http::kStatusNotFound);
  }
}

TEST(AsioGrpcServer, PreservesIndividualRequiredExtensionsWhenSharedListIsEmpty) {
  constexpr auto kExtension = "urn:a2a:async-binding-required";
  ServerBindingsOptions options;
  options.grpc.required_extensions = {kExtension};
  AsioGrpcServer server(CoroutineBehavior::kImmediate, std::move(options));
  ASSERT_TRUE(server.Ready());
  const auto missing = server.GetTask();
  EXPECT_EQ(AsioGrpcServer::Receive(missing).error_code(), ::grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(server.application->started.load(), 0);
  const auto activated = server.GetTask(false, kExtension);
  ExpectSuccessfulReply(activated);
}

TEST(AsioGrpcServer, ReturnsCoroutineResultAndIngressMetadata) {
  AsioGrpcServer server;
  ASSERT_TRUE(server.Ready());
  const auto reply = server.GetTask();
  ExpectSuccessfulReply(reply);
  EXPECT_EQ(server.application->Metadata().client_headers.at(kRequestIdHeader), kCoroutineRequestId);
}

TEST(AsioGrpcServer, ClientCancellationAbortsAsioWait) {
  AsioGrpcServer server(CoroutineBehavior::kWait);
  ASSERT_TRUE(server.Ready());
  const auto reply = server.GetTask();
  ASSERT_TRUE(server.application->WaitStarted());
  reply->context.TryCancel();
  EXPECT_EQ(AsioGrpcServer::Receive(reply).error_code(), ::grpc::StatusCode::CANCELLED);
  EXPECT_TRUE(server.application->WaitFinished());
}

TEST(AsioGrpcServer, NativeDeadlineCancelsAsioWait) {
  AsioGrpcServer server(CoroutineBehavior::kWait);
  ASSERT_TRUE(server.Ready());
  const auto reply = server.GetTask(/*deadline=*/true);
  ASSERT_TRUE(server.application->WaitStarted());
  EXPECT_EQ(AsioGrpcServer::Receive(reply).error_code(), ::grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_TRUE(server.application->WaitFinished());
}

TEST(AsioGrpcServer, ShutdownCancelsAsioWait) {
  AsioGrpcServer server(CoroutineBehavior::kWait);
  ASSERT_TRUE(server.Ready());
  const auto reply = server.GetTask();
  ASSERT_TRUE(server.application->WaitStarted());
  server.Shutdown();
  EXPECT_EQ(AsioGrpcServer::Receive(reply).error_code(), ::grpc::StatusCode::UNAVAILABLE);
  EXPECT_TRUE(server.application->WaitFinished());
}

class AsioGrpcWorkerCount : public testing::TestWithParam<std::size_t> {};

ServerBindingsOptions BatchedGetTaskOptions() {
  ServerBindingsOptions options;
  options.grpc.batch_get_task_dispatch = true;
  return options;
}

TEST_P(AsioGrpcWorkerCount, ConcurrentSuspendedRequestsShareFixedAsioWorkers) {
  AsioGrpcServer server(CoroutineBehavior::kWait, BatchedGetTaskOptions(), {}, {.threads = GetParam()});
  ASSERT_TRUE(server.Ready());
  std::vector<std::shared_ptr<GrpcReply>> replies;
  replies.reserve(kCoroutineRequests);
  for (std::size_t index = 0; index < kCoroutineRequests; ++index) {
    replies.push_back(server.GetTask());
  }
  ASSERT_TRUE(server.application->WaitStarted(kCoroutineRequests));
  EXPECT_EQ(server.application->completed, 0);
  server.application->Release();
  for (const auto& reply : replies) {
    ExpectSuccessfulReply(reply);
  }
}
void ExpectQueuedReplies(const std::vector<std::shared_ptr<GrpcReply>>& replies) {
  std::size_t rejections = 0;
  for (const auto& reply : replies) {
    const auto status = AsioGrpcServer::Receive(reply);
    if (status.error_code() == ::grpc::StatusCode::UNAVAILABLE) {
      ++rejections;
    } else {
      ExpectSuccessfulReply(status, *reply);
    }
  }
  EXPECT_EQ(rejections, 1);
}

enum class AdmissionLimit : std::uint8_t { kInFlight, kPending };

class AsioGrpcAdmissionLimit : public testing::TestWithParam<AdmissionLimit> {};

TEST_P(AsioGrpcAdmissionLimit, QueuedGetTasksRespectAdmissionAndDrainAfterCancellation) {
  auto gate = std::make_shared<FirstDispatchGate>();
  auto entered = gate->started.get_future();
  AsyncDispatcherOptions execution;
  if (GetParam() == AdmissionLimit::kInFlight) {
    execution.max_in_flight = kQueuedRequests;
  } else {
    execution.max_pending = kQueuedRequests;
  }
  execution.interceptors.push_back(gate);
  AsioGrpcServer server(CoroutineBehavior::kImmediate, BatchedGetTaskOptions(), std::move(execution),
                        {.threads = kSingleWorker});
  ASSERT_TRUE(server.Ready());
  const auto first = server.GetTask();
  EXPECT_EQ(entered.wait_for(kCoroutineWait), std::future_status::ready);
  auto admission = std::make_shared<AdmissionProbe>();
  auto rejected = admission->rejected.get_future();
  std::vector<std::shared_ptr<GrpcReply>> replies;
  replies.reserve(kQueuedRequests);
  for (std::size_t index = 0; index < kQueuedRequests; ++index) {
    replies.push_back(server.GetTask(false, {}, admission));
  }
  EXPECT_EQ(rejected.wait_for(kCoroutineWait), std::future_status::ready);
  first->context.TryCancel();
  EXPECT_EQ(AsioGrpcServer::Receive(first).error_code(), ::grpc::StatusCode::CANCELLED);
  gate->release.set_value();

  ExpectQueuedReplies(replies);
  ExpectSuccessfulReply(server.GetTask());
}

INSTANTIATE_TEST_SUITE_P(AdmissionLimits, AsioGrpcAdmissionLimit,
                         testing::Values(AdmissionLimit::kInFlight, AdmissionLimit::kPending));

TEST(AsioGrpcServer, BatchedGetTaskDeadlineSkipsApplicationAfterDispatchGate) {
  std::promise<GrpcDeadline> server_deadline;
  auto observed_deadline = server_deadline.get_future();
  auto gate = std::make_shared<FirstDispatchGate>();
  auto entered = gate->started.get_future();
  AsyncDispatcherOptions execution;
  execution.interceptors.push_back(gate);
  AsioGrpcServer server(CoroutineBehavior::kImmediate, BatchedGetTaskOptions(), std::move(execution),
                        {.threads = kSingleWorker}, std::make_unique<ServerDeadlineCapture>(server_deadline));
  ASSERT_TRUE(server.Ready());
  const auto expired = server.GetTask(/*deadline=*/true);
  EXPECT_EQ(entered.wait_for(kCoroutineWait), std::future_status::ready);
  EXPECT_EQ(AsioGrpcServer::Receive(expired).error_code(), ::grpc::StatusCode::DEADLINE_EXCEEDED);
  const auto deadline_status = observed_deadline.wait_for(kCoroutineWait);
  EXPECT_EQ(deadline_status, std::future_status::ready);
  if (deadline_status == std::future_status::ready) {
    std::this_thread::sleep_until(observed_deadline.get());
  }
  gate->release.set_value();

  ExpectSuccessfulReply(server.GetTask());
  EXPECT_EQ(server.application->started.load(), 1);
}

TEST_P(AsioGrpcWorkerCount, ConcurrentCompletionAndCancellationKeepFramesAlive) {
  AsioGrpcServer server(CoroutineBehavior::kWait, BatchedGetTaskOptions(), {}, {.threads = GetParam()});
  ASSERT_TRUE(server.Ready());
  std::vector<std::shared_ptr<GrpcReply>> replies;
  replies.reserve(kCoroutineRequests);
  for (std::size_t index = 0; index < kCoroutineRequests; ++index) {
    replies.push_back(server.GetTask());
  }
  ASSERT_TRUE(server.application->WaitStarted(kCoroutineRequests));
  std::barrier start(kRaceParticipants);
  std::jthread cancel([&] {
    start.arrive_and_wait();
    for (const auto& reply : replies) {
      reply->context.TryCancel();
    }
  });
  start.arrive_and_wait();
  server.application->Release();
  cancel.join();
  for (const auto& reply : replies) {
    const auto status = AsioGrpcServer::Receive(reply);
    EXPECT_TRUE(status.ok() || status.error_code() == ::grpc::StatusCode::CANCELLED);
  }
  EXPECT_TRUE(server.application->WaitFinished(kCoroutineRequests));
}
INSTANTIATE_TEST_SUITE_P(DefaultAndTuned, AsioGrpcWorkerCount,
                         testing::Values(AsyncRuntimeOptions::kDefaultThreads, kTunedGrpcWorkers));
}  // namespace
