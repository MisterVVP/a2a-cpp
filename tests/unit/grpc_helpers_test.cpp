// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include <google/protobuf/any.pb.h>
#include <google/protobuf/arena.h>
#include <google/protobuf/unknown_field_set.h>
#include <gtest/gtest.h>

#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "a2a/core/http_constants.h"
#include "a2a/core/protocol_errors.h"
#include "server/transport/grpc_error.h"
#include "server/transport/grpc_status_details.h"
#include "server/transport/grpc_task_conversion.h"
#include "server/transport/grpc_unary_conversion.h"

namespace {
using namespace a2a;
constexpr std::string_view kValidationCode = "validation";
constexpr std::string_view kVersionCode = "unsupported_version";
constexpr std::string_view kNetworkCode = "network";
constexpr std::string_view kRemoteProtocolCode = "remote_protocol";
constexpr std::string_view kSerializationCode = "serialization";
constexpr std::string_view kInternalCode = "internal";
constexpr std::string_view kValidationReason = "VALIDATION_ERROR";
constexpr std::string_view kVersionReason = "VERSION_NOT_SUPPORTED";
constexpr std::string_view kNetworkReason = "NETWORK_ERROR";
constexpr std::string_view kRemoteProtocolReason = "REMOTE_PROTOCOL_ERROR";
constexpr std::string_view kContentTypeNotSupportedReason = "CONTENT_TYPE_NOT_SUPPORTED";
constexpr std::string_view kInvalidAgentResponseReason = "INVALID_AGENT_RESPONSE";
constexpr std::string_view kSerializationReason = "SERIALIZATION_ERROR";
constexpr auto kMessage = "test error";
constexpr auto kTaskId = "task-grpc-helpers";
constexpr auto kPageToken = "page-grpc-helpers";
constexpr auto kContextId = "context-grpc-helpers";
constexpr auto kHistoryMessageId = "history-grpc-helpers";
constexpr auto kErrorInfoType = "type.googleapis.com/google.rpc.ErrorInfo";
constexpr auto kErrorDomain = "a2a-protocol.org";
constexpr auto kTaskNotFoundReason = "TASK_NOT_FOUND";
constexpr auto kInternalReason = "INTERNAL_ERROR";
constexpr std::size_t kLongMessageLength = 512;
constexpr int kStatusFieldCount = 3;
constexpr int kErrorInfoFieldCount = 2;
constexpr int kStatusNotFoundNumber = 5;
constexpr int kPageSize = 7;
constexpr int kHistoryLength = 3;
constexpr int kTotalSize = 11;
constexpr int kTimestampSeconds = 123;
constexpr int kInvalidHistoryLength = -1;
constexpr auto kPayloadMismatch = "unary conversion payload mismatch";

struct ErrorCase {
  core::Error error;
  ::grpc::StatusCode status;
  std::string_view name;
  std::string_view reason;
};
const std::array kErrorCases{ErrorCase{.error = core::Error::Validation(kMessage),
                                       .status = ::grpc::StatusCode::INVALID_ARGUMENT,
                                       .name = kValidationCode,
                                       .reason = kValidationReason},
                             ErrorCase{.error = core::Error::UnsupportedVersion(kMessage),
                                       .status = ::grpc::StatusCode::FAILED_PRECONDITION,
                                       .name = kVersionCode,
                                       .reason = kVersionReason},
                             ErrorCase{.error = core::Error::Network(kMessage),
                                       .status = ::grpc::StatusCode::UNAVAILABLE,
                                       .name = kNetworkCode,
                                       .reason = kNetworkReason},
                             ErrorCase{.error = core::Error::RemoteProtocol(kMessage),
                                       .status = ::grpc::StatusCode::FAILED_PRECONDITION,
                                       .name = kRemoteProtocolCode,
                                       .reason = kRemoteProtocolReason},
                             ErrorCase{.error = core::protocol_errors::ContentTypeNotSupported(kMessage),
                                       .status = ::grpc::StatusCode::INVALID_ARGUMENT,
                                       .name = kRemoteProtocolCode,
                                       .reason = kContentTypeNotSupportedReason},
                             ErrorCase{.error = core::protocol_errors::InvalidAgentResponse(kMessage),
                                       .status = ::grpc::StatusCode::INTERNAL,
                                       .name = kRemoteProtocolCode,
                                       .reason = kInvalidAgentResponseReason},
                             ErrorCase{.error = core::Error::Serialization(kMessage),
                                       .status = ::grpc::StatusCode::INTERNAL,
                                       .name = kSerializationCode,
                                       .reason = kSerializationReason},
                             ErrorCase{.error = core::Error::Internal(kMessage),
                                       .status = ::grpc::StatusCode::INTERNAL,
                                       .name = kInternalCode,
                                       .reason = kInternalReason}};

void CheckErrorClassification(const ErrorCase& entry) {
  EXPECT_EQ(server::GrpcStatusCode(entry.error), entry.status);
  EXPECT_EQ(server::GrpcErrorCodeName(entry.error.code()), entry.name);
  EXPECT_EQ(server::GrpcErrorInfoReason(entry.error), entry.reason);
  const auto status = server::GrpcErrorStatus(entry.error, nullptr);
  EXPECT_EQ(status.error_code(), entry.status);
  EXPECT_EQ(status.error_message(), kMessage);
}
TEST(GrpcErrorTest, ClassifiesEveryCoreErrorWithoutAServerContext) {
  for (const auto& entry : kErrorCases) {
    SCOPED_TRACE(entry.name);
    CheckErrorClassification(entry);
  }
}

TEST(GrpcErrorTest, PreservesProtocolAndAuthenticationStatusMapping) {
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::TaskNotFound()), ::grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::TaskNotCancelable()),
            ::grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::PushNotificationNotSupported()),
            ::grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::UnsupportedOperation()),
            ::grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::ContentTypeNotSupported()),
            ::grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::InvalidAgentResponse()), ::grpc::StatusCode::INTERNAL);
  EXPECT_EQ(core::protocol_errors::TaskNotCancelable().http_status(), core::http::kStatusBadRequest);
  EXPECT_EQ(core::protocol_errors::ContentTypeNotSupported().http_status(), core::http::kStatusBadRequest);
  EXPECT_EQ(core::protocol_errors::InvalidAgentResponse().http_status(), core::http::kStatusInternalServerError);
}

