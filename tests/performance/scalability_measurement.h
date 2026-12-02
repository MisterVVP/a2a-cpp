// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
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
};

struct ScalabilityResult final {
  ScenarioResult result;
  int completed_in_window = 0;
  int peak_outstanding = 0;
  int overload_errors = 0;
  int client_errors = 0;
  int resource_errors = 0;
  int deadline_errors = 0;
  int other_errors = 0;
  int warmup_errors = 0;
  double mean_outstanding = 0.0;
  double mean_established = 0.0;
  bool request_limit_reached = false;
  bool fixture_failed = false;
};

[[nodiscard]] ScalabilityResult MeasureScalability(const ScalabilityMeasurementOptions& options,
                                                   const std::vector<std::unique_ptr<client::A2AClient>>& clients,
                                                   const client::CallOptions& call_options);

}  // namespace a2a::tests::performance
