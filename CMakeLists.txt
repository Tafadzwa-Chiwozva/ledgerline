cmake_minimum_required(VERSION 3.20)

project(ledgerline
    VERSION 0.1.0
    DESCRIPTION "Low-latency limit order book and matching engine"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Options
option(LEDGERLINE_BUILD_TESTS "Build tests" ON)
option(LEDGERLINE_BUILD_BENCH "Build benchmarks" ON)
option(LEDGERLINE_BUILD_TOOLS "Build tools" ON)
option(LEDGERLINE_BUILD_FUZZ "Build fuzz targets" OFF)
option(LEDGERLINE_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(LEDGERLINE_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(LEDGERLINE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

# Compiler warnings
add_library(ledgerline_warnings INTERFACE)
target_compile_options(ledgerline_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:
        -Wall -Wextra -Wpedantic -Werror
        -Wconversion -Wsign-conversion
        -Wcast-qual -Wcast-align
        -Wold-style-cast -Woverloaded-virtual
        -Wnon-virtual-dtor -Wshadow
        -Wformat=2 -Wdouble-promotion
        -Wnull-dereference
        -Wno-unused-parameter
    >
    $<$<CXX_COMPILER_ID:GNU>:
        -Wlogical-op -Wduplicated-cond -Wduplicated-branches
    >
)

# Sanitizer support
add_library(ledgerline_sanitizers INTERFACE)
if(LEDGERLINE_ENABLE_ASAN)
    target_compile_options(ledgerline_sanitizers INTERFACE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(ledgerline_sanitizers INTERFACE -fsanitize=address)
endif()
if(LEDGERLINE_ENABLE_UBSAN)
    target_compile_options(ledgerline_sanitizers INTERFACE -fsanitize=undefined -fno-omit-frame-pointer)
    target_link_options(ledgerline_sanitizers INTERFACE -fsanitize=undefined)
endif()
if(LEDGERLINE_ENABLE_TSAN)
    target_compile_options(ledgerline_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(ledgerline_sanitizers INTERFACE -fsanitize=thread)
endif()

# Main library (header-only for now, but structured for future split)
add_library(ledgerline INTERFACE)
target_include_directories(ledgerline INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(ledgerline INTERFACE ledgerline_warnings ledgerline_sanitizers)
target_compile_features(ledgerline INTERFACE cxx_std_20)

# Replay and other non-header translation units. The book itself is header-only
# so the hot path inlines into the tests, the replay tool, and the harness adapter.
add_library(ledgerline_core STATIC
    src/replay.cpp
)
target_link_libraries(ledgerline_core PUBLIC ledgerline)

# Fetch dependencies
include(FetchContent)

if(LEDGERLINE_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.14.0
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()

if(LEDGERLINE_BUILD_BENCH)
    FetchContent_Declare(
        benchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG v1.8.3
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(benchmark)
endif()

# Coinbase feed. Built for tests and the CLI. The fuzzer leaves both off so it
# does not fetch simdjson or IXWebSocket.
if(LEDGERLINE_BUILD_TESTS OR LEDGERLINE_BUILD_TOOLS)
    FetchContent_Declare(
        simdjson
        GIT_REPOSITORY https://github.com/simdjson/simdjson.git
        GIT_TAG v3.13.0
        GIT_SHALLOW TRUE
    )
    set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(simdjson)

    FetchContent_Declare(
        ixwebsocket
        GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
        GIT_TAG v11.4.5
        GIT_SHALLOW TRUE
    )
    set(USE_TLS ON CACHE BOOL "" FORCE)
    set(USE_OPEN_SSL ON CACHE BOOL "" FORCE)
    set(BUILD_DEMO OFF CACHE BOOL "" FORCE)
    set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(ixwebsocket)

    add_library(ledgerline_feed STATIC
        src/feed_parse.cpp
        src/feed_log.cpp
        src/backtest.cpp
    )
    target_link_libraries(ledgerline_feed PUBLIC ledgerline PRIVATE simdjson)
    target_compile_features(ledgerline_feed PUBLIC cxx_std_20)
    # simdjson's headers trip -Wsign-conversion when included from our TU.
    set_source_files_properties(src/feed_parse.cpp PROPERTIES
        COMPILE_OPTIONS "-Wno-sign-conversion;-Wno-conversion;-Wno-old-style-cast;-Wno-format-nonliteral")

    add_library(ledgerline_feed_live STATIC
        src/coinbase_session.cpp
    )
    find_package(Threads REQUIRED)
    target_link_libraries(ledgerline_feed_live PUBLIC ledgerline_feed PRIVATE ixwebsocket Threads::Threads)
endif()

# Tests
if(LEDGERLINE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Benchmarks
if(LEDGERLINE_BUILD_BENCH)
    add_subdirectory(bench)
endif()

# Tools
if(LEDGERLINE_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

# Fuzz targets
if(LEDGERLINE_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()

option(LEDGERLINE_BUILD_ADAPTER "Build the flash1 matching-engine-benchmark adapter" ON)
if(LEDGERLINE_BUILD_ADAPTER)
    add_library(ledgerline_flash1 SHARED adapters/flash1/ledgerline_adapter.cpp)
    target_include_directories(ledgerline_flash1 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/adapters/flash1)
    target_link_libraries(ledgerline_flash1 PRIVATE ledgerline)
    set_target_properties(ledgerline_flash1 PROPERTIES OUTPUT_NAME ledgerline_flash1)
endif()
