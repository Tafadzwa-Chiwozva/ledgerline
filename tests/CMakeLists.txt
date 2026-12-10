add_executable(ledgerline_tests
    test_core.cpp
    test_fuzz.cpp
    test_adapter.cpp
    test_latency.cpp
    test_feed.cpp
    test_backtest.cpp
    test_gateway.cpp
    ${CMAKE_SOURCE_DIR}/adapters/flash1/ledgerline_adapter.cpp
)
target_include_directories(ledgerline_tests PRIVATE ${CMAKE_SOURCE_DIR}/adapters/flash1)
target_link_libraries(ledgerline_tests PRIVATE ledgerline_core ledgerline_feed ledgerline_gateway_core GTest::gtest_main Threads::Threads)
target_compile_definitions(ledgerline_tests PRIVATE LEDGERLINE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME ledgerline_tests COMMAND ledgerline_tests)

# Ubuntu's gRPC 1.51 is not ThreadSanitizer-clean (races inside libgrpc and
# abseil when a server starts). The engine tests above do not link it. The
# RPC test runs in every other CI job.
if(NOT LEDGERLINE_ENABLE_TSAN)
    add_executable(ledgerline_gateway_tests test_gateway_rpc.cpp)
    target_link_libraries(ledgerline_gateway_tests PRIVATE ledgerline_gateway GTest::gtest_main)
    set_source_files_properties(test_gateway_rpc.cpp PROPERTIES
        COMPILE_OPTIONS "-Wno-sign-conversion;-Wno-conversion;-Wno-old-style-cast;-Wno-shadow")
    add_test(NAME ledgerline_gateway_tests COMMAND ledgerline_gateway_tests)
endif()

# TSan's runtime defines operator new. This test replaces it, so the two
# cannot be linked. The allocation check runs in the other CI jobs.
if(NOT LEDGERLINE_ENABLE_TSAN)
    add_executable(ledgerline_alloc_test test_allocations.cpp)
    target_link_libraries(ledgerline_alloc_test PRIVATE ledgerline GTest::gtest_main)
    add_test(NAME ledgerline_alloc_test COMMAND ledgerline_alloc_test)
endif()
