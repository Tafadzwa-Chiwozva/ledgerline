add_executable(ledgerline-replay replay_main.cpp)
target_link_libraries(ledgerline-replay PRIVATE ledgerline_core)

add_executable(ledgerline-open-loop open_loop.cpp)
target_link_libraries(ledgerline-open-loop PRIVATE ledgerline)
