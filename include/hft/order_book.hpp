#pragma once

#include "object_pool.hpp"
#include "types.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace hft {

// Intrusive FIFO price level (doubly-linked list of resting orders).
struct PriceLevel {
    Order*   head{nullptr};
    Order*   tail{nullptr};
    Quantity total_qty{0};
    uint32_t count{0};

    void push_back(Order* order) noexcept {
        order->prev = tail;
        order->next = nullptr;
        if (tail) {
            tail->next = order;
        } else {
            head = order;
        }
        tail = order;
        total_qty += order->remaining();
        ++count;
    }

    void remove(Order* order) noexcept {
        if (order->prev) {
            order->prev->next = order->next;
        } else {
            head = order->next;
        }
        if (order->next) {
            order->next->prev = order->prev;
        } else {
            tail = order->prev;
        }
        order->prev = nullptr;
        order->next = nullptr;
        total_qty -= order->remaining();
        --count;
    }

    [[nodiscard]] bool empty() const noexcept { return count == 0; }
};

// Zero-allocation C++20 Price-Time Priority Limit Order Book.
// - Flat contiguous price ladder for O(1) level indexing & L1-cache locality.
// - Pre-allocated ObjectPool<Order> for zero malloc/free on the hot path.
// - Direct-indexed flat order lookup table for O(1) cancel/modify.
class OrderBook {
public:
    static constexpr int64_t kNoLevel = -1;

    OrderBook(Price min_price, Price max_price, size_t max_orders)
        : min_price_(min_price),
          max_price_(max_price),
          num_levels_(static_cast<size_t>(max_price - min_price + 1)),
          bids_(num_levels_),
          asks_(num_levels_),
          pool_(max_orders),
          order_index_(max_orders + 1, nullptr),
          best_bid_idx_(kNoLevel),
          best_ask_idx_(static_cast<int64_t>(num_levels_)) {}

    // Submit a new order (Limit/GTC, IOC, FOK, or Market).
    // Executes matching trades and invokes trade_cb(const Trade&) for each fill.
    template <typename TradeCallback>
    uint32_t add_order(OrderId id, Side side, OrderType type, Price price,
                       Quantity qty, Timestamp ts, TradeCallback&& trade_cb) noexcept {
        if (qty == 0 || id == 0 || id >= order_index_.size()) [[unlikely]] {
            return 0;
        }
        if (type != OrderType::Market && (price < min_price_ || price > max_price_)) [[unlikely]] {
            return 0;
        }
        if (order_index_[id] != nullptr) [[unlikely]] {
            return 0; // Duplicate order ID
        }

        // FOK pre-check: ensure entire quantity can be filled immediately
        if (type == OrderType::FOK) {
            if (!can_fill_completely(side, price, qty)) {
                return 0;
            }
        }

        Quantity remaining = qty;
        uint32_t fills = 0;

        if (side == Side::Buy) {
            const int64_t limit_idx = (type == OrderType::Market)
                                          ? static_cast<int64_t>(num_levels_ - 1)
                                          : price_to_idx(price);

            while (remaining > 0 && best_ask_idx_ < static_cast<int64_t>(num_levels_) &&
                   best_ask_idx_ <= limit_idx) {
                PriceLevel& level = asks_[static_cast<size_t>(best_ask_idx_)];
                Order* resting = level.head;

                while (resting && remaining > 0) {
                    Order* next_resting = resting->next;
                    const Quantity match_qty = std::min(remaining, resting->remaining());

                    resting->filled += match_qty;
                    level.total_qty -= match_qty;
                    remaining -= match_qty;

                    trade_cb(Trade{
                        resting->id, id, resting->price, match_qty, ts, Side::Buy
                    });
                    ++fills;
                    ++total_trades_;
                    total_volume_ += match_qty;

                    if (resting->remaining() == 0) {
                        unlink_and_release(level, resting);
                    }
                    resting = next_resting;
                }

                if (level.empty()) {
                    advance_best_ask();
                }
            }
        } else {
            const int64_t limit_idx = (type == OrderType::Market) ? 0 : price_to_idx(price);

            while (remaining > 0 && best_bid_idx_ >= 0 && best_bid_idx_ >= limit_idx) {
                PriceLevel& level = bids_[static_cast<size_t>(best_bid_idx_)];
                Order* resting = level.head;

                while (resting && remaining > 0) {
                    Order* next_resting = resting->next;
                    const Quantity match_qty = std::min(remaining, resting->remaining());

                    resting->filled += match_qty;
                    level.total_qty -= match_qty;
                    remaining -= match_qty;

                    trade_cb(Trade{
                        resting->id, id, resting->price, match_qty, ts, Side::Sell
                    });
                    ++fills;
                    ++total_trades_;
                    total_volume_ += match_qty;

                    if (resting->remaining() == 0) {
                        unlink_and_release(level, resting);
                    }
                    resting = next_resting;
                }

                if (level.empty()) {
                    advance_best_bid();
                }
            }
        }

        // Rest remaining quantity on book only for GTC Limit orders
        if (remaining > 0 && type == OrderType::Limit) {
            Order* order = pool_.acquire();
            if (!order) [[unlikely]] {
                return fills;
            }
            order->id        = id;
            order->price     = price;
            order->qty       = qty;
            order->filled    = qty - remaining;
            order->timestamp = ts;
            order->side      = side;
            order->type      = type;
            order->active    = true;
            order->prev      = nullptr;
            order->next      = nullptr;

            const int64_t idx = price_to_idx(price);
            if (side == Side::Buy) {
                bids_[static_cast<size_t>(idx)].push_back(order);
                if (idx > best_bid_idx_) {
                    best_bid_idx_ = idx;
                }
            } else {
                asks_[static_cast<size_t>(idx)].push_back(order);
                if (idx < best_ask_idx_) {
                    best_ask_idx_ = idx;
                }
            }
            order_index_[id] = order;
        }

        return fills;
    }

