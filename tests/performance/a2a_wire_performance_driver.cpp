// SPDX-License-Identifier: Apache-2.0

#include <google/protobuf/struct.pb.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "a2a/client/async_client.h"
#include "a2a/client/client.h"
#include "a2a/client/discovery.h"
#include "a2a/client/grpc_transport.h"
#include "a2a/client/http_json_transport.h"
#include "a2a/client/json_rpc_transport.h"
#include "a2a/core/http_constants.h"
#include "a2a/core/protojson.h"
#include "a2a/core/version.h"
#include "a2a/http/http_client.h"
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
#include "core/subscription_diagnostics.h"
#endif
#include "a2a_performance_driver.h"
#include "core/async_operation_benchmark.h"
#include "scalability_measurement.h"
#include "sut/performance_sut_constants.h"
#include "sut/tck_sut.h"

namespace {

using namespace a2a::tests::performance;

constexpr std::string_view kFixedTaskIdFlag = "--fixed-task-id";
constexpr std::string_view kWireDriverType = "wire_tck_sut";
constexpr int kEndpointReserveSlack = 32;
constexpr int kListFixtureTaskCount = 20;
constexpr std::chrono::milliseconds kWireStreamWaitTimeout{5000};
constexpr int kFocusedListConfigCount = 3;
constexpr std::string_view kSyncClient = "sync";
constexpr std::string_view kAsyncClient = "async";
constexpr std::string_view kScalabilityClient = "scalability";
constexpr auto kCoordinatorsFlag = "--client-coordinators";
constexpr int kMaxClientCoordinators = 8;
constexpr std::string_view kShardSizeFlag = "--client-shard-size";
constexpr std::string_view kScalabilityFixture = "scalability-seed";
constexpr std::string_view kScalabilityWarmup = "scalability-warmup";
constexpr std::string_view kScalabilityMeasured = "scalability-measured";
constexpr auto kScalabilityCallTimeout = std::chrono::seconds(30);
constexpr double kMaxScalabilitySeconds = 3600;
constexpr int kMaxScalabilityConcurrency = 65536;
constexpr std::size_t kAsyncOperationSlotsPerLane = 4;
constexpr int kMaxClientShardSize = 512;
constexpr int kDefaultClientShardSize = 64;
constexpr auto kScalabilityOptionsError = "invalid wire scalability options";
constexpr std::string_view kCompletedInWindowField = "completed_in_window";
constexpr std::string_view kPeakOutstandingField = "peak_outstanding_requests";
constexpr std::string_view kMeanEstablishedField = "mean_established_subscriptions";
constexpr auto kPeakEstablishedField = "peak_established_subscriptions";
constexpr auto kCoordinatorCpuField = "client_coordinator_cpu_seconds";
constexpr auto kBusiestCoordinatorCpuField = "client_busiest_coordinator_cpu_seconds";
constexpr auto kWarmupOperationsField = "warmup_operations";
constexpr auto kWarmupScenarioField = "warmup_scenario";
constexpr auto kErrorSamplesField = "samples";
constexpr auto kWarmupErrorsField = "warmup_errors";
constexpr auto kWarmupBreakdownField = "warmup_error_breakdown";
constexpr auto kMeasuredBreakdownField = "measurement_error_breakdown";
constexpr auto kErrorCountField = "count";
constexpr auto kErrorCodeField = "sdk_code";
constexpr auto kErrorMessageField = "message";
constexpr auto kErrorHttpStatusField = "http_status";
constexpr auto kErrorProtocolCodeField = "protocol_code";
constexpr auto kErrorTransportField = "transport";
constexpr std::array kErrorFields{"overload_errors", "client_errors", "resource_errors",
                                  "deadline_errors", "other_errors",  "server_resource_errors"};
static_assert(kErrorFields.size() == static_cast<std::size_t>(ErrorClass::kCount));
constexpr auto kRequestLimitReachedField = "request_limit_reached";
constexpr auto kFixtureFailedField = "fixture_failed";
constexpr std::string_view kObserverClient = "observer";
constexpr std::string_view kMeanOutstandingField = "mean_outstanding_requests";
constexpr std::string_view kClientExecutionModeField = "client_execution_mode";
constexpr std::string_view kCreateTaskMessagePrefix = "wire-create";
constexpr std::string_view kWarmupCreateTaskMessagePrefix = "wire-warmup-create";
constexpr std::string_view kTaskCreationWarmupError = "task creation warmup errors: ";
constexpr int kWarmupRequestLimit = 1000000;
constexpr std::string_view kScenarioSendStreamingMessageFiniteStreamSharedClient =
    "SendStreamingMessage_FiniteStream_SharedClient";
constexpr std::string_view kScenarioSubscribeToTaskFirstEventLatencySharedClient =
    "SubscribeToTask_FirstEventLatency_SharedClient";

struct FocusedWireFixture final {
  std::string task_id;
  std::string config_id;
  std::vector<DeleteFixture> delete_fixtures;
};

class CountingObserver final : public a2a::client::StreamObserver {
 public:
  void OnEvent(const lf::a2a::v1::StreamResponse& response) override {
    (void)response;
    std::lock_guard lock(mutex_);
    if (events_ == 0) {
      first_event_at_ = std::chrono::steady_clock::now();
    }
    ++events_;
    ready_.notify_all();
  }

  void OnError(const a2a::core::Error& error) override {
    (void)error;
    std::lock_guard lock(mutex_);
    ++errors_;
    completed_ = true;
    ready_.notify_all();
  }

  void OnCompleted() override {
    std::lock_guard lock(mutex_);
    completed_at_ = std::chrono::steady_clock::now();
    completed_ = true;
    ready_.notify_all();
  }

  [[nodiscard]] bool WaitForEventCount(int expected_events) {
    std::unique_lock lock(mutex_);
    return ready_.wait_for(lock, kWireStreamWaitTimeout,
                           [this, expected_events]() { return events_ >= expected_events || completed_; }) &&
           errors_ == 0 && events_ >= expected_events;
  }

  [[nodiscard]] bool WaitForCompletion() {
    std::unique_lock lock(mutex_);
    return ready_.wait_for(lock, kWireStreamWaitTimeout, [this]() { return completed_; }) && errors_ == 0 &&
           events_ > 0;
  }

  [[nodiscard]] int event_count() const {
    std::lock_guard lock(mutex_);
    return events_;
  }

  [[nodiscard]] double FirstEventLatencySince(std::chrono::steady_clock::time_point started) const {
    std::lock_guard lock(mutex_);
    if (events_ == 0) {
      return 0.0;
    }
    return DurationMillis(first_event_at_ - started);
  }

  [[nodiscard]] double CompletionLatencySince(std::chrono::steady_clock::time_point started) const {
    std::lock_guard lock(mutex_);
    if (!completed_) {
      return 0.0;
    }
    return DurationMillis(completed_at_ - started);
  }

