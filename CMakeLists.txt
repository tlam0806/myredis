cmake_minimum_required(VERSION 3.20)
project(myredis LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(MYREDIS_BUILD_TESTS "Build unit tests" ON)
option(MYREDIS_BUILD_BENCH "Build micro-benchmarks" ON)
set(SANITIZER "" CACHE STRING "Sanitizer: '', 'address' (ASan+UBSan) or 'thread' (TSan)")

# Sanitizers apply to everything (including gtest/benchmark) so reports are complete.
if(SANITIZER STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(SANITIZER STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
elseif(NOT SANITIZER STREQUAL "")
  message(FATAL_ERROR "Unknown SANITIZER='${SANITIZER}'")
endif()

find_package(Threads REQUIRED)

# Warnings only on our own targets, not on fetched dependencies.
function(myredis_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endfunction()

# ---- core library ---------------------------------------------------------
add_library(myredis_core
  src/net/socket.cpp
  src/protocol/resp.cpp
  src/server/server.cpp
  src/server/handler.cpp
  src/server/command_batch.cpp
  src/server/shard.cpp
  src/server/client_thread.cpp
  src/server/reorder_buffer.cpp
  src/server/acceptor.cpp
  src/server/threaded_server.cpp
  src/store/store.cpp
)
# The readiness backend is picked at compile time: one implementation per OS,
# no virtual dispatch.
if(APPLE)
  target_sources(myredis_core PRIVATE src/net/poller_kqueue.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(myredis_core PRIVATE src/net/poller_epoll.cpp)
else()
  message(FATAL_ERROR "Only macOS (kqueue) and Linux (epoll) are supported")
endif()
target_include_directories(myredis_core PUBLIC src)
target_link_libraries(myredis_core PUBLIC Threads::Threads)
myredis_warnings(myredis_core)

add_executable(myredis src/main.cpp)
target_link_libraries(myredis PRIVATE myredis_core)
myredis_warnings(myredis)

# Latency at a fixed load: a client only, no dependencies. scripts/latency.py runs it.
add_executable(myredis_bench_latency EXCLUDE_FROM_ALL bench/bench_latency.cpp)
target_link_libraries(myredis_bench_latency PRIVATE Threads::Threads)
myredis_warnings(myredis_bench_latency)

# ---- dependencies ---------------------------------------------------------
include(FetchContent)

if(MYREDIS_BUILD_TESTS)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(myredis_tests
    tests/test_poller.cpp
    tests/test_resp.cpp
    tests/test_handler.cpp
    tests/test_command_batch.cpp
    tests/test_store.cpp
    tests/test_hash_table.cpp
    tests/test_incremental_hash_table.cpp
    tests/test_object_pool.cpp
    tests/test_server_smoke.cpp
    tests/test_spsc_queue.cpp
    tests/test_shard.cpp
    tests/test_client_thread.cpp
    tests/test_reorder_buffer.cpp
    tests/test_threaded_server.cpp
  )
  target_link_libraries(myredis_tests PRIVATE myredis_core GTest::gtest_main)
  myredis_warnings(myredis_tests)
  include(GoogleTest)
  # PRE_TEST: list the tests when ctest runs, not at build time, so a binary
  # that crashes on startup (e.g. a sanitizer runtime problem) doesn't break
  # the build and can still be run and debugged directly.
  gtest_discover_tests(myredis_tests DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 30)
endif()

if(MYREDIS_BUILD_BENCH)
  FetchContent_Declare(benchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(benchmark)

  add_executable(myredis_bench bench/bench_hashmap.cpp)
  target_link_libraries(myredis_bench PRIVATE myredis_core benchmark::benchmark)
  myredis_warnings(myredis_bench)

  # Memory used by Store per key: a plain program, not Google Benchmark.
  add_executable(myredis_bench_memory bench/bench_memory.cpp)
  target_link_libraries(myredis_bench_memory PRIVATE myredis_core)
  myredis_warnings(myredis_bench_memory)
endif()
