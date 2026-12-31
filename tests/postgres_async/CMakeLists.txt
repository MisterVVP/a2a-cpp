cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(a2a_postgres_async_comparison LANGUAGES CXX)
  include(CTest)
endif()

include(../../cmake/BoostVersion.cmake)
find_package(Boost ${A2A_BOOST_VERSION} CONFIG REQUIRED)
find_package(PostgreSQL REQUIRED)
find_package(Threads REQUIRED)

add_executable(postgres_async_comparison postgres_comparison.cpp postgres_session.cpp)
set_target_properties(postgres_async_comparison PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(postgres_async_comparison PRIVATE cxx_std_20)
target_include_directories(postgres_async_comparison PRIVATE ../../include)
target_link_libraries(postgres_async_comparison PRIVATE Boost::headers PostgreSQL::PostgreSQL Threads::Threads)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(postgres_async_comparison PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

if(BUILD_TESTING)
  foreach(mode IN ITEMS sync async)
    foreach(workload IN ITEMS lookup write transaction hot_transaction slow_lookup cancel)
      set(load 12 4 2 4)
      if(workload STREQUAL "cancel")
        set(load 1 1 1 0)
      endif()
      add_test(NAME postgres_comparison_${mode}_${workload}
        COMMAND postgres_async_comparison ${mode} ${workload} ${load})
      set_tests_properties(postgres_comparison_${mode}_${workload}
        PROPERTIES RESOURCE_LOCK postgres_async_session SKIP_RETURN_CODE 77 TIMEOUT 30)
    endforeach()
  endforeach()
endif()
