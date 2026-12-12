#pragma once

#include "order_book.hpp"
#include "spsc_queue.hpp"
#include "types.hpp"

#include <atomic>
#include <cstdint>
#include <thread>

namespace hft {

// Decoupled Gateway -> Matching Engine pipeline over a lock-free SPSC ring buffer.
template <size_t QueueCapacity = 65536>
class MatchingEngine {
public:
    MatchingEngine(Price min_price, Price max_price, size_t max_orders)
        : book_(min_price, max_price, max_orders) {}

    ~MatchingEngine() { stop(); }

    void start() {
        running_.store(true, std::memory_order_release);
        worker_ = std::thread([this]() { run_loop(); });
    }

    void stop() {
        if (running_.exchange(false, std::memory_order_acq_rel)) {
            if (worker_.joinable()) {
                worker_.join();
            }
        }
    }

    [[nodiscard]] bool submit(const OrderRequest& req) noexcept {
        return ingress_queue_.try_push(req);
    }

    void submit_blocking(const OrderRequest& req) noexcept {
        while (!ingress_queue_.try_push(req)) {
            // Spin-wait (busy-poll for minimum tail latency)
        }
    }

    [[nodiscard]] uint64_t processed_count() const noexcept {
        return processed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] const OrderBook& book() const noexcept { return book_; }

private:
    void run_loop() noexcept {
        OrderRequest req;
        auto noop_trade = [](const Trade&) noexcept {};

        while (running_.load(std::memory_order_acquire) || !ingress_queue_.empty()) {
            if (ingress_queue_.try_pop(req)) {
                switch (req.action) {
                    case ActionType::NewOrder:
                        book_.add_order(req.id, req.side, req.type, req.price,
                                        req.qty, req.ingress_ts, noop_trade);
                        break;
                    case ActionType::CancelOrder:
                        book_.cancel_order(req.id);
                        break;
                    case ActionType::ModifyOrder:
                        book_.modify_order(req.id, req.price, req.qty,
                                           req.ingress_ts, noop_trade);
                        break;
                }
                processed_.fetch_add(1, std::memory_order_release);
            }
        }
    }

    OrderBook                                book_;
    SPSCQueue<OrderRequest, QueueCapacity>   ingress_queue_;
    std::atomic<bool>                        running_{false};
    std::atomic<uint64_t>                    processed_{0};
    std::thread                              worker_;
};

} // namespace hft
