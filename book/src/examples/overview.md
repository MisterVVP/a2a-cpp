# a2a-cpp examples

The repository contains user-facing CMake consumer examples for the a2a-cpp SDK. The examples are small applications under `examples/apps/`, and the two consumer templates build the same app sources in the two common downstream integration modes.

- `fetch_content_consumer/` shows how to consume a2a-cpp directly from a Git repository with CMake `FetchContent`.
- `installed_package_consumer/` shows how to consume an installed SDK package with `find_package(a2a_cpp CONFIG REQUIRED)`.

## Applications

- `hello_agent`: smallest end-to-end in-process client/server example.
- `simple_client`: deterministic client-side request construction and task fetch flow.
- `rest_server`: REST server transport setup and in-process request handling.
- `json_rpc_server`: JSON-RPC server transport setup with a client request.
- `grpc_server`: gRPC service object setup with a unary call path.
- `streaming_client`: client-side streaming consumption with deterministic server-sent events.
- `streaming_server`: server-side stream session publication and consumption.
- `push_notifications`: push notification store and delivery abstraction.
- `auth_policy_server`: auth metadata handling shape for server-side policy examples.

## FetchContent consumer

```bash
cmake -S examples/fetch_content_consumer -B build-example -DA2A_EXAMPLE_APP=hello_agent
cmake --build build-example --parallel
./build-example/a2a_example
```

## Installed package consumer

```bash
cmake -S examples/installed_package_consumer -B build-installed-example -DCMAKE_PREFIX_PATH=<install-prefix> -DA2A_EXAMPLE_APP=hello_agent
cmake --build build-installed-example --parallel
./build-installed-example/a2a_example
```

## Smoke runner

Run every app through the FetchContent consumer template:

```bash
./scripts/run_examples.sh
```

Run selected apps:

```bash
./scripts/run_examples.sh hello_agent streaming_server push_notifications
```

Set `A2A_EXAMPLE_APPS` to a semicolon-separated list in the FetchContent
consumer to build several apps against one SDK build. Run the registered
smoke tests with CTest.

## Learning paths

`apps/` contains focused, deterministic capability examples. `tutorials/` contains realistic, separately deployable multi-process applications that consume the installed public SDK. The recommended path is `hello_agent`, then either the Job Application Assistant or Customer Support Copilot, then the streaming client/server examples.

## Guides

- [Example applications](apps.md)
- [Streaming client](streaming-client.md) and [server](streaming-server.md)
- [Production tutorials](tutorials.md)
- [CMake consumer templates](../build/consumers.md)

## Try the opt-in async examples

SDK v0.6.0 adds `async_unary_client` (no Asio requirement), `asio_executor`,
`blocking_executor`, `async_grpc_server`, and `event_http_server`.
Follow [async consumer setup](../build/consumers.md#async-consumers-sdk-v060)
to build them from FetchContent or an installed package. Coroutine server
examples require `A2A_ENABLE_ASIO=ON` and link `a2a::asio`; synchronous builds
remain the default. PostgreSQL store I/O remains synchronous.
