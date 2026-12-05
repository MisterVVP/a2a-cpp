// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#pragma once

#include <string_view>

namespace a2a::tests::sut {

constexpr std::string_view kDiagnosticsResetPath = "/_a2a/performance/reset-subscription-diagnostics";

constexpr auto kPerformancePhaseHeader = "x-a2a-perf-phase";
constexpr std::string_view kPerformanceMeasuredPhase = "measurement";
constexpr std::string_view kPerformanceWarmupPhase = "warmup";

}  // namespace a2a::tests::sut