    // O(1) order cancellation.
    bool cancel_order(OrderId id) noexcept {
        if (id == 0 || id >= order_index_.size()) [[unlikely]] {
            return false;
        }
        Order* order = order_index_[id];
        if (!order || !order->active) [[unlikely]] {
            return false;
        }

        const int64_t idx = price_to_idx(order->price);
        if (order->side == Side::Buy) {
            PriceLevel& level = bids_[static_cast<size_t>(idx)];
            level.remove(order);
            if (level.empty() && idx == best_bid_idx_) {
                advance_best_bid();
            }
        } else {
            PriceLevel& level = asks_[static_cast<size_t>(idx)];
            level.remove(order);
            if (level.empty() && idx == best_ask_idx_) {
                advance_best_ask();
            }
        }

        order->active = false;
        order_index_[id] = nullptr;
        pool_.release(order);
        return true;
    }

    // Modify existing resting order:
    // - Decreasing qty at the same price preserves FIFO time priority.
    // - Increasing qty or changing price cancels and re-submits as a new aggressive/resting order.
    template <typename TradeCallback>
    bool modify_order(OrderId id, Price new_price, Quantity new_qty,
                      Timestamp ts, TradeCallback&& trade_cb) noexcept {
        if (id == 0 || id >= order_index_.size() || new_qty == 0) [[unlikely]] {
            return false;
        }
        Order* order = order_index_[id];
        if (!order || !order->active) [[unlikely]] {
            return false;
        }
        if (new_price < min_price_ || new_price > max_price_) [[unlikely]] {
            return false;
        }

        const Quantity cur_rem = order->remaining();
        if (new_price == order->price && new_qty <= cur_rem) {
            const Quantity delta = cur_rem - new_qty;
            order->qty -= delta;
            const int64_t idx = price_to_idx(order->price);
            if (order->side == Side::Buy) {
                bids_[static_cast<size_t>(idx)].total_qty -= delta;
            } else {
                asks_[static_cast<size_t>(idx)].total_qty -= delta;
            }
            return true;
        }

        const Side side = order->side;
        cancel_order(id);
        add_order(id, side, OrderType::Limit, new_price, new_qty, ts,
                  std::forward<TradeCallback>(trade_cb));
        return true;
    }

    [[nodiscard]] Price best_bid() const noexcept {
        return (best_bid_idx_ >= 0) ? idx_to_price(best_bid_idx_) : 0;
    }

    [[nodiscard]] Price best_ask() const noexcept {
        return (best_ask_idx_ < static_cast<int64_t>(num_levels_))
                   ? idx_to_price(best_ask_idx_)
                   : 0;
    }

