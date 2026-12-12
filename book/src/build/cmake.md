# Build with CMake

`a2a-cpp` is a C++20 SDK built and packaged with CMake. The project can be used directly from source with `FetchContent`, installed into a CMake package prefix, or built with dependencies supplied by vcpkg.

## Requirements

- CMake 3.25 or newer.
- A C++20 compiler.
- gRPC C++ 1.86.0+ and its matching Protobuf and Abseil packages.
- simdjson 3.0+ for SDK JSON parsing, including builds with signing disabled.
- Optional: libcurl for the default buffered outbound HTTP implementation.
- Optional: Boost 1.92+ headers and CMake package configuration when `A2A_ENABLE_ASIO=ON`
  for [coroutine executors](../server/asio-coroutines.md).
- Optional: PostgreSQL client libraries when `A2A_ENABLE_POSTGRES_STORE=ON`.
- Optional: OpenSSL 3.0+ when `A2A_ENABLE_SIGNING=ON`.

On Ubuntu-like systems, the repository helper installs the dependencies used by CI:

```bash
./scripts/install_build_deps.sh
export CMAKE_PREFIX_PATH="$HOME/.local/a2a-deps/grpc${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
```

On macOS, install equivalent packages with Homebrew:

```bash
brew install cmake ninja grpc curl simdjson
```

On Windows, install Visual Studio 2022 with the **Desktop development with C++** workload and Git for Windows. Then run the repository dependency helper from Git Bash:

```bash
./scripts/install_build_deps.sh
```

## Configure from source

The default source build enables tests, keeps the curated example apps out of the top-level build, and enables libcurl-backed HTTP support when CMake can find `CURL::libcurl`.

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DA2A_ENABLE_TESTING=ON
```

When dependencies are installed outside standard search paths, pass a CMake prefix path:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_PREFIX_PATH="/opt/homebrew;/opt/homebrew/opt/curl"
```

## Build and test

An installed SDK package requires the exact gRPC and Protobuf versions used to
build it. Use the same dependency prefix for the SDK and its consumers, so the
public generated headers and the linked C++ runtimes agree. Rebuild the SDK when
changing either dependency version.

Single-configuration generators:

