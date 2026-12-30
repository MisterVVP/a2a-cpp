// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include "a2a/server/rest_transport.h"

#include <google/protobuf/struct.pb.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "a2a/core/error.h"
#include "a2a/core/http_constants.h"
#include "a2a/core/http_utils.h"
#include "a2a/core/protocol_codes.h"
#include "a2a/core/protocol_error_messages.h"
#include "a2a/core/protocol_error_reasons.h"
#include "a2a/core/protocol_errors.h"
#include "a2a/core/protocol_methods.h"
#include "a2a/core/protojson.h"
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
#include "core/subscription_diagnostics.h"
#endif
#include "a2a/core/task_states.h"
#include "a2a/server/http_adapter.h"
#include "transport_components.h"

namespace a2a::server {
namespace {

constexpr const char* kEmptyStreamingWriteMessage = "Transport write returned zero bytes while streaming SSE";
constexpr const char* kMissingStreamSessionMessage = "Streaming response session is missing";
constexpr const char* kMissingSubscriptionSessionMessage = "Subscription response session is missing";
constexpr const char* kUnexpectedExtendedCardDispatch = "Extended agent card is handled by the server transport";
constexpr const char* kUnsupportedDispatchMessage = "Unsupported dispatcher operation";
constexpr const char* kInvalidListTasksParametersMessage = "ListTasks request parameters are invalid";
constexpr std::string_view kTrueQueryValue = "true";
constexpr std::string_view kTaskResourcePattern = "/tasks/{id}";
constexpr std::string_view kTaskCancelPattern = "/tasks/{id}:cancel";
constexpr std::string_view kPushConfigCollectionPattern = "/tasks/{task_id}/pushNotificationConfigs";
constexpr std::string_view kPushConfigResourcePattern = "/tasks/{task_id}/pushNotificationConfigs/{id}";
constexpr std::string_view kErrorSerializationFailureBody =
    R"({"error":{"code":500,"status":"INTERNAL","message":"Failed to serialize error"}})";

template <std::size_t MessageSize>
[[nodiscard]] core::Error InternalResponsePayloadMismatch(const std::array<char, MessageSize>& message) {
  return core::Error::Internal(core::protocol_error_messages::ToString(message));
}

const std::array<RestRoute, 11> kRoutes = {
    RestRoute{.method = core::http::kMethodPost,
              .path_pattern = RestEndpointPaths::kSendMessage,
              .operation = DispatcherOperation::kSendMessage},
    RestRoute{.method = core::http::kMethodPost,
              .path_pattern = RestEndpointPaths::kSendStreamingMessage,
              .operation = DispatcherOperation::kSendStreamingMessage},
    RestRoute{.method = core::http::kMethodGet,
              .path_pattern = kTaskResourcePattern,
              .operation = DispatcherOperation::kGetTask},
    RestRoute{.method = core::http::kMethodGet,
              .path_pattern = RestEndpointPaths::kTaskCollection,
              .operation = DispatcherOperation::kListTasks},
    RestRoute{.method = core::http::kMethodPost,
              .path_pattern = kTaskCancelPattern,
              .operation = DispatcherOperation::kCancelTask},
    RestRoute{.method = core::http::kMethodGet,
              .path_pattern = RestEndpointPaths::kTaskSubscribePath,
              .operation = DispatcherOperation::kSubscribeTask},
    RestRoute{.method = core::http::kMethodPost,
              .path_pattern = RestEndpointPaths::kTaskSubscribePath,
              .operation = DispatcherOperation::kSubscribeTask},
    RestRoute{.method = core::http::kMethodPost,
              .path_pattern = kPushConfigCollectionPattern,
              .operation = DispatcherOperation::kCreateTaskPushNotificationConfig},
    RestRoute{.method = core::http::kMethodGet,
              .path_pattern = kPushConfigResourcePattern,
              .operation = DispatcherOperation::kGetTaskPushNotificationConfig},
    RestRoute{.method = core::http::kMethodGet,
              .path_pattern = kPushConfigCollectionPattern,
              .operation = DispatcherOperation::kListTaskPushNotificationConfigs},
    RestRoute{.method = core::http::kMethodDelete,
              .path_pattern = kPushConfigResourcePattern,
              .operation = DispatcherOperation::kDeleteTaskPushNotificationConfig},
};

std::optional<std::string_view> ParseTaskIdFromPath(std::string_view path, bool for_cancel) {
  if (!path.starts_with(RestEndpointPaths::kTaskResourcePrefix)) {
    return std::nullopt;
  }

  auto suffix = path.substr(RestEndpointPaths::kTaskResourcePrefix.size());
  if (suffix.empty()) {
    return std::nullopt;
  }

  if (for_cancel) {
    if (!suffix.ends_with(RestEndpointPaths::kTaskCancelSuffix)) {
      return std::nullopt;
    }
    suffix.remove_suffix(RestEndpointPaths::kTaskCancelSuffix.size());
  } else if (suffix.ends_with(RestEndpointPaths::kTaskCancelSuffix) ||
             suffix.ends_with(RestEndpointPaths::kTaskSubscribeSuffix)) {
    return std::nullopt;
  }

  if (suffix.empty() || suffix.find('/') != std::string_view::npos) {
    return std::nullopt;
  }

  return suffix;
}

std::optional<std::string> ParseTaskIdFromActionPath(std::string_view path, std::string_view action_suffix) {
  if (!path.starts_with(RestEndpointPaths::kTaskResourcePrefix) || !path.ends_with(action_suffix)) {
    return std::nullopt;
  }

  const auto id_start = RestEndpointPaths::kTaskResourcePrefix.size();
  const auto id_length = path.size() - id_start - action_suffix.size();
  std::string task_id(path.substr(id_start, id_length));
  if (task_id.empty() || task_id.find('/') != std::string::npos) {
    return std::nullopt;
  }
  return task_id;
}

struct PushConfigPathParts final {
  std::string task_id;
  std::string config_id;
  bool collection = false;
};

std::optional<PushConfigPathParts> ParsePushConfigPath(std::string_view path) {
  if (!path.starts_with(RestEndpointPaths::kTaskResourcePrefix)) {
    return std::nullopt;
  }
  const auto suffix = path.substr(RestEndpointPaths::kTaskResourcePrefix.size());
  const auto segment_pos = suffix.find(core::protocol_methods::kPushNotificationConfigsSegment);
  if (segment_pos == std::string_view::npos || segment_pos == 0) {
    return std::nullopt;
  }
  PushConfigPathParts parts;
  parts.task_id = std::string(suffix.substr(0, segment_pos));
  const auto remainder = suffix.substr(segment_pos + core::protocol_methods::kPushNotificationConfigsSegment.size());
  if (parts.task_id.find('/') != std::string::npos) {
    return std::nullopt;
  }
  if (remainder.empty()) {
    parts.collection = true;
    return parts;
  }
  if (!remainder.starts_with('/') || remainder.size() == 1U) {
    return std::nullopt;
  }
  parts.config_id = std::string(remainder.substr(1));
  if (parts.config_id.find('/') != std::string::npos) {
    return std::nullopt;
  }
  return parts;
}

bool ExpectsJsonRequestBody(const RestRequest& request) {
  if (request.method != core::http::kMethodPost) {
    return false;
  }
  if (request.path == RestEndpointPaths::kSendMessage || request.path == RestEndpointPaths::kSendStreamingMessage) {
    return true;
  }
  if (ParseTaskIdFromPath(request.path, true).has_value()) {
    return true;
  }
  const auto push_config_path = ParsePushConfigPath(request.path);
  return push_config_path.has_value() && push_config_path->collection;
}

std::optional<core::Error> ValidateJsonRequestContentType(const RestRequest& request) {
  if (!ExpectsJsonRequestBody(request)) {
    return std::nullopt;
  }
  const auto content_type = core::http::FindHeaderValue(request.headers, core::http::kContentTypeHeaderName);
  if (!content_type.has_value() || core::http::IsJsonContentType(*content_type) ||
      core::http::IsMediaType(*content_type, core::http::kContentTypeApplicationA2aJson)) {
    return std::nullopt;
  }
  return core::protocol_errors::ContentTypeNotSupported().WithTransport(internal::transport_names::kRest);
}

int ParsePageSize(std::string_view raw_page_size) {
  if (raw_page_size.empty()) {
    return 0;
  }
  std::size_t parsed = 0;
  for (char c : raw_page_size) {
    if (c < '0' || c > '9') {
      return -1;
    }
    parsed = (parsed * core::http::kDecimalBase) + static_cast<std::size_t>(c - '0');
  }
  if (parsed > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return -1;
  }
  return static_cast<int>(parsed);
}

std::optional<std::string> LookupQuery(const RestRequest& request, std::string_view key) {
  const auto it = request.query_params.find(std::string(key));
  if (it == request.query_params.end()) {
    return std::nullopt;
  }
  return it->second;
}

bool ApplyHistoryLengthQuery(const RestRequest& request, lf::a2a::v1::GetTaskRequest& get_task_request) {
  const auto history_length = LookupQuery(request, internal::request_fields::kHistoryLength);
  if (!history_length.has_value()) {
    return true;
  }
  const int parsed_history_length = ParsePageSize(*history_length);
  if (parsed_history_length < 0) {
    return false;
  }
  get_task_request.set_history_length(parsed_history_length);
  return true;
}

std::string ErrorStatusName(int http_status) {
  switch (http_status) {
    case core::http::kStatusBadRequest:
      return internal::error_statuses::kInvalidArgument;
    case core::http::kStatusNotFound:
      return internal::error_statuses::kNotFound;
    case core::http::kStatusConflict:
      return internal::error_statuses::kFailedPrecondition;
    case core::http::kStatusUnsupportedMediaType:
      return internal::error_statuses::kUnsupportedMediaType;
    case core::http::kStatusBadGateway:
    case core::http::kStatusInternalServerError:
      return internal::error_statuses::kInternal;
    case core::http::kStatusServiceUnavailable:
      return internal::error_statuses::kUnavailable;
    default:
      return internal::error_statuses::kUnknown;
  }
}

std::string ErrorInfoReason(const core::Error& error) {
  const auto& protocol_code = error.protocol_code();
  if (protocol_code.has_value()) {
    if (*protocol_code == core::protocol_codes::kTaskNotFound) {
      return core::protocol_error_reasons::kTaskNotFound;
    }
    if (*protocol_code == core::protocol_codes::kTaskNotCancelable) {
      return core::protocol_error_reasons::kTaskNotCancelable;
    }
    if (*protocol_code == core::protocol_codes::kPushNotificationNotSupported) {
      return core::protocol_error_reasons::kPushNotificationNotSupported;
    }
    if (*protocol_code == core::protocol_codes::kUnsupportedOperation) {
      return core::protocol_error_reasons::kUnsupportedOperation;
    }
    if (*protocol_code == core::protocol_codes::kContentTypeNotSupported) {
      return core::protocol_error_reasons::kContentTypeNotSupported;
    }
    if (*protocol_code == core::protocol_codes::kInvalidAgentResponse) {
      return core::protocol_error_reasons::kInvalidAgentResponse;
    }
  }

  if (error.code() == core::ErrorCode::kUnsupportedVersion) {
    return core::protocol_error_reasons::kVersionNotSupported;
  }
  if (error.code() == core::ErrorCode::kRemoteProtocol || error.code() == core::ErrorCode::kValidation) {
    return core::protocol_error_reasons::kUnsupportedOperation;
  }
  return core::protocol_error_reasons::kInvalidAgentResponse;
}

int ToHttpStatus(const core::Error& error) {
  const auto& http_status = error.http_status();
  if (http_status.has_value()) {
    return *http_status;
  }
  if (error.code() == core::ErrorCode::kValidation || error.code() == core::ErrorCode::kUnsupportedVersion) {
    return core::http::kStatusBadRequest;
  }
  if (error.code() == core::ErrorCode::kNetwork) {
    return core::http::kStatusServiceUnavailable;
  }
  if (error.code() == core::ErrorCode::kRemoteProtocol) {
    return core::http::kStatusBadGateway;
  }
  return core::http::kStatusInternalServerError;
}

core::Result<RestResponse> BuildJsonResponse(const google::protobuf::Message& message) {
  auto body = core::MessageToJson(message);
  if (!body.ok()) {
    return body.error();
  }

  RestResponse response;
  response.http_status = core::http::kStatusOk;
  response.headers[std::string(core::http::kContentTypeHeaderName)] =
      std::string(core::http::kContentTypeApplicationA2aJson);
  response.body = std::move(body.value());
  return response;
}

constexpr std::size_t kSseFramingOverhead = 8U;
constexpr std::string_view kSseDataPrefix = "data: ";
constexpr std::string_view kSseErrorEventPrefix = "event: error\ndata: ";
constexpr std::string_view kSseEventTerminator = "\n\n";
constexpr std::string_view kSseErrorCodeMemberName = internal::error_fields::kCode;
constexpr std::string_view kSseErrorMessageMemberName = internal::error_fields::kMessage;

core::Result<void> BuildSseEvent(std::string& body, const lf::a2a::v1::StreamResponse& event) {
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
  const bool terminal = event.has_status_update() && core::IsTerminalTaskState(event.status_update().status().state());
  const auto event_json = [&event, terminal] {
    const core::subscription_diagnostics::ScopedTimer serialization_timer(
        core::subscription_diagnostics::Phase::kProtoToJson, terminal);
    return core::MessageToJson(event);
  }();
#else
  const auto event_json = core::MessageToJson(event);
#endif
  if (!event_json.ok()) {
    return event_json.error();
  }
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
  const core::subscription_diagnostics::ScopedTimer framing_timer(
      core::subscription_diagnostics::Phase::kFrameConstruction, terminal);
#endif
  body.clear();
  body.reserve(event_json.value().size() + kSseFramingOverhead);
  body.append(kSseDataPrefix);
  body.append(event_json.value());
  body.append(kSseEventTerminator);
  return {};
}

core::Result<void> BuildSseErrorEvent(std::string& body, const core::Error& error) {
  google::protobuf::Struct payload;
  auto* fields = payload.mutable_fields();
  (*fields)[std::string(kSseErrorMessageMemberName)].set_string_value(std::string(error.message()));
  if (const auto& protocol_code = error.protocol_code(); protocol_code.has_value()) {
    (*fields)[std::string(kSseErrorCodeMemberName)].set_string_value(*protocol_code);
  }
  const auto payload_json = core::MessageToJson(payload);
  if (!payload_json.ok()) {
    return payload_json.error();
  }
  body.clear();
  body.reserve(kSseErrorEventPrefix.size() + payload_json.value().size() + kSseEventTerminator.size());
  body.append(kSseErrorEventPrefix);
  body.append(payload_json.value());
  body.append(kSseEventTerminator);
  return {};
}

core::Result<void> WriteSseChunk(HttpByteTransport& transport, std::string_view chunk) {
  std::size_t sent = 0;
  while (sent < chunk.size()) {
    const auto written = transport.Write(chunk.data() + sent, chunk.size() - sent);
    if (!written.ok()) {
      return written.error();
    }
    if (written.value() == 0) {
      return core::Error::Internal(kEmptyStreamingWriteMessage);
    }
    sent += written.value();
  }
  return {};
}

core::Result<RestResponse> BuildStreamingResponse(std::unique_ptr<ServerStreamSession>& session) {
  if (session == nullptr) {
    return core::Error::Internal(kMissingStreamSessionMessage);
  }

  RestResponse response;
  response.http_status = core::http::kStatusOk;
  response.headers[std::string(core::http::kContentTypeHeaderName)] =
      std::string(core::http::kContentTypeTextEventStream);
  response.headers[std::string(core::http::kCacheControlHeaderName)] = std::string(core::http::kCacheControlNoCache);
  response.stream_kind = HttpStreamKind::kFinite;

  response.stream_writer = [session = std::make_shared<std::unique_ptr<ServerStreamSession>>(std::move(session))](
                               HttpByteTransport& transport) -> core::Result<void> {
    if (*session == nullptr) {
      return core::Error::Internal(kMissingStreamSessionMessage);
    }
    std::string chunk;
    auto next = (*session)->Next();
    for (; next.ok(); next = (*session)->Next()) {
      if (!next.value().has_value()) {
        return {};
      }
      const auto append = BuildSseEvent(chunk, next.value().value());
      if (!append.ok()) {
        return append.error();
      }
      const auto written = WriteSseChunk(transport, chunk);
      if (!written.ok()) {
        (*session)->Cancel();
        return written.error();
      }
    }
    const auto append_error = BuildSseErrorEvent(chunk, next.error());
    if (!append_error.ok()) {
      return append_error.error();
    }
    const auto written = WriteSseChunk(transport, chunk);
    if (!written.ok()) {
      (*session)->Cancel();
      return written.error();
    }
    return {};
  };
  return response;
}

core::Result<RestResponse> BuildSubscribeResponse(std::unique_ptr<ServerStreamSession>& session) {
  if (session == nullptr) {
    return core::Error::Internal(kMissingSubscriptionSessionMessage);
  }

  RestResponse response;
  response.http_status = core::http::kStatusOk;
  response.headers[std::string(core::http::kContentTypeHeaderName)] =
      std::string(core::http::kContentTypeTextEventStream);
  response.headers[std::string(core::http::kCacheControlHeaderName)] = std::string(core::http::kCacheControlNoCache);
  response.stream_kind = HttpStreamKind::kLive;
  response.stream_writer = [session = std::make_shared<std::unique_ptr<ServerStreamSession>>(std::move(session))](
                               HttpByteTransport& transport) -> core::Result<void> {
    if (*session == nullptr) {
      return core::Error::Internal(kMissingSubscriptionSessionMessage);
    }

    std::string chunk;
    auto next = (*session)->NextFor(core::http::kSseHeartbeatInterval);
    for (; next.ok(); next = (*session)->NextFor(core::http::kSseHeartbeatInterval)) {
      const auto& event = next.value();
      if (!event.has_value()) {
        if (!(*session)->IsLive()) {
          return {};
        }
        const auto heartbeat = WriteSseChunk(transport, core::http::kSseHeartbeat);
        if (!heartbeat.ok()) {
          (*session)->Cancel();
          return heartbeat.error();
        }
        continue;
      }
      const auto append = BuildSseEvent(chunk, event.value());
      if (!append.ok()) {
        return append.error();
      }
#if defined(A2A_ENABLE_SUBSCRIPTION_DIAGNOSTICS)
      const bool terminal =
          event->has_status_update() && core::IsTerminalTaskState(event->status_update().status().state());
      const core::subscription_diagnostics::ScopedTimer delivery_timer(
          core::subscription_diagnostics::Phase::kHttpDelivery, terminal);
#endif
      const auto written = WriteSseChunk(transport, chunk);
      if (!written.ok()) {
        (*session)->Cancel();
        return written.error();
      }
    }
    return next.error();
  };

  return response;
}

std::optional<DispatchRequest> BuildMessageDispatchRequest(const RestRequest& request) {
  if (request.method != core::http::kMethodPost ||
      (request.path != RestEndpointPaths::kSendMessage && request.path != RestEndpointPaths::kSendStreamingMessage)) {
    return std::nullopt;
  }

  lf::a2a::v1::SendMessageRequest payload;
  const auto parse = core::JsonToMessage(request.body, &payload, {.ignore_unknown_fields = true});
  if (!parse.ok()) {
    return std::nullopt;
  }

  const DispatcherOperation operation = request.path == RestEndpointPaths::kSendStreamingMessage
                                            ? DispatcherOperation::kSendStreamingMessage
                                            : DispatcherOperation::kSendMessage;
  return DispatchRequest{.operation = operation, .payload = payload};
}

std::optional<DispatchRequest> BuildListTasksDispatchRequest(const RestRequest& request) {
  if (request.method != core::http::kMethodGet || request.path != RestEndpointPaths::kTaskCollection) {
    return std::nullopt;
  }

  ListTasksRequest payload;
  std::optional<std::int64_t> requested_page_size;
  if (const auto raw_page_size = LookupQuery(request, internal::request_fields::kPageSize); raw_page_size.has_value()) {
    const int parsed_page_size = ParsePageSize(*raw_page_size);
    if (parsed_page_size < 0) {
      return std::nullopt;
    }
    requested_page_size = parsed_page_size;
  }
  const auto normalized_page_size = NormalizeListTasksPageSize(requested_page_size);
  if (!normalized_page_size.ok()) {
    return std::nullopt;
  }
  payload.page_size = normalized_page_size.value();

  if (const auto raw_page_token = LookupQuery(request, internal::request_fields::kPageToken);
      raw_page_token.has_value()) {
    payload.page_token = *raw_page_token;
  }
  if (const auto context_id = LookupQuery(request, internal::request_fields::kContextId); context_id.has_value()) {
    payload.context_id = *context_id;
  }
  if (const auto history_length = LookupQuery(request, internal::request_fields::kHistoryLength);
      history_length.has_value()) {
    const int parsed_history_length = ParsePageSize(*history_length);
    if (parsed_history_length < 0) {
      return std::nullopt;
    }
    payload.history_length = static_cast<std::size_t>(parsed_history_length);
  }
  if (const auto include_artifacts = LookupQuery(request, internal::request_fields::kIncludeArtifacts);
      include_artifacts.has_value()) {
    payload.include_artifacts = *include_artifacts == kTrueQueryValue;
  }
  return DispatchRequest{.operation = DispatcherOperation::kListTasks, .payload = payload};
}

std::optional<DispatchRequest> BuildGetTaskDispatchRequest(const RestRequest& request) {
  if (request.method != core::http::kMethodGet) {
    return std::nullopt;
  }

  const auto task_id = ParseTaskIdFromPath(request.path, false);
  if (!task_id.has_value()) {
    return std::nullopt;
  }

  lf::a2a::v1::GetTaskRequest payload;
  payload.set_id(task_id->data(), task_id->size());
  if (!ApplyHistoryLengthQuery(request, payload)) {
    return std::nullopt;
  }
  return DispatchRequest{.operation = DispatcherOperation::kGetTask, .payload = std::move(payload)};
}

std::optional<DispatchRequest> BuildCancelTaskDispatchRequest(const RestRequest& request) {
  if (request.method != core::http::kMethodPost) {
    return std::nullopt;
  }

  const auto task_id = ParseTaskIdFromPath(request.path, true);
  if (!task_id.has_value()) {
    return std::nullopt;
  }

  lf::a2a::v1::CancelTaskRequest payload;
  payload.set_id(task_id->data(), task_id->size());
  return DispatchRequest{.operation = DispatcherOperation::kCancelTask, .payload = std::move(payload)};
}

std::optional<DispatchRequest> BuildPushConfigDispatchRequest(const RestRequest& request) {
  const auto path = ParsePushConfigPath(request.path);
  if (!path.has_value()) {
    return std::nullopt;
  }
  if (request.method == core::http::kMethodPost && path->collection) {
    lf::a2a::v1::TaskPushNotificationConfig payload;
    const auto parse = core::JsonToMessage(request.body, &payload, {.ignore_unknown_fields = true});
    if (!parse.ok()) {
      return std::nullopt;
    }
    payload.set_task_id(path->task_id);
    return DispatchRequest{.operation = DispatcherOperation::kCreateTaskPushNotificationConfig, .payload = payload};
  }
  if (request.method == core::http::kMethodGet && path->collection) {
    lf::a2a::v1::ListTaskPushNotificationConfigsRequest payload;
    payload.set_task_id(path->task_id);
    if (const auto page_size = LookupQuery(request, internal::request_fields::kPageSize); page_size.has_value()) {
      payload.set_page_size(ParsePageSize(*page_size));
    }
    if (const auto page_token = LookupQuery(request, internal::request_fields::kPageToken); page_token.has_value()) {
      payload.set_page_token(*page_token);
    }
    return DispatchRequest{.operation = DispatcherOperation::kListTaskPushNotificationConfigs, .payload = payload};
  }
  if (request.method == core::http::kMethodGet && !path->collection) {
    lf::a2a::v1::GetTaskPushNotificationConfigRequest payload;
    payload.set_task_id(path->task_id);
    payload.set_id(path->config_id);
    return DispatchRequest{.operation = DispatcherOperation::kGetTaskPushNotificationConfig, .payload = payload};
  }
  if (request.method == core::http::kMethodDelete && !path->collection) {
    lf::a2a::v1::DeleteTaskPushNotificationConfigRequest payload;
    payload.set_task_id(path->task_id);
    payload.set_id(path->config_id);
    return DispatchRequest{.operation = DispatcherOperation::kDeleteTaskPushNotificationConfig, .payload = payload};
  }
  return std::nullopt;
}

}  // namespace

RestTransport::RestTransport(Dispatcher* dispatcher) : dispatcher_(dispatcher) {}

const std::vector<RestRoute>& RestTransport::Routes() {
  static const auto* routes = new std::vector<RestRoute>(kRoutes.begin(), kRoutes.end());
  return *routes;
}

std::optional<DispatchRequest> RestTransport::BuildDispatchRequest(const RestRequest& request) {
  if (auto dispatch_request = BuildPushConfigDispatchRequest(request); dispatch_request.has_value()) {
    return dispatch_request;
  }
  if (auto dispatch_request = BuildMessageDispatchRequest(request); dispatch_request.has_value()) {
    return dispatch_request;
  }
  if (auto dispatch_request = BuildListTasksDispatchRequest(request); dispatch_request.has_value()) {
    return dispatch_request;
  }
  if (auto dispatch_request = BuildGetTaskDispatchRequest(request); dispatch_request.has_value()) {
    return dispatch_request;
  }
  return BuildCancelTaskDispatchRequest(request);
}

core::Result<RestResponse> RestTransport::SerializeDispatchResponse(DispatcherOperation operation,
                                                                    DispatchResponse& response) {
  switch (operation) {
    case DispatcherOperation::kSendMessage: {
      const auto* payload = std::get_if<lf::a2a::v1::SendMessageResponse>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(core::protocol_error_messages::kResponsePayloadMismatchForSendMessage);
      }
      return BuildJsonResponse(*payload);
    }
    case DispatcherOperation::kSendStreamingMessage: {
      auto* payload = std::get_if<std::unique_ptr<ServerStreamSession>>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(
            core::protocol_error_messages::kResponsePayloadMismatchForSendStreamingMessage);
      }
      return BuildStreamingResponse(*payload);
    }
    case DispatcherOperation::kSubscribeTask: {
      auto* payload = std::get_if<std::unique_ptr<ServerStreamSession>>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(
            core::protocol_error_messages::kUnexpectedDispatchPayloadTypeForSubscribeToTask);
      }
      return BuildSubscribeResponse(*payload);
    }
    case DispatcherOperation::kGetTask:
    case DispatcherOperation::kCancelTask: {
      const auto* payload = std::get_if<lf::a2a::v1::Task>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(core::protocol_error_messages::kResponsePayloadMismatchForTask);
      }
      return BuildJsonResponse(*payload);
    }
    case DispatcherOperation::kCreateTaskPushNotificationConfig:
    case DispatcherOperation::kGetTaskPushNotificationConfig: {
      const auto* payload = std::get_if<lf::a2a::v1::TaskPushNotificationConfig>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(core::protocol_error_messages::kResponsePayloadMismatchForPushConfig);
      }
      return BuildJsonResponse(*payload);
    }
    case DispatcherOperation::kListTaskPushNotificationConfigs: {
      const auto* payload = std::get_if<lf::a2a::v1::ListTaskPushNotificationConfigsResponse>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(
            core::protocol_error_messages::kResponsePayloadMismatchForPushConfigList);
      }
      return BuildJsonResponse(*payload);
    }
    case DispatcherOperation::kDeleteTaskPushNotificationConfig: {
      google::protobuf::Struct empty;
      return BuildJsonResponse(empty);
    }
    case DispatcherOperation::kGetExtendedAgentCard:
      return core::Error::Validation(kUnexpectedExtendedCardDispatch);
    case DispatcherOperation::kListTasks: {
      const auto* payload = std::get_if<ListTasksResponse>(&response.payload());
      if (payload == nullptr) {
        return InternalResponsePayloadMismatch(core::protocol_error_messages::kResponsePayloadMismatchForListTasks);
      }
      auto body = SerializeListTasksResponse(*payload);
      if (!body.ok()) {
        return body.error();
      }
      RestResponse rest_response;
      rest_response.http_status = core::http::kStatusOk;
      rest_response.headers[std::string(core::http::kContentTypeHeaderName)] =
          std::string(core::http::kContentTypeApplicationA2aJson);
      rest_response.body = std::move(body.value());
      return rest_response;
    }
  }

  return core::Error::Internal(kUnsupportedDispatchMessage);
}