    [[nodiscard]] Price spread() const noexcept {
        if (best_bid_idx_ < 0 || best_ask_idx_ >= static_cast<int64_t>(num_levels_)) {
            return -1;
        }
        return best_ask() - best_bid();
    }

    [[nodiscard]] Quantity best_bid_qty() const noexcept {
        return (best_bid_idx_ >= 0) ? bids_[static_cast<size_t>(best_bid_idx_)].total_qty : 0;
    }

    [[nodiscard]] Quantity best_ask_qty() const noexcept {
        return (best_ask_idx_ < static_cast<int64_t>(num_levels_))
                   ? asks_[static_cast<size_t>(best_ask_idx_)].total_qty
                   : 0;
    }

    [[nodiscard]] std::vector<PriceLevelSummary> l2_bids(size_t depth) const {
        std::vector<PriceLevelSummary> out;
        out.reserve(depth);
        for (int64_t i = best_bid_idx_; i >= 0 && out.size() < depth; --i) {
            const auto& lvl = bids_[static_cast<size_t>(i)];
            if (!lvl.empty()) {
                out.push_back(PriceLevelSummary{idx_to_price(i), lvl.total_qty, lvl.count});
            }
        }
        return out;
    }

    [[nodiscard]] std::vector<PriceLevelSummary> l2_asks(size_t depth) const {
        std::vector<PriceLevelSummary> out;
        out.reserve(depth);
        for (int64_t i = best_ask_idx_;
             i < static_cast<int64_t>(num_levels_) && out.size() < depth; ++i) {
            const auto& lvl = asks_[static_cast<size_t>(i)];
            if (!lvl.empty()) {
                out.push_back(PriceLevelSummary{idx_to_price(i), lvl.total_qty, lvl.count});
            }
        }
        return out;
    }

    [[nodiscard]] size_t active_orders() const noexcept { return pool_.in_use(); }
    [[nodiscard]] uint64_t total_trades() const noexcept { return total_trades_; }
    [[nodiscard]] uint64_t total_volume() const noexcept { return total_volume_; }

private:
    [[nodiscard]] int64_t price_to_idx(Price p) const noexcept {
        return p - min_price_;
    }

    [[nodiscard]] Price idx_to_price(int64_t idx) const noexcept {
        return min_price_ + idx;
    }

    void unlink_and_release(PriceLevel& level, Order* order) noexcept {
        if (order->prev) {
            order->prev->next = order->next;
        } else {
            level.head = order->next;
        }
        if (order->next) {
            order->next->prev = order->prev;
        } else {
            level.tail = order->prev;
        }
        order->prev = nullptr;
        order->next = nullptr;
        --level.count;

        order->active = false;
        order_index_[order->id] = nullptr;
        pool_.release(order);
    }

    void advance_best_bid() noexcept {
        while (best_bid_idx_ >= 0 && bids_[static_cast<size_t>(best_bid_idx_)].empty()) {
            --best_bid_idx_;
        }
    }

    void advance_best_ask() noexcept {
        while (best_ask_idx_ < static_cast<int64_t>(num_levels_) &&
               asks_[static_cast<size_t>(best_ask_idx_)].empty()) {
            ++best_ask_idx_;
        }
    }

    [[nodiscard]] bool can_fill_completely(Side side, Price price, Quantity qty) const noexcept {
        Quantity avail = 0;
        if (side == Side::Buy) {
            const int64_t limit_idx = price_to_idx(price);
            for (int64_t i = best_ask_idx_;
                 i < static_cast<int64_t>(num_levels_) && i <= limit_idx; ++i) {
                avail += asks_[static_cast<size_t>(i)].total_qty;
                if (avail >= qty) return true;
            }
        } else {
            const int64_t limit_idx = price_to_idx(price);
            for (int64_t i = best_bid_idx_; i >= 0 && i >= limit_idx; --i) {
                avail += bids_[static_cast<size_t>(i)].total_qty;
                if (avail >= qty) return true;
            }
        }
        return false;
    }

    Price                   min_price_;
    Price                   max_price_;
    size_t                  num_levels_;
    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;
    ObjectPool<Order>       pool_;
    std::vector<Order*>     order_index_;
    int64_t                 best_bid_idx_;
    int64_t                 best_ask_idx_;
    uint64_t                total_trades_{0};
    uint64_t                total_volume_{0};
};

} // namespace hft
