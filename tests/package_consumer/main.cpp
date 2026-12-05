// SPDX-License-Identifier: Apache-2.0

#include <a2a/core/protojson.h>
#include <a2a/v1/a2a.grpc.pb.h>
#include <google/api/annotations.pb.h>

#include <cstdlib>

#if defined(A2A_ENABLE_POSTGRES_STORE)
#include <a2a/server/stores/store_factory.h>
#endif

#if defined(A2A_HAS_AGENT_CARD_SIGNING)
#include <a2a/core/agent_card/agent_card_signing.h>
#endif

int main() {
  const lf::a2a::v1::Task task;
  if (!a2a::core::MessageToJson(task).ok() || google::api::http.number() <= 0) {
    return EXIT_FAILURE;
  }

#if defined(A2A_ENABLE_POSTGRES_STORE)
  const a2a::server::stores::PostgresStoreFactory postgres(a2a::server::stores::PostgresStoreOptions{});
  if (postgres.CreateStoreBundle().ok()) {
    return EXIT_FAILURE;
  }
#endif

#if defined(A2A_HAS_AGENT_CARD_SIGNING)
  if (a2a::core::SignAgentCard({}, {}, {}).ok()) {
    return EXIT_FAILURE;
  }
#endif

  return EXIT_SUCCESS;
}