RestResponse RestTransport::BuildErrorResponse(const core::Error& error) {
  const int http_status = ToHttpStatus(error);

  google::protobuf::Struct error_info;
  auto* error_info_fields = error_info.mutable_fields();
  (*error_info_fields)[internal::error_fields::kType].set_string_value(internal::error_fields::kTypeUrl);
  (*error_info_fields)[internal::error_fields::kReason].set_string_value(ErrorInfoReason(error));
  (*error_info_fields)[internal::error_fields::kDomain].set_string_value(internal::error_fields::kDomainValue);

  const auto& transport_value = error.transport();
  const auto& protocol_code_value = error.protocol_code();
  if (transport_value.has_value() || protocol_code_value.has_value()) {
    google::protobuf::Value metadata_value;
    auto* metadata_fields = metadata_value.mutable_struct_value()->mutable_fields();
    if (transport_value.has_value()) {
      (*metadata_fields)[internal::error_fields::kTransport].set_string_value(*transport_value);
    }
    if (protocol_code_value.has_value()) {
      (*metadata_fields)[internal::error_fields::kProtocolCode].set_string_value(*protocol_code_value);
    }
    (*error_info_fields)[internal::error_fields::kMetadata] = std::move(metadata_value);
  }

  google::protobuf::Struct envelope;
  auto* envelope_fields = envelope.mutable_fields();
  google::protobuf::Value error_node;
  auto* error_fields = error_node.mutable_struct_value()->mutable_fields();
  (*error_fields)[internal::error_fields::kCode].set_number_value(http_status);
  const auto protocol_reason = error.protocol_code().has_value() ? ErrorInfoReason(error) : std::string{};
  (*error_fields)[internal::error_fields::kStatus].set_string_value(
      std::string(internal::A2aErrorStatus(protocol_reason, ErrorStatusName(http_status))));
  (*error_fields)[internal::error_fields::kMessage].set_string_value(std::string(error.message()));

  google::protobuf::Value details;
  auto* details_values = details.mutable_list_value()->mutable_values();
  google::protobuf::Value error_info_value;
  *error_info_value.mutable_struct_value() = std::move(error_info);
  details_values->Add(std::move(error_info_value));
  (*error_fields)[internal::error_fields::kDetails] = std::move(details);

  (*envelope_fields)[internal::error_fields::kEnvelope] = std::move(error_node);

  RestResponse response;
  response.http_status = http_status;
  response.headers[std::string(core::http::kContentTypeHeaderName)] =
      std::string(core::http::kContentTypeApplicationA2aJson);

  const auto serialized = core::MessageToJson(envelope);
  if (serialized.ok()) {
    response.body = serialized.value();
  } else {
    response.body = kErrorSerializationFailureBody;
  }
  return response;
}