 private:
  [[nodiscard]] static double DurationMillis(std::chrono::steady_clock::duration duration) {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count()) /
           kNanosecondsPerMillisecond;
  }

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  int events_ = 0;
  int errors_ = 0;
  bool completed_ = false;
  std::chrono::steady_clock::time_point first_event_at_;
  std::chrono::steady_clock::time_point completed_at_;
};

struct WireOptions final {
  std::string transport = std::string(kGrpcTransport);
  std::string store_backend = std::string(kInMemoryStore);
  std::string host = std::string(a2a::tests::sut::kDefaultHost);
  int port = 0;
  int requests = kDefaultRequests;
  int concurrency = kDefaultConcurrency;
  double warmup_seconds = 0.0;
  double duration_seconds = 0.0;
  std::string client_mode = std::string(kSyncClient);
  int stream_hold_ms = 0;
  std::vector<std::string> scenarios;
  std::string fixed_task_id;
  int client_shard_size = kDefaultClientShardSize;
  int client_coordinators = 1;
};

std::string HttpEndpoint(const WireOptions& options, std::string_view path) {
  std::string endpoint;
  endpoint.reserve(options.host.size() + path.size() + kEndpointReserveSlack);
  endpoint.append(a2a::core::http::kHttpScheme);
  endpoint.append(options.host);
  endpoint.push_back(':');
  endpoint.append(std::to_string(options.port));
  endpoint.append(path);
  return endpoint;
}

std::string GrpcEndpoint(const WireOptions& options) {
  std::string endpoint;
  endpoint.reserve(options.host.size() + kEndpointReserveSlack);
  endpoint.append(options.host);
  endpoint.push_back(':');
  endpoint.append(std::to_string(options.port + a2a::tests::sut::kGrpcPortOffset));
  return endpoint;
}

a2a::client::ResolvedInterface MakeResolvedInterface(const WireOptions& options) {
  if (options.transport == kGrpcTransport) {
    return {.transport = a2a::client::PreferredTransport::kGrpc,
            .url = GrpcEndpoint(options),
            .security_requirements = {},
            .security_schemes = {}};
  }
  if (options.transport == kJsonRpcTransport) {
    return {.transport = a2a::client::PreferredTransport::kJsonRpc,
            .url = HttpEndpoint(options, a2a::tests::sut::kJsonRpcPath),
            .security_requirements = {},
            .security_schemes = {}};
  }
  return {.transport = a2a::client::PreferredTransport::kRest,
          .url = HttpEndpoint(options, a2a::tests::sut::kRestApiBasePath),
          .security_requirements = {},
          .security_schemes = {}};
}

a2a::client::CallOptions MakeCallOptions() {
  a2a::client::CallOptions options;
  options.headers.emplace(std::string(a2a::core::Version::kHeaderName),
                          std::string(a2a::core::Version::kProtocolVersion));
  options.extensions.emplace_back(a2a::tests::sut::kRequiredExtensionUri);
  return options;
}

std::unique_ptr<a2a::client::A2AClient> MakeClient(const WireOptions& options) {
  a2a::client::ResolvedInterface resolved = MakeResolvedInterface(options);
  if (options.transport == kGrpcTransport) {
    grpc::ChannelArguments arguments;
    if (options.client_mode == kScalabilityClient) {
      arguments.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    }
    auto channel = options.client_mode == kScalabilityClient
                       ? grpc::CreateCustomChannel(resolved.url, grpc::InsecureChannelCredentials(), arguments)
                       : grpc::CreateChannel(resolved.url, grpc::InsecureChannelCredentials());
    return std::make_unique<a2a::client::A2AClient>(
        std::make_unique<a2a::client::GrpcTransport>(std::move(resolved), std::move(channel)));
  }
  if (options.transport == kJsonRpcTransport) {
    return std::make_unique<a2a::client::A2AClient>(a2a::client::JsonRpcTransport::CreateDefault(std::move(resolved)));
  }
  return std::make_unique<a2a::client::A2AClient>(a2a::client::HttpJsonTransport::CreateDefault(std::move(resolved)));
}

#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
bool ResetServerSubscriptionDiagnostics(const WireOptions& options) noexcept {
  try {
    a2a::http::Request request;
    request.method = a2a::core::http::kMethodPost;
    request.url = HttpEndpoint(options, a2a::tests::sut::kDiagnosticsResetPath);
    const auto response = a2a::http::Client().SendRequest(request);
    return response.ok() && response.value().status_code == a2a::core::http::kStatusNoContent;
  } catch (const std::exception&) {
    return false;
  }
}
#endif

std::string SeedTask(a2a::client::A2AClient* client, std::string_view message_id,
                     const a2a::client::CallOptions& call_options) {
  auto response = client->SendMessage(MakeSendRequest(message_id), call_options);
  if (response.ok() && response.value().has_task()) {
    return response.value().task().id();
  }
  return {};
}

lf::a2a::v1::SendMessageRequest MakeCreateTaskRequest(int index, std::string_view prefix) {
  return MakeSendRequest(BuildId(prefix, index));
}

bool HasCreatedTask(const a2a::core::Result<lf::a2a::v1::SendMessageResponse>& response) {
  return response.ok() && response.value().has_task() && !response.value().task().id().empty();
}

bool IsListScenario(std::string_view scenario) {
  return scenario == kScenarioListTasksNoPagination || scenario == kScenarioListTasksWithPagination;
}

bool SeedListFixture(a2a::client::A2AClient* client, const a2a::client::CallOptions& call_options) {
  for (int task_index = 0; task_index < kListFixtureTaskCount; ++task_index) {
    if (SeedTask(client, BuildId("wire-list-fixture", task_index), call_options).empty()) {
      return false;
    }
  }
  return true;
}

OperationOutcome ExecuteWireStreaming(a2a::client::A2AClient* client, int index,
                                      const a2a::client::CallOptions& call_options) {
  CountingObserver observer;
  const auto started = std::chrono::steady_clock::now();
  auto stream = client->SendStreamingMessage(MakeSendRequest(BuildId("wire-stream", index)), observer, call_options);
  const bool completed = stream.ok() && observer.WaitForCompletion();
  return {.ok = completed,
          .event_count = observer.event_count(),
          .first_event_latency_ms = observer.FirstEventLatencySince(started),
          .completion_latency_ms = observer.CompletionLatencySince(started)};
}

OperationOutcome ExecuteWireSubscribeFirstEvent(a2a::client::A2AClient* client, int index,
                                                const a2a::client::CallOptions& call_options) {
  const std::string task_id = SeedTask(client, BuildId("wire-subscribe-seed", index), call_options);
  if (task_id.empty()) {
    return {};
  }
  lf::a2a::v1::GetTaskRequest request;
  request.set_id(task_id);
  CountingObserver observer;
  const auto started = std::chrono::steady_clock::now();
  auto stream = client->SubscribeTask(request, observer, call_options);
  if (!stream.ok() || !observer.WaitForEventCount(1)) {
    if (stream.ok()) {
      stream.value()->Cancel();
    }
    return {};
  }
  const double first_event_latency_ms = observer.FirstEventLatencySince(started);
  lf::a2a::v1::CancelTaskRequest cancel_request;
  cancel_request.set_id(task_id);
  const bool cancelled = client->CancelTask(cancel_request, call_options).ok();
  const bool completed = observer.WaitForCompletion();
  if (!completed) {
    stream.value()->Cancel();
  }
  return {.ok = cancelled && completed,
          .event_count = observer.event_count(),
          .first_event_latency_ms = first_event_latency_ms,
          .completion_latency_ms = observer.CompletionLatencySince(started)};
}

