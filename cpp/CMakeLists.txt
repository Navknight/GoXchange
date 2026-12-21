cmake_minimum_required(VERSION 3.20)
project(lob LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LOB_NATIVE "Tune code generation for this CPU (-march=native)" ON)
option(LOB_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(LOB_TSAN "Build with ThreadSanitizer" OFF)

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)
if(LOB_NATIVE)
  add_compile_options(-march=native)
endif()
if(LOB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
if(LOB_TSAN)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

find_package(Threads REQUIRED)

add_library(lob INTERFACE)
target_include_directories(lob INTERFACE include)
target_link_libraries(lob INTERFACE Threads::Threads)

add_library(lob_support INTERFACE)
target_include_directories(lob_support INTERFACE support)
target_link_libraries(lob_support INTERFACE lob)

find_package(GTest REQUIRED)
enable_testing()

add_executable(lob_tests
  tests/object_pool_test.cpp
  tests/spsc_queue_test.cpp
  tests/mpsc_queue_test.cpp
  tests/order_book_test.cpp
  tests/differential_test.cpp
  tests/engine_test.cpp
  tests/replay_test.cpp
  tests/itch_parser_test.cpp
  tests/itch_book_test.cpp
  tests/backtest_test.cpp)
target_link_libraries(lob_tests PRIVATE lob_support GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(lob_tests DISCOVERY_TIMEOUT 60)

# Order-entry gateway (include/gw/). GW_BUG compiles in one of three
# deliberate bugs, to check that the tests catch each (tools/gw_bugs.sh).
set(GW_BUG 0 CACHE STRING "Inject gateway bug 1, 2 or 3 (0 = none)")
add_library(gw INTERFACE)
target_link_libraries(gw INTERFACE lob)
target_compile_definitions(gw INTERFACE GW_BUG=${GW_BUG})

add_executable(gw_tests
  tests/gw_protocol_test.cpp
  tests/gw_risk_test.cpp
  tests/gw_session_test.cpp
  tests/gw_e2e_test.cpp)
target_link_libraries(gw_tests PRIVATE gw lob_support GTest::gtest_main)
gtest_discover_tests(gw_tests DISCOVERY_TIMEOUT 60)

add_executable(gw_server tools/gw_server.cpp)
target_link_libraries(gw_server PRIVATE gw)

add_executable(gw_dash tools/gw_dash.cpp)
target_link_libraries(gw_dash PRIVATE gw)

add_executable(gw_load tools/gw_load.cpp)
target_include_directories(gw_load PRIVATE bench)
target_link_libraries(gw_load PRIVATE gw)

add_executable(bench_gateway bench/bench_gateway.cpp)
target_link_libraries(bench_gateway PRIVATE gw lob_support)

add_executable(bench_book bench/bench_book.cpp)
target_link_libraries(bench_book PRIVATE lob_support)

add_executable(bench_engine bench/bench_engine.cpp)
target_link_libraries(bench_engine PRIVATE lob_support)

add_executable(bench_replay bench/bench_replay.cpp)
target_link_libraries(bench_replay PRIVATE lob_support)

add_executable(bench_queue bench/bench_queue.cpp)
target_link_libraries(bench_queue PRIVATE lob_support)

add_executable(itch_replay tools/itch_replay.cpp)
target_include_directories(itch_replay PRIVATE bench)
target_link_libraries(itch_replay PRIVATE lob)

add_executable(backtest tools/backtest.cpp)
target_link_libraries(backtest PRIVATE lob)

add_executable(itch_synth tools/itch_synth.cpp)
target_link_libraries(itch_synth PRIVATE lob_support)

set(LOB_HARNESS "" CACHE PATH "matching-engine-benchmark checkout")
if(LOB_HARNESS)
  add_library(lob_adapter SHARED bench/harness_adapter.cpp)
  target_include_directories(lob_adapter PRIVATE ${LOB_HARNESS}/api)
  target_link_libraries(lob_adapter PRIVATE lob)
  set_target_properties(lob_adapter PROPERTIES PREFIX "" POSITION_INDEPENDENT_CODE ON)
endif()
