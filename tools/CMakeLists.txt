add_executable(ledgerline-replay replay_main.cpp)
target_link_libraries(ledgerline-replay PRIVATE ledgerline_core)

add_executable(ledgerline-open-loop open_loop.cpp)
target_link_libraries(ledgerline-open-loop PRIVATE ledgerline)

add_executable(ledgerline-feed feed_main.cpp)
target_link_libraries(ledgerline-feed PRIVATE ledgerline_feed_live)

add_executable(ledgerline-backtest backtest_main.cpp)
target_link_libraries(ledgerline-backtest PRIVATE ledgerline_feed)

add_executable(ledgerline-gateway gateway_main.cpp)
target_link_libraries(ledgerline-gateway PRIVATE ledgerline_gateway)
set_source_files_properties(gateway_main.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-sign-conversion;-Wno-conversion;-Wno-old-style-cast")

add_executable(ledgerline-load gateway_load.cpp)
target_link_libraries(ledgerline-load PRIVATE ledgerline_gateway)
set_source_files_properties(gateway_load.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-sign-conversion;-Wno-conversion;-Wno-old-style-cast;-Wno-shadow")