OperationOutcome ExecuteIdleStreamClientCancellation(a2a::client::A2AClient* client, int index,
                                                     const a2a::client::CallOptions& call_options, int hold_ms) {
  const std::string task_id = SeedTask(client, BuildId("wire-idle-cancel-seed", index), call_options);
  if (task_id.empty()) {
    return {};
  }
  lf::a2a::v1::GetTaskRequest request;
  request.set_id(task_id);
  CountingObserver observer;
  auto stream = client->SubscribeTask(request, observer, call_options);
  if (!stream.ok() || !observer.WaitForEventCount(1)) {
    if (stream.ok()) {
      stream.value()->Cancel();
    }
    return {};
  }

  // Hold established subscriptions to exercise waiting I/O; cancellation timing
  // still starts immediately before Cancel().
  std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
  const auto cancellation_started = std::chrono::steady_clock::now();
  stream.value()->Cancel();
  const auto cancellation_duration = std::chrono::steady_clock::now() - cancellation_started;
  const double cancellation_latency_ms =
      static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(cancellation_duration).count()) /
      kNanosecondsPerMillisecond;

  // Local cancellation intentionally ends before server cleanup so the unary
  // request does not contaminate the measured latency. Publishing the terminal
  // task update wakes the server stream instead of leaving its writer blocked
  // until the next SSE heartbeat detects the disconnected client.
  lf::a2a::v1::CancelTaskRequest cancel_request;
  cancel_request.set_id(task_id);
  const bool server_stream_retired = client->CancelTask(cancel_request, call_options).ok();
  return {.ok = server_stream_retired,
          .event_count = observer.event_count(),
          .measured_latency_ms = cancellation_latency_ms};
}

bool ExecuteWirePushCreate(a2a::client::A2AClient* client, int index, std::string_view task_id,
                           const a2a::client::CallOptions& call_options) {
  auto config =
      client->CreateTaskPushNotificationConfig(MakePushConfig(task_id, BuildId("wire-cfg", index)), call_options);
  return config.ok() && config.value().task_id() == task_id;
}

bool SeedWirePushConfig(a2a::client::A2AClient* client, std::string_view task_id, std::string_view config_id,
                        const a2a::client::CallOptions& call_options) {
  return client->CreateTaskPushNotificationConfig(MakePushConfig(task_id, config_id), call_options).ok();
}

bool ExecuteWirePushGet(a2a::client::A2AClient* client, std::string_view task_id, std::string_view config_id,
                        const a2a::client::CallOptions& call_options) {
  lf::a2a::v1::GetTaskPushNotificationConfigRequest request;
  request.set_task_id(std::string(task_id));
  request.set_id(std::string(config_id));
  auto config = client->GetTaskPushNotificationConfig(request, call_options);
  return config.ok() && config.value().id() == config_id;
}

bool ExecuteWirePushList(a2a::client::A2AClient* client, std::string_view task_id,
                         const a2a::client::CallOptions& call_options) {
  lf::a2a::v1::ListTaskPushNotificationConfigsRequest request;
  request.set_task_id(std::string(task_id));
  return client->ListTaskPushNotificationConfigs(request, call_options).ok();
}

bool ExecuteWirePushDelete(a2a::client::A2AClient* client, std::string_view task_id, std::string_view config_id,
                           const a2a::client::CallOptions& call_options) {
  lf::a2a::v1::DeleteTaskPushNotificationConfigRequest request;
  request.set_task_id(std::string(task_id));
  request.set_id(std::string(config_id));
  return client->DeleteTaskPushNotificationConfig(request, call_options).ok();
}

OperationOutcome MakeOutcome(bool ok) { return {.ok = ok, .event_count = ok ? 1 : 0}; }

bool PrepareFocusedWireFixture(a2a::client::A2AClient* client, std::string_view scenario, int operation_count,
                               std::string_view fixture_prefix, const a2a::client::CallOptions& call_options,
                               FocusedWireFixture* fixture) {
  if (scenario == kScenarioPushConfigDelete) {
    fixture->delete_fixtures.reserve(static_cast<std::size_t>(operation_count));
    for (int index = 0; index < operation_count; ++index) {
      std::string task_id = SeedTask(client, BuildId(fixture_prefix, index), call_options);
      if (task_id.empty()) {
        return false;
      }
      std::string config_id = BuildId(fixture_prefix, index + 1);
      if (!SeedWirePushConfig(client, task_id, config_id, call_options)) {
        return false;
      }
      fixture->delete_fixtures.push_back({.task_id = std::move(task_id), .config_id = std::move(config_id)});
    }
    return true;
  }
  const bool needs_task = scenario == kScenarioGetTaskExistingTask || scenario == kScenarioPushConfigCreate ||
                          scenario == kScenarioPushConfigGet || scenario == kScenarioPushConfigList;
  if (!needs_task) {
    return true;
  }
  fixture->task_id = SeedTask(client, BuildId(fixture_prefix, 0), call_options);
  if (fixture->task_id.empty()) {
    return false;
  }
  if (scenario == kScenarioPushConfigGet) {
    fixture->config_id = BuildId(fixture_prefix, 1);
    return SeedWirePushConfig(client, fixture->task_id, fixture->config_id, call_options);
  }
  if (scenario == kScenarioPushConfigList) {
    for (int index = 0; index < kFocusedListConfigCount; ++index) {
      if (!SeedWirePushConfig(client, fixture->task_id, BuildId(fixture_prefix, index + 1), call_options)) {
        return false;
      }
    }
  }
  return true;
}

std::string SeedTaskAtHistoryDepth(a2a::client::A2AClient* client, std::string_view fixture_id, int history_depth,
                                   const a2a::client::CallOptions& call_options) {
  std::string task_id = SeedTask(client, BuildId(fixture_id, 0), call_options);
  for (int depth = 1; depth < history_depth && !task_id.empty(); ++depth) {
    if (!client->SendMessage(MakeSendRequest(BuildId(fixture_id, depth), task_id), call_options).ok()) {
      return {};
    }
  }
  return task_id;
}

