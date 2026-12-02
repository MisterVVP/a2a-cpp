// SPDX-License-Identifier: Apache-2.0

#include <grpcpp/client_context.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/support/server_callback.h>
#include <grpcpp/support/status.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "a2a/v1/a2a.grpc.pb.h"

namespace {

constexpr auto kLoopbackBind = "127.0.0.1:0";
constexpr auto kLoopbackPrefix = "127.0.0.1:";
constexpr auto kDeadline = std::chrono::seconds(5);
constexpr auto kControlPassed = "Bare gRPC fixture destroyed successfully";

class IdleCompletionQueue final {
 public:
  IdleCompletionQueue() : worker_([this] { Poll(); }) {}
  ~IdleCompletionQueue() {
    queue_.Shutdown();
    worker_.join();
  }
  IdleCompletionQueue(const IdleCompletionQueue&) = delete;
  IdleCompletionQueue& operator=(const IdleCompletionQueue&) = delete;
  IdleCompletionQueue(IdleCompletionQueue&&) = delete;
  IdleCompletionQueue& operator=(IdleCompletionQueue&&) = delete;

 private:
  void Poll() {
    void* tag = nullptr;
    bool ok = false;
    while (queue_.Next(&tag, &ok)) {
    }
  }

  grpc::CompletionQueue queue_;
  std::thread worker_;
};

class CancelService final : public lf::a2a::v1::A2AService::CallbackService {
 public:
  grpc::ServerUnaryReactor* CancelTask(grpc::CallbackServerContext* context,
                                       const lf::a2a::v1::CancelTaskRequest* /*request*/,
                                       lf::a2a::v1::Task* /*response*/) override {
    auto* reactor = context->DefaultReactor();
    reactor->Finish(grpc::Status::OK);
    return reactor;
  }
};

bool RunCall() {
  CancelService service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort(kLoopbackBind, grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<lf::a2a::v1::A2AService::Stub> stub;
  IdleCompletionQueue queue;
  server = builder.BuildAndStart();
  if (!server || port == 0) {
    return false;
  }

  std::string endpoint(kLoopbackPrefix);
  endpoint.append(std::to_string(port));
  stub = lf::a2a::v1::A2AService::NewStub(grpc::CreateChannel(endpoint, grpc::InsecureChannelCredentials()));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + kDeadline);
  const lf::a2a::v1::CancelTaskRequest request;
  lf::a2a::v1::Task response;
  const auto status = stub->CancelTask(&context, request, &response);
  server->Shutdown();
  server->Wait();
  return status.ok();
}

}  // namespace

int main() {
  if (!RunCall()) {
    return 1;
  }
  std::puts(kControlPassed);
  (void)std::fflush(stdout);
  return 0;
}
