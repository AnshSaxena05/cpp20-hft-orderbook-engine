#include "hft/itch_protocol.hpp"
#include "hft/matching_engine.hpp"
#include "hft/order_book.hpp"
#include "hft/os_tuning.hpp"
#include "hft/spsc_queue.hpp"
#include "hft/udp_feed.hpp"

#include <cassert>
#include <iostream>
#include <thread>
#include <vector>

using namespace hft;

static void test_price_time_priority_and_partial_fills() {
    OrderBook book(9000, 11000, 1000);
    std::vector<Trade> trades;
    auto cb = [&](const Trade& t) { trades.push_back(t); };

    book.add_order(1, Side::Sell, OrderType::Limit, 10005, 10, 1, cb);
    book.add_order(2, Side::Sell, OrderType::Limit, 10005, 20, 2, cb);
    book.add_order(3, Side::Sell, OrderType::Limit, 10006, 15, 3, cb);

    assert(book.best_ask() == 10005);
    assert(book.best_ask_qty() == 30);

    uint32_t fills = book.add_order(4, Side::Buy, OrderType::Limit, 10006, 35, 4, cb);
    assert(fills == 3);
    assert(trades.size() == 3);
    assert(trades[0].maker_id == 1 && trades[0].qty == 10 && trades[0].price == 10005);
    assert(trades[1].maker_id == 2 && trades[1].qty == 20 && trades[1].price == 10005);
    assert(trades[2].maker_id == 3 && trades[2].qty == 5  && trades[2].price == 10006);

    assert(book.best_ask() == 10006);
    assert(book.best_ask_qty() == 10);
    assert(book.active_orders() == 1);
    std::cout << "[PASS] test_price_time_priority_and_partial_fills\n";
}

static void test_ioc_fok_market_and_cancel() {
    OrderBook book(9000, 11000, 1000);
    std::vector<Trade> trades;
    auto cb = [&](const Trade& t) { trades.push_back(t); };

    book.add_order(1, Side::Sell, OrderType::Limit, 10010, 10, 1, cb);
    book.add_order(2, Side::Sell, OrderType::Limit, 10012, 10, 2, cb);

    uint32_t fills = book.add_order(3, Side::Buy, OrderType::FOK, 10012, 25, 3, cb);
    assert(fills == 0);
    assert(book.best_ask_qty() == 10);

    fills = book.add_order(4, Side::Buy, OrderType::FOK, 10012, 20, 4, cb);
    assert(fills == 2);
    assert(book.best_ask() == 0);

    book.add_order(5, Side::Sell, OrderType::Limit, 10000, 10, 5, cb);
    fills = book.add_order(6, Side::Buy, OrderType::IOC, 10000, 25, 6, cb);
    assert(fills == 1);
    assert(book.best_bid() == 0);

    book.add_order(7, Side::Buy, OrderType::Limit, 9990, 50, 7, cb);
    assert(book.modify_order(7, 9990, 30, 8, cb));
    assert(book.best_bid_qty() == 30);
    assert(book.cancel_order(7));
    assert(book.active_orders() == 0);
    std::cout << "[PASS] test_ioc_fok_market_and_cancel\n";
}