core::Result<PreparedResponse<RestResponse>> RestTransport::Prepare(const RestRequest& request) {
  if (request.method == core::http::kMethodGet || request.method == core::http::kMethodPost) {
    const auto subscribe_task_id = ParseTaskIdFromActionPath(request.path, RestEndpointPaths::kTaskSubscribeSuffix);
    if (subscribe_task_id.has_value()) {
      lf::a2a::v1::GetTaskRequest get_task_request;
      get_task_request.set_id(*subscribe_task_id);
      if (!ApplyHistoryLengthQuery(request, get_task_request)) {
        return PreparedResponse<RestResponse>(
            BuildErrorResponse(core::Error::Validation(internal::messages::kNoMatchingRestRoute)
                                   .WithHttpStatus(core::http::kStatusNotFound)));
      }
      return PreparedResponse<RestResponse>(
          MakePlan({.operation = DispatcherOperation::kSubscribeTask, .payload = get_task_request}, request.context));
    }
  }

  if (const auto content_type_error = ValidateJsonRequestContentType(request); content_type_error.has_value()) {
    return PreparedResponse<RestResponse>(BuildErrorResponse(*content_type_error));
  }

  auto dispatch_request = BuildDispatchRequest(request);
  if (!dispatch_request.has_value()) {
    if (request.method == core::http::kMethodGet && request.path == RestEndpointPaths::kTaskCollection) {
      return PreparedResponse<RestResponse>(
          BuildErrorResponse(core::Error::Validation(kInvalidListTasksParametersMessage)));
    }
    return PreparedResponse<RestResponse>(BuildErrorResponse(
        core::Error::Validation(internal::messages::kNoMatchingRestRoute).WithHttpStatus(core::http::kStatusNotFound)));
  }

  return PreparedResponse<RestResponse>(MakePlan(std::move(*dispatch_request), request.context));
}

