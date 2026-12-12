cmake_minimum_required(VERSION 3.16)
project(cpp20_hft_orderbook_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hft_orderbook INTERFACE)
target_include_directories(hft_orderbook INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(hft_bench src/main_bench.cpp)
target_link_libraries(hft_bench PRIVATE hft_orderbook pthread)
target_compile_options(hft_bench PRIVATE -O3 -march=native -DNDEBUG -Wall -Wextra -Wpedantic)

add_executable(hft_tests tests/test_order_book.cpp)
target_link_libraries(hft_tests PRIVATE hft_orderbook pthread)
target_compile_options(hft_tests PRIVATE -O2 -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME OrderBookUnitTests COMMAND hft_tests)