OperationOutcome ExecuteScenario(a2a::client::A2AClient* client, std::string_view scenario, int index,
                                 const FocusedWireFixture& fixture, std::string_view follow_up_task_id = {},
                                 int stream_hold_ms = 0) {
  const a2a::client::CallOptions call_options = MakeCallOptions();
  if (scenario == kScenarioSendMessageCreateTask) {
    return MakeOutcome(
        HasCreatedTask(client->SendMessage(MakeCreateTaskRequest(index, kCreateTaskMessagePrefix), call_options)));
  }
  if (scenario == kScenarioGetTaskExistingTask) {
    lf::a2a::v1::GetTaskRequest request;
    request.set_id(fixture.task_id);
    return MakeOutcome(client->GetTask(request, call_options).ok());
  }
  if (scenario == kScenarioCancelTaskWorkingTask) {
    const std::string task_id = SeedTask(client, BuildId("wire-cancel-seed", index), call_options);
    if (task_id.empty()) {
      return {};
    }
    lf::a2a::v1::CancelTaskRequest request;
    request.set_id(task_id);
    return MakeOutcome(client->CancelTask(request, call_options).ok());
  }
  if (IsListScenario(scenario)) {
    (void)index;
    a2a::client::ListTasksRequest request;
    if (scenario == kScenarioListTasksWithPagination) {
      request.page_size = kListPageSize;
    }
    return MakeOutcome(client->ListTasks(request, call_options).ok());
  }
  if (ScenarioHistoryDepth(scenario) > 0) {
    if (follow_up_task_id.empty()) {
      return {};
    }
    return MakeOutcome(
        client->SendMessage(MakeSendRequest(BuildId("wire-follow-up", index), follow_up_task_id), call_options).ok());
  }
  if (scenario == kScenarioGetTaskMissingTaskError) {
    lf::a2a::v1::GetTaskRequest request;
    request.set_id(BuildId("wire-missing", index));
    return MakeOutcome(!client->GetTask(request, call_options).ok());
  }
  if (scenario == kScenarioSendStreamingMessageFiniteStream ||
      scenario == kScenarioSendStreamingMessageFiniteStreamSharedClient) {
    return ExecuteWireStreaming(client, index, call_options);
  }
  if (scenario == kScenarioSubscribeToTaskFirstEventLatency ||
      scenario == kScenarioSubscribeToTaskFirstEventLatencySharedClient) {
    return ExecuteWireSubscribeFirstEvent(client, index, call_options);
  }
  if (scenario == kScenarioIdleStreamClientCancellationLatency) {
    return ExecuteIdleStreamClientCancellation(client, index, call_options, stream_hold_ms);
  }
  if (scenario == kScenarioPushConfigCreate) {
    return MakeOutcome(ExecuteWirePushCreate(client, index, fixture.task_id, call_options));
  }
  if (scenario == kScenarioPushConfigGet) {
    return MakeOutcome(ExecuteWirePushGet(client, fixture.task_id, fixture.config_id, call_options));
  }
  if (scenario == kScenarioPushConfigList) {
    return MakeOutcome(ExecuteWirePushList(client, fixture.task_id, call_options));
  }
  if (scenario == kScenarioPushConfigDelete) {
    if (index < 0 || static_cast<std::size_t>(index) >= fixture.delete_fixtures.size()) {
      return {};
    }
    const DeleteFixture& delete_fixture = fixture.delete_fixtures[static_cast<std::size_t>(index)];
    return MakeOutcome(ExecuteWirePushDelete(client, delete_fixture.task_id, delete_fixture.config_id, call_options));
  }
  return {};
}

bool IsSharedClientWireScenario(std::string_view scenario) {
  return scenario == kScenarioSendStreamingMessageFiniteStreamSharedClient ||
         scenario == kScenarioSubscribeToTaskFirstEventLatencySharedClient;
}

bool UsesSharedHttpClient(std::string_view scenario) {
  return scenario == kScenarioIdleStreamClientCancellationLatency || IsSharedClientWireScenario(scenario);
}

bool IsStreamingWireScenario(std::string_view scenario) {
  return scenario == kScenarioSendStreamingMessageFiniteStream ||
         scenario == kScenarioSubscribeToTaskFirstEventLatency ||
         scenario == kScenarioIdleStreamClientCancellationLatency || IsSharedClientWireScenario(scenario);
}

std::vector<std::unique_ptr<a2a::client::A2AClient>> MakeMeasuredClients(const WireOptions& options, int client_count) {
  std::vector<std::unique_ptr<a2a::client::A2AClient>> clients;
  clients.reserve(static_cast<std::size_t>(client_count));
  for (int worker_index = 0; worker_index < client_count; ++worker_index) {
    clients.push_back(MakeClient(options));
  }
  return clients;
}

bool IsComparableReadScenario(std::string_view scenario) {
  return IsListScenario(scenario) || scenario == kScenarioGetTaskExistingTask;
}

bool SupportsAsyncClient(std::string_view scenario) {
  return IsComparableReadScenario(scenario) || scenario == kScenarioSendMessageCreateTask;
}

// Each lane has one outstanding callback, matching the sync driver's in-flight
// budget without dedicating a blocked worker thread to every request.
class AsyncWireMeasurement final {
 public:
  AsyncWireMeasurement(const WireOptions& options, const std::string& scenario,
                       const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients,
                       const FocusedWireFixture& fixture, std::string_view message_id_prefix = kCreateTaskMessagePrefix)
      : options_(options),
        scenario_(scenario),
        clients_(clients),
        fixture_(fixture),
        message_id_prefix_(message_id_prefix),
        lanes_(clients.size()),
        next_(static_cast<int>(clients.size())) {}

  ScenarioResult Run() {
    const auto started = std::chrono::steady_clock::now();
    deadline_ = started + std::chrono::duration<double>(options_.duration_seconds);
    for (std::size_t lane = 0; lane < lanes_.size(); ++lane) {
      lanes_[lane].latencies.reserve(static_cast<std::size_t>(options_.requests) / lanes_.size());
      Start(lane, static_cast<int>(lane));
    }
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, [this] { return retired_ == lanes_.size(); });
    }
    ScenarioResult result;
    result.scenario = scenario_;
    result.measured_duration_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    for (auto& lane : lanes_) {
      result.success += static_cast<int>(lane.latencies.size());
      result.errors += lane.errors;
      result.latencies.insert(result.latencies.end(), lane.latencies.begin(), lane.latencies.end());
    }
    result.operations = result.success + result.errors;
    result.event_count = result.success;
    result.throughput =
        static_cast<double>(result.success) / std::max(result.measured_duration_seconds, kMinElapsedSeconds);
    std::ranges::sort(result.latencies);
    return result;
  }

 private:
  struct Lane final {
    std::vector<double> latencies;
    int errors = 0;
  };

  void Record(std::size_t lane, std::chrono::steady_clock::time_point started, bool ok) {
    if (ok) {
      lanes_[lane].latencies.push_back(
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    } else {
      ++lanes_[lane].errors;
    }
  }

  a2a::core::Result<a2a::core::AsyncHandle> Submit(std::size_t lane, int index,
                                                   std::chrono::steady_clock::time_point started) {
    auto complete = [this, lane, started](bool ok) {
      Record(lane, started, ok);
      Start(lane, NextOperationIndex());
    };
    auto completion = [complete](const auto& result) { complete(result.ok()); };
    auto client = clients_[lane]->Async();
    const auto call_options = MakeCallOptions();
    if (scenario_ == kScenarioSendMessageCreateTask) {
      return client.SendMessage(
          MakeCreateTaskRequest(index, message_id_prefix_),
          [complete](const a2a::core::Result<lf::a2a::v1::SendMessageResponse>& response) {
            complete(HasCreatedTask(response));
          },
          call_options);
    }
    if (scenario_ == kScenarioGetTaskExistingTask) {
      lf::a2a::v1::GetTaskRequest request;
      request.set_id(fixture_.task_id);
      return client.GetTask(request, completion, call_options);
    }
    a2a::client::ListTasksRequest request;
    if (scenario_ == kScenarioListTasksWithPagination) {
      request.page_size = kListPageSize;
    }
    return client.ListTasks(request, completion, call_options);
  }

  int NextOperationIndex() {
    if (options_.duration_seconds > 0.0 && std::chrono::steady_clock::now() >= deadline_) {
      return options_.requests;
    }
    return next_.fetch_add(1, std::memory_order_relaxed);
  }

  void Start(std::size_t lane, int index) {
    for (; index < options_.requests; index = NextOperationIndex()) {
      const auto started = std::chrono::steady_clock::now();
      if (Submit(lane, index, started).ok()) {
        return;
      }
      Record(lane, started, false);
    }
    std::lock_guard lock(mutex_);
    ++retired_;
    ready_.notify_one();
  }

  const WireOptions& options_;
  const std::string& scenario_;
  const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients_;
  const FocusedWireFixture& fixture_;
  std::string_view message_id_prefix_;
  std::vector<Lane> lanes_;
  std::atomic<int> next_;
  std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::size_t retired_ = 0;
};

