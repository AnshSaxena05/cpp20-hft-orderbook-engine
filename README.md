# C++20 Low-Latency HFT Market Data Feed Handler & Limit Order Book Engine

A zero-allocation, OS- and network-tuned **C++20 High-Frequency Trading (HFT) Tick-to-Trade Engine** designed around the systems architecture used at quantitative trading firms (HRT, Jane Street, Optiver, Citadel Securities):

1. **Linux Networking Layer (`udp_feed.hpp`, `itch_protocol.hpp`)**: Packed 40-byte big-endian binary wire framing modeled after NASDAQ ITCH/OUCH, zero-copy `bswap` decoding, non-blocking Linux UDP sockets with **`sendmmsg()` / `recvmmsg()`** batched syscalls, **`SO_BUSY_POLL`** NAPI polling hints, `SO_RCVBUF`/`SO_SNDBUF` sizing, and monotonic **UDP sequence-number gap detection**.
2. **OS & Hardware Tuning (`os_tuning.hpp`)**: Core-isolated thread affinity (`pthread_setaffinity_np`), serializing **`RDTSCP`** hardware cycle counters with runtime GHz calibration, `RLIMIT_MEMLOCK`-guarded `mlockall()` + page pre-faulting, and `_mm_pause()` busy-spin relaxation.
3. **Lock-Free IPC (`spsc_queue.hpp`)**: 64-byte cache-line-padded Single-Producer Single-Consumer (SPSC) bounded ring buffer using acquire/release atomics and cached remote indices to eliminate false sharing across cores.
4. **Zero-Allocation Price-Time Priority LOB (`order_book.hpp`, `object_pool.hpp`)**: Contiguous flat price-tick ladder for L1-cache locality, pre-allocated `ObjectPool<Order>` (zero `malloc`/`new` on the hot path), O(1) direct-indexed cancel/modify, intrusive doubly-linked FIFO price queues, and full `GTC`, `IOC`, `FOK`, `Market`, `Modify`, and `L2 Depth` semantics.

## Architecture

```text
  [Exchange Sim / UDP TX]
            │  40B Packed Binary ITCH Wire Packets (sendmmsg)
            ▼
  [Linux Kernel UDP Socket (SO_BUSY_POLL + recvmmsg, Core 1)]
            │  Zero-Copy Big-Endian Decode + Seq-Gap Detection
            ▼
  [64B Cache-Line Padded Lock-Free SPSC Ring Buffer]
            │  Acquire / Release Atomics (Zero Mutexes)
            ▼
  [Zero-Allocation Flat-Ladder Limit Order Book (Core 0)]
            │  Pre-Allocated ObjectPool<Order> + Intrusive FIFO Lists
            ▼
  [Trade Execution Callbacks + RDTSCP Latency Histogram]
```

## Measured Benchmarks (Intel Xeon Platinum 8481C · GCC 12.2 · `-std=c++20 -O3 -march=native`)

All benchmarks were executed on a 2-vCPU Intel Xeon Platinum 8481C (`RDTSCP` calibrated at `2.20 GHz`, Core 0 & Core 1 pinned) across **1,000,000 synthetic ITCH-style order events** (60% Limit, 25% Cancel, 10% IOC/Market, 5% Modify; 579,907 matched trades):

| Pipeline Stage | Workload | Throughput | p50 Latency | p90 Latency | p99 Latency | p99.9 Latency |
| --- | --- | --- | --- | --- | --- | --- |
| **Core Zero-Alloc OrderBook** | 1,000,000 events (`RDTSCP`) | **9.30 M ops/sec** | **53 ns** | **115 ns** | **305 ns** | **497 ns** |
| **2-Core Lock-Free SPSC → Engine** | 1,000,000 events (pinned) | **10.42 M ops/sec** | — | — | — | — |
| **Linux UDP (`sendmmsg`/`recvmmsg`) → ITCH → Book** | 100,000 packets (loopback) | **713.45 K pkts/sec** | **13.0 µs** | **21.8 µs** | **161.5 µs** | **1.51 ms** |

> **Why kernel-bypass matters in production HFT:** Notice the ~245x jump in p50 latency from core matching (`53 ns`) to Linux kernel UDP loopback (`13.0 µs`) and the `846` detected sequence gaps under an unthrottled `713K pkts/sec` burst. This directly illustrates why production HFT stacks pair this exact zero-alloc matching core with **DPDK / Solarflare OpenOnload / ef_vi** kernel-bypass NIC rings and A/B multicast feed arbitration.

## Build, Test & Benchmark

```bash
# Run full unit test suite (Price-Time FIFO, Partial Fills, IOC/FOK, Cancel/Modify,
# 40B ITCH Binary Wire Codec, Real Linux UDP sendmmsg/recvmmsg, SPSC Concurrency)
make test

# Run 1M-order RDTSCP + SPSC + Linux UDP tick-to-trade benchmark
make bench
```

Or with CMake:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/hft_bench
```

## Project Layout

- `include/hft/types.hpp` — Cache-line aligned `Order` (`alignas(64)`), fixed-point `Price` ticks, `Trade`, `OrderRequest`
- `include/hft/os_tuning.hpp` — `RDTSCP` cycle timer + GHz calibration, `pthread_setaffinity_np`, `RLIMIT_MEMLOCK`-guarded `mlockall`, `_mm_pause()`
- `include/hft/itch_protocol.hpp` — 40-byte `#pragma pack(1)` ITCH/OUCH-style big-endian binary codec
- `include/hft/udp_feed.hpp` — Non-blocking Linux UDP `sendmmsg`/`recvmmsg` + `SO_BUSY_POLL` transport
- `include/hft/spsc_queue.hpp` — 64B-padded lock-free SPSC ring buffer with cached remote head/tail
- `include/hft/object_pool.hpp` — Pre-allocated contiguous zero-malloc `ObjectPool<T>`
- `include/hft/order_book.hpp` — Flat-ladder O(1) cancel/modify FIFO Limit Order Book
- `include/hft/matching_engine.hpp` — Decoupled Gateway-to-Engine SPSC matching loop
- `tests/test_order_book.cpp` — End-to-end unit & concurrency test suite
- `src/main_bench.cpp` — 3-stage nanosecond benchmark harness

## License

MIT — Ansh Saxena
