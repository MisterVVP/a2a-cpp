cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/GrpcVersion.cmake")

if(NOT A2A_GRPC_INSTALL_PREFIX)
  message(FATAL_ERROR "Set A2A_GRPC_INSTALL_PREFIX to a writable dependency prefix")
endif()
if(NOT A2A_GRPC_BUILD_JOBS)
  set(A2A_GRPC_BUILD_JOBS 2)
endif()
set(build_variant release)
set(sanitizer_flags)
if(A2A_GRPC_TSAN)
  set(build_variant tsan)
  set(sanitizer_flags
    "-DCMAKE_C_FLAGS=-fsanitize=thread -fno-omit-frame-pointer"
    "-DCMAKE_CXX_FLAGS=-fsanitize=thread -fno-omit-frame-pointer")
endif()

cmake_path(ABSOLUTE_PATH A2A_GRPC_INSTALL_PREFIX NORMALIZE)
set(stamp "${A2A_GRPC_INSTALL_PREFIX}/share/a2a-grpc/installed")
if(EXISTS "${stamp}" AND EXISTS "${A2A_GRPC_INSTALL_PREFIX}/bin/protoc"
    AND EXISTS "${A2A_GRPC_INSTALL_PREFIX}/bin/grpc_cpp_plugin"
    AND EXISTS "${A2A_GRPC_INSTALL_PREFIX}/lib/cmake/grpc/gRPCConfig.cmake")
  file(READ "${stamp}" installed)
  if(installed STREQUAL "${A2A_GRPC_REVISION}-${build_variant}\n")
    return()
  endif()
endif()

find_package(Git REQUIRED)
cmake_path(GET A2A_GRPC_INSTALL_PREFIX PARENT_PATH dependency_dir)
set(source "${dependency_dir}/grpc-source-${A2A_GRPC_VERSION}")
set(build "${dependency_dir}/grpc-build-${A2A_GRPC_VERSION}-${build_variant}")
if(NOT EXISTS "${source}/.git")
  execute_process(COMMAND "${GIT_EXECUTABLE}" clone --depth 1 --branch "v${A2A_GRPC_VERSION}"
    https://github.com/grpc/grpc.git "${source}" COMMAND_ERROR_IS_FATAL ANY)
endif()
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" rev-parse HEAD
  OUTPUT_VARIABLE revision OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
if(NOT revision STREQUAL A2A_GRPC_REVISION)
  message(FATAL_ERROR "Expected gRPC ${A2A_GRPC_REVISION} in ${source}, found ${revision}")
endif()
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" submodule update --init --recursive --depth 1 --jobs 4 --
  third_party/abseil-cpp third_party/cares/cares third_party/grpc-proto third_party/protobuf
  third_party/re2 COMMAND_ERROR_IS_FATAL ANY)

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${source}" -B "${build}" -G Ninja
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20
  ${sanitizer_flags}
  "-DCMAKE_INSTALL_PREFIX=${A2A_GRPC_INSTALL_PREFIX}" -DCMAKE_INSTALL_LIBDIR=lib
  -DgRPC_INSTALL=ON -DgRPC_BUILD_TESTS=OFF -DRE2_BUILD_TESTING=OFF -DgRPC_DOWNLOAD_ARCHIVES=OFF
  -DgRPC_SSL_PROVIDER=package -DgRPC_ZLIB_PROVIDER=package
  -DgRPC_BUILD_GRPC_CSHARP_PLUGIN=OFF -DgRPC_BUILD_GRPC_NODE_PLUGIN=OFF
  -DgRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN=OFF -DgRPC_BUILD_GRPC_PHP_PLUGIN=OFF
  -DgRPC_BUILD_GRPC_PYTHON_PLUGIN=OFF -DgRPC_BUILD_GRPC_RUBY_PLUGIN=OFF
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${build}" --parallel "${A2A_GRPC_BUILD_JOBS}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${build}"
  COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${stamp}" "${A2A_GRPC_REVISION}-${build_variant}\n")