static void test_itch_binary_wire_and_udp_batch_feed() {
    // 1. Verify packed 40-byte ITCH wire encode/decode round-trip
    OrderRequest orig{};
    orig.action = ActionType::NewOrder;
    orig.id     = 987654321ULL;
    orig.price  = 10042;
    orig.qty    = 250;
    orig.side   = Side::Buy;
    orig.type   = OrderType::IOC;

    const uint64_t tsc = os::rdtscp_cycles();
    const auto wire = proto::encode_packet(42, orig, tsc);

    uint64_t decoded_seq = 0;
    OrderRequest decoded{};
    assert(proto::decode_packet(reinterpret_cast<const uint8_t*>(&wire), sizeof(wire),
                                decoded_seq, decoded));
    assert(decoded_seq == 42);
    assert(decoded.id == orig.id);
    assert(decoded.price == orig.price);
    assert(decoded.qty == orig.qty);
    assert(decoded.side == orig.side);
    assert(decoded.type == orig.type);
    assert(decoded.ingress_ts == tsc);

    // 2. Verify real Linux UDP sendmmsg / recvmmsg loopback transport
    net::UdpFeedSocket rx;
    assert(rx.bind_receiver("127.0.0.1", 0));
    net::UdpFeedSocket tx;
    assert(tx.connect_sender("127.0.0.1", rx.bound_port()));

    constexpr size_t kBatch = 16;
    std::vector<proto::WireOrderPacket> send_buf(kBatch);
    for (size_t i = 0; i < kBatch; ++i) {
        OrderRequest r = orig;
        r.id = 100 + i;
        send_buf[i] = proto::encode_packet(i + 1, r, os::rdtscp_cycles());
    }
    int sent = tx.send_batch(send_buf.data(), kBatch);
    assert(sent == static_cast<int>(kBatch));

    std::vector<proto::WireOrderPacket> recv_buf(kBatch);
    size_t total_recvd = 0;
    uint64_t expected_seq = 1;
    for (int tries = 0; tries < 1000 && total_recvd < kBatch; ++tries) {
        int n = rx.recv_batch(recv_buf.data(), kBatch - total_recvd);
        for (int j = 0; j < n; ++j) {
            uint64_t seq = 0;
            OrderRequest r{};
            assert(proto::decode_packet(reinterpret_cast<const uint8_t*>(&recv_buf[j]),
                                        sizeof(proto::WireOrderPacket), seq, r));
            assert(seq == expected_seq++);
            ++total_recvd;
        }
    }
    assert(total_recvd == kBatch);
    std::cout << "[PASS] test_itch_binary_wire_and_udp_batch_feed (UDP port="
              << rx.bound_port() << ", packets=" << total_recvd << ")\n";
}

static void test_spsc_and_matching_engine_concurrency() {
    constexpr uint64_t kCount = 200000;
    SPSCQueue<uint64_t, 4096> q;

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= kCount; ++i) {
            while (!q.try_push(i)) { os::cpu_relax(); }
        }
    });

    uint64_t sum = 0;
    std::thread consumer([&]() {
        uint64_t v = 0;
        for (uint64_t i = 1; i <= kCount; ++i) {
            while (!q.try_pop(v)) { os::cpu_relax(); }
            assert(v == i);
            sum += v;
        }
    });

    producer.join();
    consumer.join();
    assert(sum == (kCount * (kCount + 1)) / 2);

    MatchingEngine<16384> engine(9500, 10500, 100000);
    engine.start();
    for (OrderId id = 1; id <= 50000; ++id) {
        OrderRequest req{};
        req.action = ActionType::NewOrder;
        req.id     = id;
        req.side   = (id & 1) ? Side::Buy : Side::Sell;
        req.type   = OrderType::Limit;
        req.price  = 10000 + static_cast<Price>((id % 21) - 10);
        req.qty    = 10;
        req.ingress_ts = id;
        engine.submit_blocking(req);
    }
    while (engine.processed_count() < 50000) {
        os::cpu_relax();
    }
    engine.stop();
    assert(engine.processed_count() == 50000);
    assert(engine.book().total_trades() > 0);
    std::cout << "[PASS] test_spsc_and_matching_engine_concurrency (trades="
              << engine.book().total_trades() << ")\n";
}

int main() {
    test_price_time_priority_and_partial_fills();
    test_ioc_fok_market_and_cancel();
    test_itch_binary_wire_and_udp_batch_feed();
    test_spsc_and_matching_engine_concurrency();
    std::cout << "All HFT OS/Networking/OrderBook unit tests passed!\n";
    return 0;
}