int WarmTaskCreationClients(const WireOptions& options, const std::string& scenario,
                            const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients,
                            const FocusedWireFixture& fixture) {
  if (options.warmup_seconds <= 0.0) {
    return 0;
  }
  if (options.client_mode == kAsyncClient) {
    auto warmup_options = options;
    warmup_options.requests = static_cast<int>(clients.size());
    warmup_options.duration_seconds = 0.0;
    return AsyncWireMeasurement(warmup_options, scenario, clients, fixture, kWarmupCreateTaskMessagePrefix)
        .Run()
        .errors;
  }
  int errors = 0;
  for (std::size_t lane = 0; lane < clients.size(); ++lane) {
    const auto request = MakeCreateTaskRequest(static_cast<int>(lane), kWarmupCreateTaskMessagePrefix);
    if (!HasCreatedTask(clients[lane]->SendMessage(request, MakeCallOptions()))) {
      ++errors;
    }
  }
  return errors;
}

OperationOutcome ExecuteMeasuredWireOperation(const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients,
                                              const std::string& scenario,
                                              const std::vector<std::string>& follow_up_task_ids,
                                              const FocusedWireFixture& focused_fixture,
                                              bool use_shared_http_stream_client, int worker_index, int index,
                                              int stream_hold_ms) {
  const std::string_view task_id =
      follow_up_task_ids.empty() ? std::string_view{} : follow_up_task_ids[static_cast<std::size_t>(index)];
  const std::size_t client_index = use_shared_http_stream_client ? 0U : static_cast<std::size_t>(worker_index);
  return ExecuteScenario(clients[client_index].get(), scenario, index, focused_fixture, task_id, stream_hold_ms);
}

void WarmSyncClients(const WireOptions& options, const std::string& scenario,
                     const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients) {
  const auto warmup_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(options.warmup_seconds);
  int warmup_index = -1;
  std::size_t warmed_clients = 0;
  while (options.client_mode == kSyncClient && options.warmup_seconds > 0.0 &&
         (warmed_clients < clients.size() || std::chrono::steady_clock::now() < warmup_end)) {
    auto* warmup_client = clients[warmed_clients % clients.size()].get();
    ++warmed_clients;
    const auto call_options = MakeCallOptions();
    FocusedWireFixture warmup_fixture;
    if (!PrepareFocusedWireFixture(warmup_client, scenario, 1, BuildId("wire-warmup-fixture", warmup_index),
                                   call_options, &warmup_fixture)) {
      break;
    }
    const int history_depth = ScenarioHistoryDepth(scenario);
    if (history_depth > 0) {
      const std::string task_id = SeedTaskAtHistoryDepth(warmup_client, BuildId("wire-follow-warmup", warmup_index),
                                                         history_depth, call_options);
      (void)ExecuteScenario(warmup_client, scenario, warmup_index, warmup_fixture, task_id);
    } else {
      const int operation_index = scenario == kScenarioPushConfigDelete ? 0 : warmup_index;
      (void)ExecuteScenario(warmup_client, scenario, operation_index, warmup_fixture, {}, options.stream_hold_ms);
    }
    --warmup_index;
  }
}

ScenarioResult RunPreparedWireScenario(const WireOptions& options, const std::string& scenario,
                                       const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients,
                                       const FocusedWireFixture& focused_fixture,
                                       const std::vector<std::string>& follow_up_task_ids,
                                       bool use_shared_http_client) {
  if (options.client_mode == kAsyncClient) {
    return AsyncWireMeasurement(options, scenario, clients, focused_fixture).Run();
  }
  return RunMeasuredScenario(scenario, options.requests, options.concurrency, options.duration_seconds,
                             [&clients, &scenario, &follow_up_task_ids, &focused_fixture, use_shared_http_client,
                              &options](int worker_index, int index) {
                               return ExecuteMeasuredWireOperation(clients, scenario, follow_up_task_ids,
                                                                   focused_fixture, use_shared_http_client,
                                                                   worker_index, index, options.stream_hold_ms);
                             });
}

ScenarioResult WarmReadClients(const WireOptions& options, const std::string& scenario,
                               const std::vector<std::unique_ptr<a2a::client::A2AClient>>& clients,
                               const FocusedWireFixture& fixture) {
  // Even a very short warmup must visit every measured connection.
  if (options.client_mode == kSyncClient) {
    for (const auto& client : clients) {
      (void)ExecuteScenario(client.get(), scenario, 0, fixture);
    }
  }
  auto warmup_options = options;
  warmup_options.requests = kWarmupRequestLimit;
  warmup_options.duration_seconds = options.warmup_seconds;
  return RunPreparedWireScenario(warmup_options, scenario, clients, fixture, {}, false);
}