```bash
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Visual Studio generators from Git Bash:

```bash
cmake --build build --config RelWithDebInfo --parallel
ctest --test-dir build -C RelWithDebInfo --output-on-failure
```

For the repository's full local code validation flow, run:

```bash
./scripts/verify_changes.sh
```

That script runs the same main gates expected before a code PR: formatting, configure/build, tests, and clang-tidy.

## CMake options

| Option | Default | Description |
| --- | --- | --- |
| `A2A_ENABLE_TESTING` | `ON` | Builds unit and integration tests and enables CTest. |
| `A2A_BUILD_EXAMPLES` | `ON` | Compatibility/message-only option for the root build today; curated examples are built as standalone consumers from `examples/fetch_content_consumer` or `examples/installed_package_consumer`. |
| `A2A_BUILD_BENCHMARKS` | `OFF` | Builds benchmark targets under `benchmarks/`. |
| `A2A_ENABLE_LIBCURL` | `ON` | Enables the default libcurl-backed outbound HTTP implementation when libcurl is found. Disable it to require injected requesters/fetchers. |
| `A2A_ENABLE_ASIO` | `OFF` | Builds the coroutine server runtime, callback gRPC server, and event-driven HTTP listener. |
| `A2A_ENABLE_POSTGRES_STORE` | `OFF` | Builds PostgreSQL-backed store targets when PostgreSQL dependencies are available. |
| `A2A_ENABLE_SIGNING` | `OFF` | Builds Ed25519 Agent Card signing and verification. |

## Generated protobuf headers

The SDK generates A2A protocol C++ sources during the build. Primary generated A2A headers are written under `build/generated/a2a/v1/`, and generated Google API annotation headers are written under `build/generated/google/api/`.

Those generated headers are installed with the SDK, so downstream projects should include headers from the installed package rather than copying build-tree generated files.

## Install as a CMake package

Install the SDK to a prefix:

```bash
cmake --install build --prefix /tmp/a2a-cpp-install
```

For Visual Studio, pass `--config RelWithDebInfo` if you built that configuration.
The install tree includes public headers, generated protobuf headers, libraries,
and package configuration files under `${CMAKE_INSTALL_LIBDIR}/cmake/a2a_cpp`.

A downstream project can then consume the installed package:

```cmake
cmake_minimum_required(VERSION 3.25)
project(my_a2a_app LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(a2a_cpp 0.6.0 EXACT CONFIG REQUIRED)

add_executable(my_a2a_app main.cpp)
target_link_libraries(my_a2a_app PRIVATE a2a::client a2a::server a2a::core)
```

Configure that downstream project with `CMAKE_PREFIX_PATH` pointing at the SDK
install prefix and any dependency prefixes outside normal search paths. If you
built the SDK with vcpkg, use the same toolchain and triplets on the consumer's
first configure. Build and install the same configuration on multi-config
generators.

```bash
cmake -S path/to/app -B build-app \
  -DCMAKE_PREFIX_PATH=/tmp/a2a-cpp-install
cmake --build build-app --parallel
```

## FetchContent consumer

Source integration uses CMake `FetchContent`. This example selects the untagged
candidate branch. Replace `GIT_TAG` with a full reviewed commit for reproducible
builds, or a published release tag:

```cmake
include(FetchContent)

set(A2A_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(A2A_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(A2A_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  a2a_cpp
  GIT_REPOSITORY https://github.com/MisterVVP/a2a-cpp.git
  GIT_TAG release/v0.6.0
)
FetchContent_MakeAvailable(a2a_cpp)

target_link_libraries(my_a2a_app PRIVATE a2a::client a2a::server a2a::core)
```

See `examples/fetch_content_consumer/` for a minimal runnable consumer.

## Exported targets

Common exported targets include:

- `a2a::core` for shared core types and utilities.
- `a2a::client` for client APIs.
- `a2a::server` for server APIs.
- `a2a::http` for the HTTP client support used by higher-level targets.
- `a2a::proto_generated` for generated protobuf bindings.
- `a2a::asio` when the coroutine server runtime is enabled.
- `a2a::store_postgres` when PostgreSQL store support is enabled.
- `a2a::signing` when Agent Card signing is enabled.

Most applications should link the smallest set they use. The examples link `a2a::client`, `a2a::server`, and `a2a::core` for a combined client/server sample.
The installed configuration exposes `A2A_CPP_HAS_ASIO`,
`A2A_CPP_HAS_POSTGRES_STORE`, `A2A_CPP_HAS_AGENT_CARD_SIGNING`, and
`A2A_CPP_HAS_LIBCURL`. Optional features are selected when building the SDK.

## Build the curated examples

Use the repository runner for FetchContent examples:

```bash
./scripts/run_examples.sh build-example hello_agent
```

When `VCPKG_ROOT` is set, the runner forwards the vcpkg toolchain and optional target/host triplets. It builds `RelWithDebInfo` by default and finds either `build-example-hello_agent/a2a_example` or the Visual Studio output at `build-example-hello_agent/RelWithDebInfo/a2a_example.exe`.

Windows Git Bash:

```bash
./scripts/install_build_deps.sh
rm -rf build-example-hello_agent
./scripts/run_examples.sh build-example hello_agent
```

## Platform notes

- Linux CI configures with CMake and validates build, tests, examples, clang-format, clang-tidy, coverage, and selected sanitizer/interop flows.
- macOS CI builds with Homebrew-provided dependencies and Ninja, then runs all registered CTest tests, including available Python-backed checks.
- Windows CI and local Windows builds use vcpkg manifest dependencies and the Visual Studio 2022 generator. CI runs all registered C++ tests and the applicable Python-backed checks; three POSIX/compilation-database-dependent script tests are excluded with reasons documented in the workflow. See [vcpkg](vcpkg.md) for the helper script, manifest, triplet, and overlay details.

## SDK v0.6.0 candidate builds

SDK v0.6.0 targets A2A protocol 1.0 (v1.0.1 specification).
For candidate validation, use your reviewed checkout with
`FETCHCONTENT_SOURCE_DIR_A2A_CPP`, or pin a full reviewed candidate commit.
Do not require the `v0.6.0` tag before it is published. See
[async consumer setup](consumers.md#async-consumers-sdk-v060) for both installation
paths, Boost setup and the event HTTP example. PostgreSQL store I/O remains
synchronous even when coroutine execution is enabled.
