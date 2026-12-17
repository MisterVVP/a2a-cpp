// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

#include "a2a/client/client.h"
#include "a2a_performance_driver.h"

namespace a2a::tests::performance {

inline constexpr std::string_view kScenarioGetTaskSuspended = "GetTask_Suspended";
inline constexpr std::string_view kScenarioLongLivedSubscription = "SubscribeToTask_LongLived";

struct ScalabilityMeasurementOptions final {
  std::string_view scenario;
  std::string_view task_id;
  int concurrency;
  int requests;
  std::chrono::duration<double> duration;
  std::chrono::milliseconds stream_hold;
  std::string_view message_prefix;
  int coordinators;
};

enum class ErrorClass { kOverload, kClient, kResource, kDeadline, kOther, kServerResource, kCount };

struct ErrorSample final {
  core::Error error;
  int count;
};

struct ErrorStats final {
  int count = 0;
  std::vector<ErrorSample> samples;
};

using ErrorBreakdown = std::array<ErrorStats, static_cast<std::size_t>(ErrorClass::kCount)>;

struct ScalabilityResult final {
  ScenarioResult result;
  int completed_in_window = 0;
  int peak_outstanding = 0;
  int peak_established = 0;
  ErrorBreakdown errors{};
  ErrorBreakdown warmup_errors{};
  int warmup_operations = 0;
  double coordinator_cpu_seconds = 0.0;
  double busiest_coordinator_cpu_seconds = 0.0;
  double mean_outstanding = 0.0;
  double mean_established = 0.0;
  bool request_limit_reached = false;
  bool fixture_failed = false;
};

[[nodiscard]] ScalabilityResult MeasureScalability(const ScalabilityMeasurementOptions& options,
                                                   const std::vector<std::unique_ptr<client::A2AClient>>& clients,
                                                   const client::CallOptions& call_options);

}  // namespace a2a::tests::performance