TEST(GrpcErrorTest, PreservesAuthenticationStatusMapping) {
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::Unauthenticated()), ::grpc::StatusCode::UNAUTHENTICATED);
  EXPECT_EQ(server::GrpcStatusCode(core::protocol_errors::PermissionDenied()), ::grpc::StatusCode::PERMISSION_DENIED);
}

TEST(GrpcErrorTest, LifecycleStatusOverrideRetainsApplicationErrorMessage) {
  const auto status =
      server::GrpcErrorStatus(core::Error::Internal(kMessage), nullptr, {}, ::grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_EQ(status.error_code(), ::grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_EQ(status.error_message(), kMessage);
}

void CheckErrorInfoFields(const google::protobuf::UnknownFieldSet& info) {
  EXPECT_EQ(info.field(0).number(), 1);
  EXPECT_EQ(info.field(0).length_delimited(), kTaskNotFoundReason);
  EXPECT_EQ(info.field(1).number(), 2);
  EXPECT_EQ(info.field(1).length_delimited(), kErrorDomain);
}

void CheckErrorInfo(const std::string& encoded) {
  google::protobuf::Any detail;
  ASSERT_TRUE(detail.ParseFromString(encoded));
  EXPECT_EQ(detail.type_url(), kErrorInfoType);
  google::protobuf::UnknownFieldSet info;
  ASSERT_TRUE(info.ParseFromString(detail.value()));
  ASSERT_EQ(info.field_count(), kErrorInfoFieldCount);
  CheckErrorInfoFields(info);
}

TEST(GrpcStatusDetailsTest, EncodesStatusMessageAndTypedErrorInfoWithLongLengths) {
  const std::string message(kLongMessageLength, 'x');
  const auto encoded = server::SerializeGrpcStatusDetails(::grpc::StatusCode::NOT_FOUND, message, kTaskNotFoundReason);
  google::protobuf::UnknownFieldSet status;
  ASSERT_TRUE(status.ParseFromString(encoded));
  ASSERT_EQ(status.field_count(), kStatusFieldCount);
  EXPECT_EQ(status.field(0).number(), 1);
  EXPECT_EQ(status.field(0).varint(), kStatusNotFoundNumber);
  EXPECT_EQ(status.field(1).number(), 2);
  EXPECT_EQ(status.field(1).length_delimited(), message);
  EXPECT_EQ(status.field(2).number(), 3);
  const auto& encoded_details = status.field(2).length_delimited();
  CheckErrorInfo(std::string(encoded_details.data(), encoded_details.size()));
}

TEST(GrpcStatusDetailsTest, EncodesCancellationStatusIndependentlyOfErrorClassification) {
  const auto encoded = server::SerializeGrpcStatusDetails(::grpc::StatusCode::CANCELLED, kMessage, kInternalReason);
  google::protobuf::UnknownFieldSet status;
  ASSERT_TRUE(status.ParseFromString(encoded));
  ASSERT_EQ(status.field_count(), kStatusFieldCount);
  EXPECT_EQ(status.field(0).varint(), static_cast<unsigned>(::grpc::StatusCode::CANCELLED));
}

TEST(GrpcTaskConversionTest, PreservesOptionalListFieldsAndRejectsInvalidHistory) {
  lf::a2a::v1::ListTasksRequest request;
  request.set_page_size(kPageSize);
  request.set_page_token(kPageToken);
  request.set_context_id(kContextId);
  request.set_status(lf::a2a::v1::TASK_STATE_WORKING);
  request.set_history_length(kHistoryLength);
  request.set_include_artifacts(false);
  request.mutable_status_timestamp_after()->set_seconds(kTimestampSeconds);
  const auto parsed = server::ParseGrpcListTasksRequest(request);
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed.value().page_size, kPageSize);
  EXPECT_EQ(parsed.value().page_token, kPageToken);
  EXPECT_EQ(parsed.value().context_id, kContextId);
  EXPECT_EQ(parsed.value().status_filter, lf::a2a::v1::TASK_STATE_WORKING);
  EXPECT_EQ(parsed.value().history_length, kHistoryLength);
  EXPECT_FALSE(parsed.value().include_artifacts);
  ASSERT_TRUE(parsed.value().status_timestamp_after.has_value());
  EXPECT_EQ(parsed.value().status_timestamp_after.value_or(google::protobuf::Timestamp{}).seconds(), kTimestampSeconds);
  request.set_history_length(kInvalidHistoryLength);
  EXPECT_FALSE(server::ParseGrpcListTasksRequest(request).ok());
}

void ExpectTransferredTask(const lf::a2a::v1::Task& task) {
  EXPECT_EQ(task.id(), kTaskId);
  ASSERT_EQ(task.history_size(), 1);
  EXPECT_EQ(task.history(0).message_id(), kHistoryMessageId);
}

void ExpectListTasksTransfer(lf::a2a::v1::ListTasksResponse& response) {
  server::ListTasksResponse payload;
  auto& task = payload.tasks.emplace_back();
  task.set_id(kTaskId);
  task.add_history()->set_message_id(kHistoryMessageId);
  payload.page_size = kPageSize;
  payload.total_size = kTotalSize;
  payload.next_page_token = kPageToken;
  server::WriteGrpcListTasksResponse(std::move(payload), response);
  ASSERT_EQ(response.tasks_size(), 1);
  ExpectTransferredTask(response.tasks(0));
  EXPECT_EQ(response.page_size(), kPageSize);
  EXPECT_EQ(response.total_size(), kTotalSize);
  EXPECT_EQ(response.next_page_token(), kPageToken);
}

TEST(GrpcTaskConversionTest, TransfersTasksAndPaginationIntoTheResponse) {
  lf::a2a::v1::ListTasksResponse response;
  ExpectListTasksTransfer(response);
}

TEST(GrpcTaskConversionTest, TransfersTasksIntoAnArenaOwnedResponse) {
  google::protobuf::Arena arena;
  auto* response = lf::a2a::v1::ListTasksResponse::default_instance().New(&arena);
  ExpectListTasksTransfer(*response);
}

TEST(GrpcUnaryConversionTest, OwnsOrdinaryRequestsAndValidatesListRequests) {
  lf::a2a::v1::GetTaskRequest request;
  request.set_id(kTaskId);
  const auto parsed = server::ParseGrpcUnaryRequest(server::DispatcherOperation::kGetTask, request);
  request.Clear();
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed.value().operation, server::DispatcherOperation::kGetTask);
  EXPECT_EQ(std::get<lf::a2a::v1::GetTaskRequest>(parsed.value().payload).id(), kTaskId);
  lf::a2a::v1::ListTasksRequest list;
  list.set_history_length(kInvalidHistoryLength);
  EXPECT_FALSE(server::ParseGrpcUnaryRequest(server::DispatcherOperation::kListTasks, list).ok());
  list.set_history_length(kHistoryLength);
  const auto valid = server::ParseGrpcUnaryRequest(server::DispatcherOperation::kListTasks, list);
  ASSERT_TRUE(valid.ok());
  EXPECT_EQ(std::get<server::ListTasksRequest>(valid.value().payload).history_length, kHistoryLength);
}

