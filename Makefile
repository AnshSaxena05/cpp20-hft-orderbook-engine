CXX        := g++
COMMON     := -std=c++20 -march=native -Wall -Wextra -Wpedantic -Iinclude -pthread
TEST_FLAGS := $(COMMON) -O2
BENCH_FLAGS := $(COMMON) -O3 -DNDEBUG

all: test bench

test: tests/test_order_book.cpp include/hft/*.hpp
	$(CXX) $(TEST_FLAGS) tests/test_order_book.cpp -o build_test
	./build_test

bench: src/main_bench.cpp include/hft/*.hpp
	$(CXX) $(BENCH_FLAGS) src/main_bench.cpp -o build_bench
	./build_bench

clean:
	rm -f build_test build_bench

.PHONY: all test bench clean
