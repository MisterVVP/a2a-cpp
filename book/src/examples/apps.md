# Example applications

Run commands from the repository root. These small deterministic apps consume
public SDK targets through the [CMake consumer templates](../build/consumers.md).

## Build and run

Use the published tag for the example below. To validate the candidate before
publication, set `A2A_CPP_GIT_TAG` to the reviewed candidate commit.

```bash
cmake -S examples/fetch_content_consumer -B build-example \
  -DA2A_EXAMPLE_APP=hello_agent -DA2A_CPP_GIT_TAG=v0.6.0
cmake --build build-example --parallel
./build-example/a2a_example
```

Replace `hello_agent` with an app below. For an installed SDK, configure
`examples/installed_package_consumer` with `-DCMAKE_PREFIX_PATH=<install-prefix>`.
Multi-configuration Windows builds place the executable under `RelWithDebInfo/`.

Each app links `a2a::client`, `a2a::server` and `a2a::core` through the consumer
templates, prints concise task/status/event or delivery output, and exits
nonzero on an SDK error. Network streaming examples have their own
[client](streaming-client.md) and [server](streaming-server.md) guides.

## hello-agent

Smallest end-to-end in-process SDK example.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/hello_agent/main.cpp).

## simple-client

Client-side request construction and task fetch flow.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/simple_client/main.cpp).

## rest-server

Server-side REST transport setup and in-process handling.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/rest_server/main.cpp).

## json-rpc-server

Server-side JSON-RPC transport setup.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/json_rpc_server/main.cpp).

## grpc-server

gRPC service object setup and unary operation path.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/grpc_server/main.cpp).

## async-grpc-server

Read-only GetTask application registered through the native gRPC callback service.
Use an Asio-enabled v0.6.0 SDK and select `-DA2A_EXAMPLE_APP=async_grpc_server`.
`--smoke` starts a real server,
performs unary and finite-stream requests and shuts it down. Without `--smoke`, press Enter to stop.
The example requires an SDK built with `A2A_ENABLE_ASIO=ON` and links
`a2a::asio`; a package without that runtime reports exit code 77. See [Native async gRPC](../server/async-grpc.md) for installed
consumers, lifecycle ownership and graceful shutdown.

## push-notifications

Push notification configuration, store, and delivery abstraction.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/push_notifications/main.cpp).

## auth-policy-server

Server-side auth metadata handling and policy shape.

[Source](https://github.com/MisterVVP/a2a-cpp/blob/main/examples/apps/auth_policy_server/main.cpp).

## SDK v0.6.0 async navigation

Use [async consumer setup](../build/consumers.md#async-consumers-sdk-v060) for
the v0.6.0 examples.

| App | Target / build choice | Guide |
|---|---|---|
| `async_unary_client` | `a2a::client`, with built-in HTTP when libcurl is available | [Async unary calls](../client/async-unary.md) |
| `asio_executor`, `blocking_executor` | `a2a::asio`, `A2A_ENABLE_ASIO=ON` | [Coroutine runtime](../server/asio-coroutines.md) |
| `async_grpc_server` | `a2a::asio`, `A2A_ENABLE_ASIO=ON` | [Native async gRPC](../server/async-grpc.md) |
| `event_http_server` | `a2a::asio`, `A2A_ENABLE_ASIO=ON` | [Event-driven HTTP/SSE](../server/event-http.md) |

Installed packages must have been built with the required feature; a downstream
CMake option cannot add missing SDK targets. All examples accept `--smoke` for
finite validation. PostgreSQL-backed application work still performs synchronous
store I/O.