PreparedDispatch<RestResponse> RestTransport::MakePlan(DispatchRequest request, RequestContext context) {
  const auto operation = request.operation;
  return {
      .request = std::move(request),
      .context = std::move(context),
      .complete = [operation](core::Result<DispatchResponse> result) { return Complete(operation, std::move(result)); },
      .encode_event = [](const lf::a2a::v1::StreamResponse& event) -> core::Result<std::string> {
        std::string bytes;
        const auto encoded = BuildSseEvent(bytes, event);
        if (!encoded.ok()) {
          return encoded.error();
        }
        return bytes;
      },
      .encode_error = [](const core::Error& error) -> core::Result<std::string> {
        std::string bytes;
        const auto encoded = BuildSseErrorEvent(bytes, error);
        if (!encoded.ok()) {
          return encoded.error();
        }
        return bytes;
      }};
}

core::Result<RestResponse> RestTransport::Complete(DispatcherOperation operation,
                                                   core::Result<DispatchResponse> result) {
  if (!result.ok()) {
    return BuildErrorResponse(result.error().WithTransport(internal::transport_names::kRest));
  }
  auto response = SerializeDispatchResponse(operation, result.value());
  if (!response.ok()) {
    return BuildErrorResponse(response.error().WithTransport(internal::transport_names::kRest));
  }
  return response;
}

core::Result<RestResponse> RestTransport::Handle(const RestRequest& request) const {
  if (dispatcher_ == nullptr) {
    return core::Error::Internal(internal::messages::kMissingRestDispatcher);
  }
  auto prepared = Prepare(request);
  if (!prepared.ok()) {
    return prepared.error();
  }
  if (auto* response = std::get_if<RestResponse>(&prepared.value())) {
    return std::move(*response);
  }
  auto& plan = std::get<PreparedDispatch<RestResponse>>(prepared.value());
  return plan.complete(dispatcher_->Dispatch(plan.request, plan.context));
}

}  // namespace a2a::server
