#include "hft/itch_protocol.hpp"
#include "hft/matching_engine.hpp"
#include "hft/order_book.hpp"
#include "hft/os_tuning.hpp"
#include "hft/udp_feed.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

using namespace hft;

static inline uint64_t now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

static void print_percentiles(const char* label, std::vector<uint64_t>& samples_ns) {
    if (samples_ns.empty()) return;
    std::sort(samples_ns.begin(), samples_ns.end());
    auto pct = [&](double p) -> uint64_t {
        size_t idx = static_cast<size_t>(p * static_cast<double>(samples_ns.size() - 1));
        return samples_ns[idx];
    };
    std::cout << "  " << label << " p50    : " << pct(0.50) << " ns\n";
    std::cout << "  " << label << " p90    : " << pct(0.90) << " ns\n";
    std::cout << "  " << label << " p99    : " << pct(0.99) << " ns\n";
    std::cout << "  " << label << " p99.9  : " << pct(0.999) << " ns\n";
    std::cout << "  " << label << " p99.99 : " << pct(0.9999) << " ns\n";
}

int main() {
    constexpr size_t kNumOrders    = 1'000'000;
    constexpr size_t kUdpPackets   = 100'000;
    constexpr Price  kMinPrice     = 9000;   // $90.00
    constexpr Price  kMaxPrice     = 11000;  // $110.00
    constexpr Price  kMidPrice     = 10000;  // $100.00

    const bool mem_locked = os::lock_memory_pages();
    const bool pinned_main = os::pin_thread_to_core(0);
    const double tsc_ghz = os::calibrate_tsc_ghz();

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "=== C++20 OS & Networking Low-Latency HFT Tick-to-Trade Benchmark ===\n";
    std::cout << "  TSC Calibration : " << tsc_ghz << " GHz (RDTSCP)\n";
    std::cout << "  Core 0 Pinning  : " << (pinned_main ? "ENABLED" : "skipped") << "\n";
    std::cout << "  mlockall() RAM  : " << (mem_locked ? "LOCKED" : "unprivileged (prefaulted)") << "\n";

    std::mt19937_64 rng(42);
    std::normal_distribution<double> price_dist(0.0, 12.0);
    std::uniform_int_distribution<Quantity> qty_dist(1, 100);
    std::uniform_int_distribution<int> action_dist(0, 99);

    std::vector<OrderRequest> events;
    events.reserve(kNumOrders);
    std::vector<OrderId> live_ids;
    live_ids.reserve(kNumOrders / 2);

    OrderId next_id = 1;
    for (size_t i = 0; i < kNumOrders; ++i) {
        int roll = action_dist(rng);
        OrderRequest req{};
        if (roll < 25 && !live_ids.empty()) {
            size_t pick = rng() % live_ids.size();
            req.action = ActionType::CancelOrder;
            req.id     = live_ids[pick];
            live_ids[pick] = live_ids.back();
            live_ids.pop_back();
        } else if (roll < 30 && !live_ids.empty()) {
            size_t pick = rng() % live_ids.size();
            req.action = ActionType::ModifyOrder;
            req.id     = live_ids[pick];
            req.price  = std::clamp(kMidPrice + static_cast<Price>(price_dist(rng)), kMinPrice, kMaxPrice);
            req.qty    = qty_dist(rng);
        } else {
            req.action = ActionType::NewOrder;
            req.id     = next_id++;
            req.side   = (rng() & 1) ? Side::Buy : Side::Sell;
            req.price  = std::clamp(kMidPrice + static_cast<Price>(price_dist(rng)), kMinPrice, kMaxPrice);
            req.qty    = qty_dist(rng);
            if (roll >= 90) {
                req.type = (roll >= 95) ? OrderType::Market : OrderType::IOC;
            } else {
                req.type = OrderType::Limit;
                live_ids.push_back(req.id);
            }
        }
        events.push_back(req);
    }

    // -------------------------------------------------------------------------
    // [1] Single-Threaded Core Matching Engine (RDTSCP cycle-accurate timing)
    // -------------------------------------------------------------------------
    OrderBook book(kMinPrice, kMaxPrice, kNumOrders + 10);
    std::vector<uint64_t> core_lat_ns;
    core_lat_ns.reserve(kNumOrders);
    auto noop_trade = [](const Trade&) noexcept {};

    const uint64_t t_start = now_ns();
    for (size_t i = 0; i < kNumOrders; ++i) {
        const auto& e = events[i];
        const uint64_t c0 = os::rdtscp_cycles();
        switch (e.action) {
            case ActionType::NewOrder:
                book.add_order(e.id, e.side, e.type, e.price, e.qty, c0, noop_trade);
                break;
            case ActionType::CancelOrder:
                book.cancel_order(e.id);
                break;
            case ActionType::ModifyOrder:
                book.modify_order(e.id, e.price, e.qty, c0, noop_trade);
                break;
        }
        const uint64_t c1 = os::rdtscp_cycles();
        core_lat_ns.push_back(static_cast<uint64_t>(static_cast<double>(c1 - c0) / tsc_ghz));
    }
    const uint64_t t_end = now_ns();
    const double core_sec = static_cast<double>(t_end - t_start) / 1e9;

    std::cout << "\n[1] Core Zero-Allocation Matching Engine (1,000,000 events, RDTSCP):\n";
    std::cout << "  Elapsed Time  : " << (core_sec * 1000.0) << " ms\n";
    std::cout << "  Throughput    : " << (static_cast<double>(kNumOrders) / core_sec / 1e6) << " M ops/sec\n";
    std::cout << "  Total Trades  : " << book.total_trades() << " (Volume: " << book.total_volume() << ")\n";
    print_percentiles("Core", core_lat_ns);

    // -------------------------------------------------------------------------
    // [2] Pinned 2-Core Lock-Free SPSC Gateway -> Matching Engine (1M events)
    // -------------------------------------------------------------------------
    MatchingEngine<65536> engine(kMinPrice, kMaxPrice, kNumOrders + 10);
    engine.start();
    const uint64_t p_start = now_ns();
    for (size_t i = 0; i < kNumOrders; ++i) {
        engine.submit_blocking(events[i]);
    }
    while (engine.processed_count() < kNumOrders) {
        os::cpu_relax();
    }
    const uint64_t p_end = now_ns();
    engine.stop();
    const double pipe_sec = static_cast<double>(p_end - p_start) / 1e9;

    std::cout << "\n[2] 2-Thread Lock-Free SPSC Gateway -> Matching Engine (1,000,000 events):\n";
    std::cout << "  Elapsed Time  : " << (pipe_sec * 1000.0) << " ms\n";
    std::cout << "  Throughput    : " << (static_cast<double>(kNumOrders) / pipe_sec / 1e6) << " M ops/sec\n";
    std::cout << "  Total Trades  : " << engine.book().total_trades() << "\n";

    // -------------------------------------------------------------------------
    // [3] End-to-End Linux UDP (sendmmsg/recvmmsg + SO_BUSY_POLL) Binary ITCH
    //     Wire Feed -> Zero-Copy Decoder -> OrderBook Tick-to-Trade Pipeline
    // -------------------------------------------------------------------------
    net::UdpFeedSocket rx, tx;
    if (!rx.bind_receiver("127.0.0.1", 0) || !tx.connect_sender("127.0.0.1", rx.bound_port())) {
        std::cerr << "Failed to initialize Linux UDP sockets\n";
        return 1;
    }

    OrderBook wire_book(kMinPrice, kMaxPrice, kUdpPackets + 10);
    std::vector<uint64_t> wire_lat_ns;
    wire_lat_ns.reserve(kUdpPackets);
    std::atomic<bool> rx_ready{false};
    std::atomic<bool> tx_done{false};
    uint64_t seq_gaps = 0;
    size_t   packets_received = 0;

    std::thread feed_handler([&]() {
        os::pin_thread_to_core(1);
        proto::WireOrderPacket batch[32];
        uint64_t expected_seq = 1;
        rx_ready.store(true, std::memory_order_release);

        while (!tx_done.load(std::memory_order_acquire) || packets_received < kUdpPackets) {
            int n = rx.recv_batch(batch, 32);
            if (n == 0) {
                if (tx_done.load(std::memory_order_acquire)) break;
                os::cpu_relax();
                continue;
            }
            for (int j = 0; j < n; ++j) {
                uint64_t seq = 0;
                OrderRequest req{};
                if (proto::decode_packet(reinterpret_cast<const uint8_t*>(&batch[j]),
                                         sizeof(proto::WireOrderPacket), seq, req)) {
                    if (seq > expected_seq) {
                        seq_gaps += (seq - expected_seq);
                    }
                    expected_seq = seq + 1;

                    switch (req.action) {
                        case ActionType::NewOrder:
                            wire_book.add_order(req.id, req.side, req.type, req.price, req.qty, req.ingress_ts, noop_trade);
                            break;
                        case ActionType::CancelOrder:
                            wire_book.cancel_order(req.id);
                            break;
                        case ActionType::ModifyOrder:
                            wire_book.modify_order(req.id, req.price, req.qty, req.ingress_ts, noop_trade);
                            break;
                    }
                    const uint64_t done_tsc = os::rdtscp_cycles();
                    if (done_tsc > req.ingress_ts) {
                        wire_lat_ns.push_back(static_cast<uint64_t>(
                            static_cast<double>(done_tsc - req.ingress_ts) / tsc_ghz));
                    }
                    ++packets_received;
                }
            }
        }
    });

    while (!rx_ready.load(std::memory_order_acquire)) {
        os::cpu_relax();
    }

    const uint64_t u_start = now_ns();
    constexpr size_t kTxBatch = 16;
    proto::WireOrderPacket tx_buf[kTxBatch];
    for (size_t i = 0; i < kUdpPackets; i += kTxBatch) {
        const size_t cnt = std::min(kTxBatch, kUdpPackets - i);
        const uint64_t send_tsc = os::rdtscp_cycles();
        for (size_t k = 0; k < cnt; ++k) {
            tx_buf[k] = proto::encode_packet(i + k + 1, events[i + k], send_tsc);
        }
        int sent = 0;
        while (sent < static_cast<int>(cnt)) {
            int s = tx.send_batch(&tx_buf[sent], cnt - static_cast<size_t>(sent));
            if (s > 0) sent += s;
            else os::cpu_relax();
        }
    }
    // Brief drain window for final loopback packets
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    tx_done.store(true, std::memory_order_release);
    feed_handler.join();
    const uint64_t u_end = now_ns();
    const double udp_sec = static_cast<double>(u_end - u_start - 5'000'000ULL) / 1e9;

    std::cout << "\n[3] Linux UDP (sendmmsg/recvmmsg + SO_BUSY_POLL) -> ITCH Decoder -> OrderBook ("
              << packets_received << "/" << kUdpPackets << " pkts):\n";
    std::cout << "  UDP Throughput: " << (static_cast<double>(packets_received) / udp_sec / 1e3) << " K pkts/sec\n";
    std::cout << "  Seq Gaps      : " << seq_gaps << "\n";
    std::cout << "  Wire Trades   : " << wire_book.total_trades() << "\n";
    print_percentiles("Wire", wire_lat_ns);

    return 0;
}
