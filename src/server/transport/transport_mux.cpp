// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Vladimir Pavlov <mistervvp@outlook.com> (https://github.com/MisterVVP)

#include "a2a/server/transport_mux.h"

#include <algorithm>
#include <ranges>

#include "a2a/core/protocol_paths.h"

namespace a2a::server {
namespace {

bool IsTenantExtendedAgentCardPath(std::string_view path) {
  if (!path.starts_with('/') || !path.ends_with(core::protocol_paths::kExtendedAgentCard)) {
    return false;
  }

  const std::size_t tenant_end = path.size() - core::protocol_paths::kExtendedAgentCard.size();
  if (tenant_end <= 1 || path[tenant_end] != '/') {
    return false;
  }

  const std::string_view tenant = path.substr(1, tenant_end - 1);
  return !tenant.empty() && tenant.find('/') == std::string_view::npos;
}

template <typename Handler>
auto WithNormalizedTarget(const HttpServerRequest& request, std::string_view path, const Handler& handler) {
  const std::string_view target = request.target;
  const auto query = target.find('?');
  if (target.substr(0, query) == path) {
    return handler(request);
  }
  auto routed = request;
  routed.target.assign(path);
  if (query != std::string_view::npos) {
    routed.target.append(target.substr(query));
  }
  return handler(routed);
}

}  // namespace

TransportMux::TransportMux() : TransportMux(Options{}) {}

TransportMux::TransportMux(Options options) : options_(std::move(options)) {}

void TransportMux::RegisterRoute(Route route) { RegisterPreparedRoute(std::move(route), {}); }
void TransportMux::RegisterPreparedRoute(Route route, PrepareHandler prepare) {
  routes_.push_back({std::move(route), std::move(prepare)});
  std::ranges::stable_sort(routes_, [](const RegisteredRoute& lhs, const RegisteredRoute& rhs) {
    return lhs.route.priority > rhs.route.priority;
  });
}

void TransportMux::SetNotFoundHandler(Handler handler) { not_found_handler_ = std::move(handler); }

void TransportMux::RegisterJsonRpcRoute(JsonRpcServerTransport& transport) {
  RegisterJsonRpcRoute(transport, JsonRpcRouteOptions{});
}

void TransportMux::RegisterJsonRpcRoute(JsonRpcServerTransport& transport, JsonRpcRouteOptions options) {
  RegisterPreparedRoute(
      {
          .name = std::move(options.route_name),
          .matcher = [method = std::move(options.method), rpc_path = std::move(options.rpc_path)](
                         std::string_view request_method,
                         std::string_view path) { return request_method == method && path == rpc_path; },
          .handler = [&transport](const HttpServerRequest& routed_request) { return transport.Handle(routed_request); },
          .priority = options.priority,
      },
      [&transport](const HttpServerRequest& request) { return transport.Prepare(request); });
}

void TransportMux::RegisterRestRoute(RestServerTransport& transport) {
  RegisterRestRoute(transport, RestRouteOptions{});
}

void TransportMux::RegisterAgentCardRoute(RestServerTransport& transport) {
  constexpr auto kDiscoveryRoute = "agent-card-discovery";
  RegisterRoute({.name = kDiscoveryRoute,
                 .matcher =
                     [](std::string_view, std::string_view path) {
                       return path == RestServerTransport::kAgentCardPath ||
                              path == RestServerTransport::kLegacyAgentCardPath;
                     },
                 .handler = [&transport](const HttpServerRequest& request) { return transport.Handle(request); }});
}

void TransportMux::RegisterRestRoute(RestServerTransport& transport, RestRouteOptions options) {
  RegisterPreparedRoute(
      {
          .name = std::move(options.route_name),
          .matcher =
              [rest_api_prefix = std::move(options.rest_api_prefix),
               well_known_prefix = std::move(options.well_known_prefix)](std::string_view method,
                                                                         std::string_view path) {
                (void)method;
                return path == core::protocol_paths::kExtendedAgentCard || IsTenantExtendedAgentCardPath(path) ||
                       path.starts_with(rest_api_prefix) || path.starts_with(well_known_prefix);
              },
          .handler = [&transport](const HttpServerRequest& routed_request) { return transport.Handle(routed_request); },
          .priority = options.priority,
      },
      [&transport](const HttpServerRequest& request) { return transport.Prepare(request); });
}

core::Result<HttpServerResponse> TransportMux::RouteRequest(const HttpServerRequest& request) const {
  const std::string normalized_path = NormalizePath(request.target);
  bool path_matched = false;

  for (const auto& registered : routes_) {
    const auto& route = registered.route;
    if (route.matcher(request.method, normalized_path)) {
      return WithNormalizedTarget(request, normalized_path, route.handler);
    }
    if (route.matcher("*", normalized_path)) {
      path_matched = true;
    }
  }

  last_route_miss_ =
      RouteMiss{.method = request.method,
                .normalized_path = normalized_path,
                .reason = path_matched ? RouteMiss::Reason::kMethodNotAllowed : RouteMiss::Reason::kNoRoute};
  if (not_found_handler_) {
    return not_found_handler_(request);
  }
  return BuildDefaultNotFound(last_route_miss_);
}

core::Result<PreparedResponse<HttpServerResponse>> TransportMux::PrepareRequest(
    const HttpServerRequest& request) const {
  const std::string normalized_path = NormalizePath(request.target);
  bool path_matched = false;
  for (const auto& registered : routes_) {
    const auto& route = registered.route;
    if (route.matcher(request.method, normalized_path)) {
      if (registered.prepare) {
        return WithNormalizedTarget(request, normalized_path, registered.prepare);
      }
      auto response = WithNormalizedTarget(request, normalized_path, route.handler);
      if (!response.ok()) {
        return response.error();
      }
      return PreparedResponse<HttpServerResponse>(std::move(response.value()));
    }
    path_matched = path_matched || route.matcher("*", normalized_path);
  }
  if (not_found_handler_) {
    auto response = not_found_handler_(request);
    if (!response.ok()) {
      return response.error();
    }
    return PreparedResponse<HttpServerResponse>(std::move(response.value()));
  }
  return PreparedResponse<HttpServerResponse>(BuildDefaultNotFound(
      {.method = request.method,
       .normalized_path = normalized_path,
       .reason = path_matched ? RouteMiss::Reason::kMethodNotAllowed : RouteMiss::Reason::kNoRoute}));
}

const TransportMux::RouteMiss& TransportMux::last_route_miss() const noexcept { return last_route_miss_; }

std::string TransportMux::NormalizePath(std::string_view path) const {
  std::string normalized(path.substr(0, path.find('?')));
  if (normalized.empty()) {
    normalized = "/";
  }
  if (normalized.front() != '/') {
    normalized.insert(normalized.begin(), '/');
  }
  if (options_.normalization_policy == PathNormalizationPolicy::kTrimTrailingSlash ||
      options_.normalization_policy == PathNormalizationPolicy::kRootToDefaultPath) {
    while (normalized.size() > 1 && normalized.back() == '/') {
      normalized.pop_back();
    }
  }
  if (options_.normalization_policy == PathNormalizationPolicy::kRootToDefaultPath && normalized == "/" &&
      !options_.default_path.empty()) {
    normalized = options_.default_path;
  }
  return normalized;
}

HttpServerResponse TransportMux::BuildDefaultNotFound(const RouteMiss& miss) {
  const bool method_not_allowed = miss.reason == RouteMiss::Reason::kMethodNotAllowed;
  HttpServerResponse response;
  response.status_code = method_not_allowed ? core::http::kStatusMethodNotAllowed : core::http::kStatusNotFound;
  response.headers[std::string(core::http::kContentTypeHeaderName)] =
      std::string(core::http::kContentTypeApplicationJson);
  const std::string_view message =
      method_not_allowed ? "No route matched HTTP method for normalized path" : "No route matched normalized path";
  const std::string_view code = method_not_allowed ? kRouteMethodNotAllowedCode : kRouteNotFoundCode;
  response.body = Concat(kRouteMissErrorPrefix, message, kRouteMissCodePrefix, code, kRouteMissPathPrefix,
                         miss.normalized_path, kRouteMissMethodPrefix, miss.method, kRouteMissJsonSuffix);
  return response;
}

}  // namespace a2a::server
