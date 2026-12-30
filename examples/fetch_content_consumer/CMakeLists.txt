cmake_minimum_required(VERSION 3.25)

project(a2a_cpp_fetch_content_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

set(A2A_CPP_GIT_REPOSITORY "https://github.com/MisterVVP/a2a-cpp.git" CACHE STRING "a2a-cpp Git repository")
set(A2A_CPP_GIT_TAG "ce359d5e844503c379916e023d79454c81f4b80f" CACHE STRING "a2a-cpp Git tag, branch, or commit")
set(A2A_EXAMPLE_APP "hello_agent" CACHE STRING "Example app to build")
set(A2A_EXAMPLE_APPS "" CACHE STRING "List of example apps to build and smoke-test together")

set(A2A_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(A2A_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(A2A_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  a2a_cpp
  GIT_REPOSITORY "${A2A_CPP_GIT_REPOSITORY}"
  GIT_TAG "${A2A_CPP_GIT_TAG}"
)
FetchContent_MakeAvailable(a2a_cpp)

function(add_a2a_example app target)
  set(source "${CMAKE_CURRENT_LIST_DIR}/../apps/${app}/main.cpp")
  if(NOT EXISTS "${source}")
    message(FATAL_ERROR "Unknown example app '${app}'. Expected ${source} to exist.")
  endif()

  add_executable(${target} "${source}")
  target_link_libraries(${target} PRIVATE a2a::client a2a::server a2a::core)

  if(app STREQUAL "asio_executor" OR app STREQUAL "blocking_executor" OR app STREQUAL "event_http_server")
    if(NOT TARGET a2a::asio)
      message(FATAL_ERROR "This coroutine example requires an SDK built with A2A_ENABLE_ASIO=ON")
    endif()
    target_link_libraries(${target} PRIVATE a2a::asio)
  endif()

  if(app STREQUAL "async_grpc_server" AND TARGET a2a::asio)
    target_link_libraries(${target} PRIVATE a2a::asio)
  endif()
endfunction()

if(A2A_EXAMPLE_APPS)
  enable_testing()
  foreach(app IN LISTS A2A_EXAMPLE_APPS)
    set(target "a2a_example_${app}")
    add_a2a_example("${app}" "${target}")
    if(app STREQUAL "streaming_client" OR app STREQUAL "streaming_server")
      add_test(NAME "${app}" COMMAND "${target}" --help)
    else()
      add_test(NAME "${app}" COMMAND "${target}")
    endif()
  endforeach()
else()
  add_a2a_example("${A2A_EXAMPLE_APP}" a2a_example)
endif()