ScenarioResult RunWireScenario(const WireOptions& options, const std::string& scenario) {
  const int worker_count = std::min(options.concurrency, options.requests);
  const bool use_shared_http_client = UsesSharedHttpClient(scenario) && options.transport != kGrpcTransport;
  const int client_count = use_shared_http_client ? 1 : worker_count;
  auto clients = MakeMeasuredClients(options, client_count);
  const bool uses_fixed_warmup = scenario == kScenarioSendMessageCreateTask && options.store_backend == kInMemoryStore;
  const bool uses_read_warmup = IsComparableReadScenario(scenario);
  if (!uses_fixed_warmup && !uses_read_warmup) {
    WarmSyncClients(options, scenario, clients);
  }

  const a2a::client::CallOptions fixture_call_options = MakeCallOptions();
  FocusedWireFixture focused_fixture;
  if (!options.fixed_task_id.empty()) {
    focused_fixture.task_id = options.fixed_task_id;
  } else if (!PrepareFocusedWireFixture(clients.front().get(), scenario, options.requests, "wire-measured-fixture",
                                        fixture_call_options, &focused_fixture)) {
    ScenarioResult failed;
    failed.scenario = scenario;
    failed.operations = options.requests;
    failed.errors = options.requests;
    return failed;
  }
  if (IsListScenario(scenario)) {
    if (!SeedListFixture(clients.front().get(), fixture_call_options)) {
      ScenarioResult failed;
      failed.scenario = scenario;
      failed.operations = options.requests;
      failed.errors = options.requests;
      return failed;
    }
  }

  std::vector<std::string> follow_up_task_ids;
  const int history_depth = ScenarioHistoryDepth(scenario);
  if (history_depth > 0) {
    follow_up_task_ids.reserve(static_cast<std::size_t>(options.requests));
    const a2a::client::CallOptions call_options = MakeCallOptions();
    for (int index = 0; index < options.requests; ++index) {
      std::string task_id = SeedTaskAtHistoryDepth(clients.front().get(), BuildId("wire-follow-fixture", index),
                                                   history_depth, call_options);
      if (task_id.empty()) {
        ScenarioResult failed;
        failed.scenario = scenario;
        failed.operations = options.requests;
        failed.errors = options.requests;
        return failed;
      }
      follow_up_task_ids.push_back(std::move(task_id));
    }
  }

  if (uses_fixed_warmup) {
    const int warmup_errors = WarmTaskCreationClients(options, scenario, clients, focused_fixture);
    if (warmup_errors != 0) {
      std::cerr << kTaskCreationWarmupError << warmup_errors << '\n';
      ScenarioResult failed;
      failed.scenario = scenario;
      failed.errors = warmup_errors;
      return failed;
    }
  } else if (uses_read_warmup && options.warmup_seconds > 0.0) {
    auto warmup = WarmReadClients(options, scenario, clients, focused_fixture);
    if (warmup.errors != 0) {
      return warmup;
    }
  }
  // Keep warmed clients alive; fixture setup and warmup are outside timing.
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
  if (!ResetServerSubscriptionDiagnostics(options)) {
    ScenarioResult failed;
    failed.scenario = scenario;
    failed.operations = options.requests;
    failed.errors = options.requests;
    return failed;
  }
  (void)a2a::core::subscription_diagnostics::TakeSnapshot();
#endif
  ScenarioResult result =
      RunPreparedWireScenario(options, scenario, clients, focused_fixture, follow_up_task_ids, use_shared_http_client);
#if defined(__linux__)
  result.client_process_thread_count = static_cast<int>(
      std::distance(std::filesystem::directory_iterator("/proc/self/task"), std::filesystem::directory_iterator{}));
#endif
  return result;
}

ScalabilityResult RunScalabilityWire(const WireOptions& options, std::string_view scenario) {
  const int shards = (options.concurrency + options.client_shard_size - 1) / options.client_shard_size;
  const auto clients = MakeMeasuredClients(options, shards);
  auto call_options = MakeCallOptions();
  const auto hold = std::chrono::milliseconds(options.stream_hold_ms);
  call_options.timeout = kScalabilityCallTimeout;
  if (scenario == kScenarioLongLivedSubscription) {
    call_options.timeout =
        kScalabilityCallTimeout + hold +
        std::chrono::ceil<std::chrono::milliseconds>(std::chrono::duration<double>(options.duration_seconds));
  }
  std::string task_id;
  if (scenario != kScenarioSendStreamingMessageFiniteStream) {
    task_id = SeedTask(clients.front().get(), kScalabilityFixture, call_options);
    if (task_id.empty()) {
      ScalabilityResult failed;
      failed.result.scenario = scenario;
      failed.fixture_failed = true;
      return failed;
    }
  }
  ScalabilityMeasurementOptions settings{.scenario = scenario,
                                         .task_id = task_id,
                                         .concurrency = options.concurrency,
                                         .requests = options.requests,
                                         .duration = std::chrono::duration<double>(options.warmup_seconds),
                                         .stream_hold = hold,
                                         .message_prefix = kScalabilityWarmup,
                                         .coordinators = options.client_coordinators};
  if (scenario == kScenarioLongLivedSubscription) {
    settings.scenario = kScenarioGetTaskExistingTask;
  }
  using namespace a2a::tests::sut;
  call_options.headers.emplace(kPerformancePhaseHeader, kPerformanceWarmupPhase);
  auto warmup =
      options.warmup_seconds > 0.0 ? MeasureScalability(settings, clients, call_options) : ScalabilityResult{};
  call_options.headers[kPerformancePhaseHeader] = kPerformanceMeasuredPhase;
  settings.scenario = scenario;
  settings.duration = std::chrono::duration<double>(options.duration_seconds);
  settings.message_prefix = kScalabilityMeasured;
  auto result = MeasureScalability(settings, clients, call_options);
  result.warmup_errors = std::move(warmup.errors);
  result.warmup_operations = warmup.result.operations;
  return result;
}

bool IsScalabilityScenario(std::string_view scenario) {
  return scenario == kScenarioGetTaskExistingTask || scenario == kScenarioGetTaskSuspended ||
         scenario == kScenarioSendStreamingMessageFiniteStream || scenario == kScenarioLongLivedSubscription;
}

bool ValidateScalabilityOptions(const WireOptions& options) {
  const bool valid_scenario = options.scenarios.size() == 1 && IsScalabilityScenario(options.scenarios.front());
  const bool valid_duration = options.duration_seconds > 0.0 && options.duration_seconds <= kMaxScalabilitySeconds &&
                              options.warmup_seconds >= 0.0 && options.warmup_seconds <= kMaxScalabilitySeconds;
  const bool valid_clients = options.client_shard_size > 0 && options.client_shard_size <= kMaxClientShardSize &&
                             options.concurrency > 0 && options.concurrency <= kMaxScalabilityConcurrency;
  const bool valid_budget = options.requests == 0 || options.requests >= options.concurrency;
  const bool valid_coordinators = options.client_coordinators > 0 &&
                                  options.client_coordinators <= kMaxClientCoordinators &&
                                  options.client_coordinators <= options.concurrency;
  const bool valid = valid_coordinators && valid_scenario && valid_duration && valid_clients && valid_budget &&
                     options.port > 0 && options.fixed_task_id.empty() && options.stream_hold_ms > 0;
  if (!valid) {
    std::cerr << kScalabilityOptionsError << '\n';
  }
  return valid;
}

bool IsPushConfigWireScenario(std::string_view scenario) {
  return scenario == kScenarioPushConfigCreate || scenario == kScenarioPushConfigGet ||
         scenario == kScenarioPushConfigList || scenario == kScenarioPushConfigDelete;
}

