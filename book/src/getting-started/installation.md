# Installation and Build

This page describes the SDK `v0.6.0` release candidate. In stable
`v0.5.2`, simdjson is required only when signing is enabled.

Check out `release/v0.6.0` or the full reviewed candidate commit before following
the source-build instructions. The candidate does not require a `v0.6.0` tag.

## Choose an integration method

Use the workflow that matches your application:

- Build the SDK directly from source as described below.
- Use CMake [`FetchContent`](../build/cmake.md#fetchcontent-consumer) and pin a release tag or reviewed commit.
- Install the SDK as a CMake package and consume it with [`find_package`](../build/cmake.md#install-as-a-cmake-package).
- Consume the repository-local [`vcpkg` overlay port](../build/vcpkg.md#consume-a2a-cpp-through-the-repository-overlay-port).

## Prerequisites

Install these tools before configuring the repository:

- CMake 3.25 or newer.
- A C++20 compiler: GCC, Clang, AppleClang, or Visual Studio 2022.
- gRPC C++ 1.86.0 or newer with `grpc_cpp_plugin`, plus its matching Protobuf
  and Abseil CMake packages and the corresponding `protoc`.
- simdjson 3.0 or newer (required even with signing disabled).
- libcurl when using the built-in HTTP, JSON-RPC, or SSE clients.
- `clang-format` and `clang-tidy` for contributor validation.
- Optional: Doxygen for API reference generation.
- Optional: PostgreSQL client libraries when building PostgreSQL-backed stores.

### Debian or Ubuntu

```bash
./scripts/install_build_deps.sh
export CMAKE_PREFIX_PATH="$HOME/.local/a2a-deps/grpc${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
cmake --version
```

The installer supports Debian 12+ and Ubuntu 24.04+. It installs build tools and
system libraries with apt, then builds gRPC 1.86.0 with the upstream release's
Protobuf, Abseil, RE2, and c-ares revisions. The default prefix is
`$HOME/.local/a2a-deps/grpc`. Set `A2A_GRPC_INSTALL_PREFIX` to install elsewhere
and use that prefix in `CMAKE_PREFIX_PATH`. Set `A2A_GRPC_BUILD_JOBS` to change the
dependency build's default parallelism of two jobs.

On older releases or other distributions, install the prerequisites above manually.
Ubuntu 22.04 and Debian 11 package simdjson versions below 3.0; build a compatible
version into a local prefix instead:

```bash
git clone --depth 1 --branch v3.12.3 https://github.com/simdjson/simdjson.git
cmake -S simdjson -B simdjson/build \
  -DCMAKE_BUILD_TYPE=Release \
  -DSIMDJSON_DEVELOPER_MODE=OFF \
  -DCMAKE_INSTALL_PREFIX="$PWD/simdjson/install"
cmake --build simdjson/build --parallel
cmake --install simdjson/build
cmake -S . -B build -DCMAKE_PREFIX_PATH="$PWD/simdjson/install"
```

Install CMake 3.25+ separately if the distribution's CMake is older.

The same script also supports Windows when run from Git Bash.

### macOS

```bash
brew install cmake ninja grpc curl simdjson
```

If Homebrew supplies gRPC older than 1.86.0, build the pinned dependency stack
with the same installer used by the macOS CI job:

```bash
brew install cmake ninja openssl@3 curl simdjson
CMAKE_PREFIX_PATH="$(brew --prefix openssl@3)" cmake \
  -DA2A_GRPC_INSTALL_PREFIX="$HOME/.local/a2a-deps/grpc" \
  -P cmake/InstallGrpc.cmake
export CMAKE_PREFIX_PATH="$HOME/.local/a2a-deps/grpc${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
```

When enabling PostgreSQL-backed stores, also install the PostgreSQL client package:

```bash
brew install libpq
```

### Windows Git Bash

Install Visual Studio 2022 with the **Desktop development with C++** workload and Git for Windows. Open Git Bash in the repository root and run:

```bash
./scripts/install_build_deps.sh
```

The script first checks `VCPKG_ROOT`, then searches for `vcpkg.exe` or `vcpkg` on `PATH`, and then checks `$HOME/vcpkg`. It clones and bootstraps vcpkg under `${VCPKG_ROOT:-$HOME/vcpkg}` only when an existing installation is not found. It installs the dependencies declared by the root `vcpkg.json` and prints the resolved `VCPKG_ROOT`, target triplet, and host triplet when it finishes.

Override `VCPKG_ROOT`, `VCPKG_TARGET_TRIPLET`, or `VCPKG_HOST_TRIPLET` before running the script when needed. Keep the resolved `VCPKG_ROOT` value for the CMake configuration step below; do not reset it to `$HOME/vcpkg` when the script found vcpkg elsewhere.

For PostgreSQL-enabled Windows builds, select the root manifest's
`postgres-store` feature and enable `A2A_ENABLE_POSTGRES_STORE`, or select the
overlay port's `postgres-store` feature. See [Build with vcpkg](../build/vcpkg.md#enable-optional-features).

## Configure from source

On Linux:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
```

On macOS, use the same Homebrew prefixes validated by CI:

```bash
CMAKE_PREFIX_PATH="${CMAKE_PREFIX_PATH:+$CMAKE_PREFIX_PATH:}$(brew --prefix):$(brew --prefix curl)" \
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
```

When `A2A_ENABLE_POSTGRES_STORE=ON`, append `$(brew --prefix libpq)` to `CMAKE_PREFIX_PATH`.

On Windows Git Bash, set `VCPKG_ROOT` to the value printed by `install_build_deps.sh` or to an existing vcpkg checkout:

```bash
export VCPKG_ROOT="/path/to/vcpkg"
export VCPKG_TARGET_TRIPLET="${VCPKG_TARGET_TRIPLET:-x64-windows}"
export VCPKG_HOST_TRIPLET="${VCPKG_HOST_TRIPLET:-$VCPKG_TARGET_TRIPLET}"
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET="$VCPKG_TARGET_TRIPLET" \
  -DVCPKG_HOST_TRIPLET="$VCPKG_HOST_TRIPLET"
```

If a build directory was first configured without the vcpkg toolchain, delete it before reconfiguring. CMake caches the toolchain during the first configure.

Useful options:

| Option | Default | Purpose |
|---|---:|---|
| `A2A_ENABLE_TESTING` | `ON` | Builds unit and integration tests. |
| `A2A_BUILD_EXAMPLES` | `ON` | Keeps the root project compatible with example-related CI messaging; curated examples are built as standalone consumers. |
| `A2A_BUILD_BENCHMARKS` | `OFF` | Builds the optional Google Benchmark suite. |
| `A2A_ENABLE_LIBCURL` | `ON` | Enables default outbound HTTP and SSE support when `CURL::libcurl` is found. |
| `A2A_ENABLE_POSTGRES_STORE` | `OFF` | Builds PostgreSQL task and push-notification stores. |

## Build and test

Linux or macOS:

```bash
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows Visual Studio generators are multi-configuration; run these commands from Git Bash:

```bash
cmake --build build --config RelWithDebInfo --parallel
ctest --test-dir build -C RelWithDebInfo --output-on-failure
```

Generate only protobuf outputs when needed:

```bash
cmake --build build --target a2a_proto_codegen
```

Generated A2A headers are written under `build/generated/a2a/v1/`. Generated Google API annotation headers are written under `build/generated/google/api/`. Both sets are installed with the SDK.

## Install CMake package artifacts

```bash
cmake --install build --prefix /tmp/a2a-cpp-install
```

On a Visual Studio build, also pass `--config RelWithDebInfo`.

The install tree includes public headers, generated protobuf headers, libraries, and CMake package files under `${CMAKE_INSTALL_LIBDIR}/cmake/a2a_cpp`, commonly `lib/cmake/a2a_cpp`.

## Contributor validation

For code changes in a Linux CI-compatible environment, run the canonical validation script before opening or updating a PR:

```bash
./scripts/verify_changes.sh
```

The script runs the same main validation categories as CI: formatting, configure/build, tests, and clang-tidy. It runs `clang-format -i` first and can modify tracked C and C++ files, so review `git diff` after it completes.

The current script assumes a Unix environment with `nproc` and a single-configuration build. On macOS or Windows, use the platform-specific configure, build, and test commands above and run the required formatting and clang-tidy checks separately.

For documentation-only mdBook changes, build the book:

```bash
mdbook build book
```

## Optional async server package

The SDK v0.6.0 candidate keeps synchronous builds as the default. Async unary
clients are in `a2a::client`. Coroutine execution, native async gRPC, and the
event-driven HTTP/SSE server additionally require Boost 1.92.0+,
`-DA2A_ENABLE_ASIO=ON`, and linking `a2a::asio`.

With vcpkg, select `a2a-cpp[asio]` or `a2a-cpp[asio,postgres-store]` from the
repository overlay. See [async consumers](../build/consumers.md#async-consumers-sdk-v060)
and the [coroutine guide](../server/asio-coroutines.md) for dependency and
standard-library requirements. PostgreSQL I/O remains synchronous.
