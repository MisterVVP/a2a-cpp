// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <unordered_map>
#include <utility>

#include "a2a/core/version.h"
#include "a2a/server/request_context.h"

namespace a2a::server::internal {
inline RequestContext HttpRequestContext(const std::string& remote_address,
                                         std::unordered_map<std::string, std::string> headers) {
  RequestContext context;
  if (!remote_address.empty()) {
    context.remote_address = remote_address;
  }
  context.auth_metadata = ExtractAuthMetadata(headers);
  context.client_headers = std::move(headers);
  context.protocol_version = core::Version::kProtocolVersion;
  return context;
}
}  // namespace a2a::server::internal
