add_executable(ledgerline_tests
    test_core.cpp
    test_fuzz.cpp
    test_adapter.cpp
    test_latency.cpp
    ${CMAKE_SOURCE_DIR}/adapters/flash1/ledgerline_adapter.cpp
)
target_include_directories(ledgerline_tests PRIVATE ${CMAKE_SOURCE_DIR}/adapters/flash1)
target_link_libraries(ledgerline_tests PRIVATE ledgerline_core GTest::gtest_main)
target_compile_definitions(ledgerline_tests PRIVATE LEDGERLINE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME ledgerline_tests COMMAND ledgerline_tests)

add_executable(ledgerline_alloc_test test_allocations.cpp)
target_link_libraries(ledgerline_alloc_test PRIVATE ledgerline GTest::gtest_main)
add_test(NAME ledgerline_alloc_test COMMAND ledgerline_alloc_test)
