#pragma once

#include <cstdint>
#include <cstddef>

namespace hft {

using OrderId   = uint64_t;
using Price     = int64_t;   // Fixed-point integer ticks (e.g., 1 tick = $0.01)
using Quantity  = uint32_t;
using Timestamp = uint64_t;  // Nanoseconds since epoch / monotonic clock

enum class Side : uint8_t {
    Buy  = 0,
    Sell = 1
};

enum class OrderType : uint8_t {
    Limit  = 0,  // Good-Till-Canceled (GTC)
    IOC    = 1,  // Immediate-or-Cancel
    FOK    = 2,  // Fill-or-Kill
    Market = 3   // Market order (sweeps book, cancels remainder)
};

enum class ActionType : uint8_t {
    NewOrder    = 0,
    CancelOrder = 1,
    ModifyOrder = 2
};

struct alignas(64) Order {
    OrderId   id{0};
    Price     price{0};
    Quantity  qty{0};
    Quantity  filled{0};
    Timestamp timestamp{0};
    Side      side{Side::Buy};
    OrderType type{OrderType::Limit};
    bool      active{false};

    // Intrusive doubly-linked list pointers for O(1) FIFO price-level operations
    Order* prev{nullptr};
    Order* next{nullptr};

    [[nodiscard]] Quantity remaining() const noexcept {
        return qty - filled;
    }
};

struct Trade {
    OrderId   maker_id{0};
    OrderId   taker_id{0};
    Price     price{0};
    Quantity  qty{0};
    Timestamp timestamp{0};
    Side      aggressor_side{Side::Buy};
};

struct OrderRequest {
    ActionType action{ActionType::NewOrder};
    OrderId    id{0};
    Price      price{0};
    Quantity   qty{0};
    Side       side{Side::Buy};
    OrderType  type{OrderType::Limit};
    Timestamp  ingress_ts{0};
};

struct PriceLevelSummary {
    Price    price{0};
    Quantity total_qty{0};
    uint32_t order_count{0};
};

} // namespace hft
