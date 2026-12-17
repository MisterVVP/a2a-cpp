# Quickstart: Build and Run Examples

The curated examples build app sources the same way downstream applications consume the SDK.

## 1. Install dependencies

Follow the platform instructions in [Installation and Build](installation.md).
On Debian, Ubuntu, and Windows Git Bash, run the repository helper before the
example runner:

```bash
./scripts/install_build_deps.sh
# On Debian or Ubuntu
export CMAKE_PREFIX_PATH="$HOME/.local/a2a-deps/grpc${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
```

## 2. Run the smallest end-to-end example

Linux or macOS:

```bash
./scripts/run_examples.sh build-example hello_agent
```

Windows Git Bash cleanup and rebuild:

```bash
rm -rf build-example-hello_agent
./scripts/run_examples.sh build-example hello_agent
```

The executable is written to `build-example-hello_agent/a2a_example` on single-configuration generators and to `build-example-hello_agent/RelWithDebInfo/a2a_example.exe` with Visual Studio.

`hello_agent` creates a minimal in-process client/server flow and exits deterministically.

## 3. Try transport-specific examples

```bash
./scripts/run_examples.sh build-example rest_server json_rpc_server grpc_server
```

These examples cover server transport setup and deterministic request handling across REST, JSON-RPC, and gRPC.

## 4. Try streaming, push, and auth examples

```bash
./scripts/run_examples.sh build-example streaming_client streaming_server push_notifications auth_policy_server
```

Use these when validating event streams, webhook configuration flows, or server-side auth metadata policy shapes. On Windows, the runner automatically forwards the vcpkg toolchain and locates the Visual Studio configuration output when `VCPKG_ROOT` is set.

## 5. Consume an installed SDK package

After installing the v0.6.0 [CMake package](../build/cmake.md#install-as-a-cmake-package),
build the same app source against that prefix:

```bash
cmake -S examples/installed_package_consumer -B build-installed-example \
  -DCMAKE_PREFIX_PATH=/tmp/a2a-cpp-install \
  -DA2A_EXAMPLE_APP=hello_agent
cmake --build build-installed-example --parallel
./build-installed-example/a2a_example
```

For Visual Studio, pass the toolchain and triplets used to build the SDK, add
`--config RelWithDebInfo` to the build, and run
`build-installed-example/RelWithDebInfo/a2a_example.exe`. For a managed install,
use the [vcpkg overlay](../build/consumers.md#with-the-local-vcpkg-overlay).

## 6. Validate your local checkout

```bash
./scripts/verify_changes.sh
```

For documentation-only edits, use `mdbook build book` instead of the full code validation flow.

## Continue with a production tutorial

The standalone projects under `examples/tutorials/` demonstrate a CLI discovering
a coordinator that delegates to a specialist over HTTP+JSON. The
[tutorial guide](../examples/tutorials.md) covers the native Job Application
Assistant smoke run and the Docker Compose flow for Customer Support Copilot.

## Try the opt-in async examples

SDK v0.6.0 adds `async_unary_client` (no Asio requirement), `asio_executor`,
`blocking_executor`, `async_grpc_server`, and `event_http_server`.
Follow [async consumer setup](../build/consumers.md#async-consumers-sdk-v060)
to build them from FetchContent or an installed package. Coroutine server
examples require `A2A_ENABLE_ASIO=ON` and link `a2a::asio`; synchronous builds
remain the default. PostgreSQL store I/O remains synchronous.