TEST(GrpcUnaryConversionTest, WritesTypedAndListResponses) {
  lf::a2a::v1::Task task;
  task.set_id(kTaskId);
  server::DispatchResponse dispatch(task);
  lf::a2a::v1::Task response;
  EXPECT_TRUE(server::WriteGrpcUnaryResponse(dispatch, response, kPayloadMismatch).ok());
  EXPECT_EQ(response.id(), kTaskId);
  server::ListTasksResponse list;
  list.tasks.push_back(task);
  list.next_page_token = kPageToken;
  server::DispatchResponse list_dispatch(std::move(list));
  lf::a2a::v1::ListTasksResponse list_response;
  EXPECT_TRUE(server::WriteGrpcUnaryResponse(list_dispatch, list_response, kPayloadMismatch).ok());
  ASSERT_EQ(list_response.tasks_size(), 1);
  EXPECT_EQ(list_response.tasks(0).id(), kTaskId);
  EXPECT_EQ(list_response.next_page_token(), kPageToken);
}

TEST(GrpcUnaryConversionTest, RejectsWrongPayloadsAndPreservesCallerDiagnostic) {
  server::DispatchResponse dispatch;
  lf::a2a::v1::Task response;
  const auto status = server::WriteGrpcUnaryResponse(dispatch, response, kPayloadMismatch);
  EXPECT_EQ(status.error_code(), ::grpc::StatusCode::INTERNAL);
  EXPECT_EQ(status.error_message(), kPayloadMismatch);
  lf::a2a::v1::ListTasksResponse list;
  EXPECT_EQ(server::WriteGrpcUnaryResponse(dispatch, list, kPayloadMismatch).error_code(),
            ::grpc::StatusCode::INTERNAL);
}

TEST(GrpcUnaryConversionTest, EmptyResponseRequiresVoidPayload) {
  google::protobuf::Empty response;
  server::DispatchResponse empty;
  EXPECT_TRUE(server::WriteGrpcUnaryResponse(empty, response, kPayloadMismatch).ok());
  server::DispatchResponse task(lf::a2a::v1::Task{});
  EXPECT_EQ(server::WriteGrpcUnaryResponse(task, response, kPayloadMismatch).error_code(),
            ::grpc::StatusCode::INTERNAL);
}
}  // namespace