bool IsWireScenario(std::string_view scenario, std::string_view transport) {
  if (IsSharedClientWireScenario(scenario)) {
    return transport != kGrpcTransport;
  }
  const bool supported_core = scenario == kScenarioSendMessageCreateTask || scenario == kScenarioGetTaskExistingTask ||
                              scenario == kScenarioCancelTaskWorkingTask ||
                              scenario == kScenarioListTasksNoPagination ||
                              scenario == kScenarioListTasksWithPagination || ScenarioHistoryDepth(scenario) > 0 ||
                              scenario == kScenarioGetTaskMissingTaskError;
  if (supported_core) {
    return true;
  }
  return IsStreamingWireScenario(scenario) || IsPushConfigWireScenario(scenario);
}

bool ParseScenarios(std::string_view value, WireOptions* options) {
  options->scenarios = SplitCsv(value);
  if (options->scenarios.empty()) {
    std::cerr << "scenario selection must not be empty\n";
    return false;
  }
  return true;
}

bool ValidateOptions(const WireOptions& options) {
  if (options.client_mode == kScalabilityClient) {
    return ValidateScalabilityOptions(options);
  }
  if (!options.fixed_task_id.empty() &&
      (options.scenarios.size() != 1 || options.scenarios.front() != kScenarioGetTaskExistingTask)) {
    std::cerr << kFixedTaskIdFlag << " requires an explicit GetTask_ExistingTask scenario\n";
    return false;
  }
  for (const std::string& scenario : options.scenarios) {
    if (!IsWireScenario(scenario, options.transport) ||
        (options.client_mode == kAsyncClient && !SupportsAsyncClient(scenario))) {
      std::cerr << "unsupported wire scenario: " << scenario << '\n';
      return false;
    }
  }
  return options.requests > 0 && options.concurrency > 0 && options.port > 0 && options.stream_hold_ms >= 0 &&
         (options.client_mode == kSyncClient || options.client_mode == kAsyncClient);
}

bool ParseArgs(int argc, char** argv, WireOptions* options) {
  for (int index = 1; index < argc; ++index) {
    const std::string_view arg(argv[index]);
    if (!HasArgumentValue(index, argc)) {
      std::cerr << "unknown or incomplete argument: " << arg << '\n';
      return false;
    }
    const char* raw_value = argv[++index];
    const std::string_view value(raw_value);
    if (arg == "--transport") {
      options->transport = value;
    } else if (arg == "--store-backend") {
      options->store_backend = value;
    } else if (arg == "--host") {
      options->host = value;
    } else if (arg == "--port") {
      options->port = std::atoi(raw_value);
    } else if (arg == "--requests") {
      options->requests = std::atoi(raw_value);
    } else if (arg == "--concurrency") {
      options->concurrency = std::atoi(raw_value);
    } else if (arg == "--client-mode") {
      options->client_mode = value;
    } else if (arg == "--stream-hold-ms") {
      options->stream_hold_ms = std::atoi(raw_value);
    } else if (arg == "--warmup-seconds") {
      options->warmup_seconds = std::atof(raw_value);
    } else if (arg == "--duration-seconds") {
      options->duration_seconds = std::atof(raw_value);
    } else if (arg == kShardSizeFlag) {
      options->client_shard_size = std::atoi(raw_value);
    } else if (arg == kCoordinatorsFlag) {
      options->client_coordinators = std::atoi(raw_value);
    } else if (arg == kFixedTaskIdFlag) {
      options->fixed_task_id = value;
    } else if (arg == "--scenarios") {
      if (!ParseScenarios(value, options)) {
        return false;
      }
    } else {
      std::cerr << "unknown or incomplete argument: " << arg << '\n';
      return false;
    }
  }
  return ValidateOptions(*options);
}

std::vector<std::string> SelectedScenarios(const WireOptions& options) {
  if (!options.scenarios.empty()) {
    return options.scenarios;
  }
  if (options.client_mode == kAsyncClient) {
    return {std::string(kScenarioSendMessageCreateTask), std::string(kScenarioGetTaskExistingTask),
            std::string(kScenarioListTasksNoPagination), std::string(kScenarioListTasksWithPagination)};
  }
  std::vector<std::string> scenarios = {std::string(kScenarioListTasksNoPagination),
                                        std::string(kScenarioListTasksWithPagination),
                                        std::string(kScenarioSendMessageCreateTask),
                                        std::string(kScenarioGetTaskExistingTask),
                                        std::string(kScenarioCancelTaskWorkingTask),
                                        std::string(kScenarioSendMessageFollowUpExistingTask),
                                        std::string(kScenarioSendMessageFollowUpAtHistoryDepth),
                                        std::string(kScenarioGetTaskMissingTaskError),
                                        std::string(kScenarioSendStreamingMessageFiniteStream),
                                        std::string(kScenarioSubscribeToTaskFirstEventLatency),
                                        std::string(kScenarioIdleStreamClientCancellationLatency),
                                        std::string(kScenarioPushConfigCreate),
                                        std::string(kScenarioPushConfigGet),
                                        std::string(kScenarioPushConfigList),
                                        std::string(kScenarioPushConfigDelete)};
  if (options.transport != kGrpcTransport) {
    scenarios.emplace_back(kScenarioSendStreamingMessageFiniteStreamSharedClient);
    scenarios.emplace_back(kScenarioSubscribeToTaskFirstEventLatencySharedClient);
  }
  return scenarios;
}

std::string TransportPath(std::string_view transport) {
  if (transport == kGrpcTransport) {
    return "wire_grpc";
  }
  if (transport == kJsonRpcTransport) {
    return "wire_jsonrpc";
  }
  return "wire_http_json";
}

google::protobuf::Struct BuildResultObject(const WireOptions& options, const ScenarioResult& result
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
                                           ,
                                           const a2a::core::subscription_diagnostics::Snapshot& client_diagnostics
#endif
) {
  google::protobuf::Struct object;
  PopulateCommonResultFields(&object, result.scenario, options.transport, options.store_backend, options.concurrency,
                             result);
  SetIntegerField(&object, "configured_requests", options.requests);
  auto client_mode = IsStreamingWireScenario(result.scenario) ? kObserverClient : std::string_view(options.client_mode);
  if (options.client_mode == kScalabilityClient) {
    client_mode = kAsyncClient;
  }
  SetStringField(&object, kClientExecutionModeField, client_mode);
  SetIntegerField(&object, "stream_hold_ms", options.stream_hold_ms);
  const int history_depth = ScenarioHistoryDepth(result.scenario);
  if (history_depth > 0) {
    SetIntegerField(&object, "history_depth", history_depth);
  }
  SetNumberField(&object, "configured_duration_seconds", options.duration_seconds);
  SetNumberField(&object, "measured_duration_seconds", result.measured_duration_seconds);
  if (IsStreamingWireScenario(result.scenario) && options.transport != kGrpcTransport) {
    SetIntegerField(&object, "client_process_thread_count", result.client_process_thread_count);
  }
  SetStringField(&object, "driver_type", kWireDriverType);
  SetStringField(&object, "transport_path", TransportPath(options.transport));
  if (IsComparableReadScenario(result.scenario) && result.errors == 0 && result.measured_duration_seconds > 0.0) {
    const auto total_latency_ms = std::accumulate(result.latencies.begin(), result.latencies.end(), 0.0);
    const auto measurement_ms =
        std::chrono::duration<double, std::milli>(std::chrono::duration<double>(result.measured_duration_seconds));
    SetNumberField(&object, kMeanOutstandingField, total_latency_ms / measurement_ms.count());
  }
  AddLatencyField(&object, result);
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
  google::protobuf::Struct diagnostics;
  for (std::size_t index = 0; index < client_diagnostics.size(); ++index) {
    google::protobuf::Struct aggregate;
    SetNumberField(&aggregate, "count", static_cast<double>(client_diagnostics[index].count));
    SetNumberField(&aggregate, "total_ns", static_cast<double>(client_diagnostics[index].elapsed_nanoseconds));
    SetNumberField(&aggregate, "max_ns", static_cast<double>(client_diagnostics[index].maximum_nanoseconds));
    (*diagnostics.mutable_fields())[std::string(a2a::core::subscription_diagnostics::kPhaseNames[index])]
        .mutable_struct_value()
        ->Swap(&aggregate);
  }
  (*object.mutable_fields())["client_subscription_diagnostics"].mutable_struct_value()->Swap(&diagnostics);
#endif
  return object;
}

void WriteResultJson(const WireOptions& options, const ScenarioResult& result, bool first
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
                     ,
                     const a2a::core::subscription_diagnostics::Snapshot& client_diagnostics
#endif
) {
  if (!first) {
    std::cout << ",\n";
  }
  const auto json = a2a::core::MessageToJson(BuildResultObject(options, result
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
                                                               ,
                                                               client_diagnostics
#endif
                                                               ));
  std::cout << "  " << (json.ok() ? json.value() : "{}");
}

google::protobuf::Struct ErrorDetailsJson(const ErrorSample& sample) {
  google::protobuf::Struct entry;
  SetIntegerField(&entry, kErrorCountField, sample.count);
  const auto& error = sample.error;
  SetIntegerField(&entry, kErrorCodeField, static_cast<int>(error.code()));
  SetStringField(&entry, kErrorMessageField, error.message());
  if (const auto& status = error.http_status(); status.has_value()) {
    SetIntegerField(&entry, kErrorHttpStatusField, status.value());
  }
  if (const auto& protocol_code = error.protocol_code(); protocol_code.has_value()) {
    SetStringField(&entry, kErrorProtocolCodeField, protocol_code.value());
  }
  if (const auto& transport = error.transport(); transport.has_value()) {
    SetStringField(&entry, kErrorTransportField, transport.value());
  }
  return entry;
}

int WriteErrorBreakdown(google::protobuf::Struct* result, std::string_view field, const ErrorBreakdown& stats,
                        bool write_counts) {
  auto* breakdown = (*result->mutable_fields())[std::string(field)].mutable_struct_value();
  int total = 0;
  for (std::size_t index = 0; index < stats.size(); ++index) {
    if (write_counts) {
      SetIntegerField(result, kErrorFields[index], stats[index].count);
    }
    if (stats[index].count > 0) {
      auto* entry = (*breakdown->mutable_fields())[kErrorFields[index]].mutable_struct_value();
      SetIntegerField(entry, kErrorCountField, stats[index].count);
      auto* samples = (*entry->mutable_fields())[kErrorSamplesField].mutable_list_value();
      for (const auto& sample : stats[index].samples) {
        *samples->add_values()->mutable_struct_value() = ErrorDetailsJson(sample);
      }
      total += stats[index].count;
    }
  }
  return total;
}

void WriteScalabilityJson(const WireOptions& options) {
  a2a::core::async_detail::IncreaseOperationCapacityForBenchmark(static_cast<std::size_t>(options.concurrency) *
                                                                 kAsyncOperationSlotsPerLane);
  const auto measurements = RunScalabilityWire(options, options.scenarios.front());
  auto object = BuildResultObject(options, measurements.result
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
                                  ,
                                  a2a::core::subscription_diagnostics::TakeSnapshot()
#endif
  );
  SetIntegerField(&object, kCompletedInWindowField, measurements.completed_in_window);
  SetIntegerField(&object, kPeakOutstandingField, measurements.peak_outstanding);
  SetNumberField(&object, kMeanOutstandingField, measurements.mean_outstanding);
  SetNumberField(&object, kMeanEstablishedField, measurements.mean_established);
  SetIntegerField(&object, kPeakEstablishedField, measurements.peak_established);
#if defined(__linux__)
  SetNumberField(&object, kCoordinatorCpuField, measurements.coordinator_cpu_seconds);
  SetNumberField(&object, kBusiestCoordinatorCpuField, measurements.busiest_coordinator_cpu_seconds);
#endif
  WriteErrorBreakdown(&object, kMeasuredBreakdownField, measurements.errors, true);
  SetIntegerField(&object, kWarmupOperationsField, measurements.warmup_operations);
  if (options.warmup_seconds > 0) {
    const auto& scenario = options.scenarios.front();
    SetStringField(
        &object, kWarmupScenarioField,
        scenario == kScenarioLongLivedSubscription ? kScenarioGetTaskExistingTask : std::string_view(scenario));
  }
  SetIntegerField(&object, kWarmupErrorsField,
                  WriteErrorBreakdown(&object, kWarmupBreakdownField, measurements.warmup_errors, false));
  (*object.mutable_fields())[kRequestLimitReachedField].set_bool_value(measurements.request_limit_reached);
  (*object.mutable_fields())[kFixtureFailedField].set_bool_value(measurements.fixture_failed);
  const auto json = a2a::core::MessageToJson(object);
  std::cout << "[\n  " << (json.ok() ? json.value() : "{}") << "\n]\n";
}

}  // namespace

int main(int argc, char** argv) {
  WireOptions options;
  if (!ParseArgs(argc, argv, &options)) {
    return kUsageExitCode;
  }
  if ((options.transport != kGrpcTransport && options.transport != kJsonRpcTransport &&
       options.transport != kHttpJsonTransport) ||
      (options.store_backend != kInMemoryStore && options.store_backend != kPostgresStore)) {
    std::cerr << "unsupported transport or store backend\n";
    return kUsageExitCode;
  }
  if (options.client_mode == kScalabilityClient) {
    WriteScalabilityJson(options);
    return 0;
  }
  std::cout << "[\n";
  bool first = true;
  for (const std::string& scenario : SelectedScenarios(options)) {
    const auto result = RunWireScenario(options, scenario);
    WriteResultJson(options, result, first
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
                    ,
                    a2a::core::subscription_diagnostics::TakeSnapshot()
#endif
    );
    first = false;
  }
  std::cout << "\n]\n";
  return 0;
}
