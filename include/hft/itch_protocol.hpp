#pragma once

#include "types.hpp"

#include <bit>
#include <cstdint>
#include <cstring>

namespace hft::proto {

// Portable big-endian <-> host-endian helpers (zero-overhead bswap on x86_64).
static inline uint16_t bswap16(uint16_t v) noexcept { return __builtin_bswap16(v); }
static inline uint32_t bswap32(uint32_t v) noexcept { return __builtin_bswap32(v); }
static inline uint64_t bswap64(uint64_t v) noexcept { return __builtin_bswap64(v); }

static inline uint32_t to_be32(uint32_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) return bswap32(v);
    return v;
}
static inline uint64_t to_be64(uint64_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) return bswap64(v);
    return v;
}
static inline uint32_t from_be32(uint32_t v) noexcept { return to_be32(v); }
static inline uint64_t from_be64(uint64_t v) noexcept { return to_be64(v); }

// Compact packed binary wire packet modeled after NASDAQ ITCH / OUCH framing.
// Fixed 40-byte payload fits inside a single 64-byte CPU cache line & 1500B MTU.
#pragma pack(push, 1)
struct WireOrderPacket {
    uint64_t seq_num_be;      // Monotonic exchange sequence number (for UDP gap detection)
    uint64_t order_id_be;     // Unique order identifier
    int64_t  price_be;        // Fixed-point price ticks (network byte order)
    uint64_t send_tsc_be;     // Sender RDTSCP timestamp for wire-to-book latency telemetry
    uint32_t qty_be;          // Order quantity
    uint8_t  msg_type;        // 'A' = Add, 'X' = Cancel, 'M' = Modify
    uint8_t  side;            // 'B' = Buy, 'S' = Sell
    uint8_t  order_type;      // 0=Limit, 1=IOC, 2=FOK, 3=Market
    uint8_t  reserved;        // Padding to 40 bytes
};
#pragma pack(pop)

static_assert(sizeof(WireOrderPacket) == 40, "WireOrderPacket must be exactly 40 bytes");

static inline WireOrderPacket encode_packet(uint64_t seq_num, const OrderRequest& req, uint64_t send_tsc) noexcept {
    WireOrderPacket pkt{};
    pkt.seq_num_be  = to_be64(seq_num);
    pkt.order_id_be = to_be64(req.id);
    pkt.price_be    = static_cast<int64_t>(to_be64(static_cast<uint64_t>(req.price)));
    pkt.send_tsc_be = to_be64(send_tsc);
    pkt.qty_be      = to_be32(req.qty);
    pkt.msg_type    = (req.action == ActionType::NewOrder) ? 'A'
                    : (req.action == ActionType::CancelOrder) ? 'X' : 'M';
    pkt.side        = (req.side == Side::Buy) ? 'B' : 'S';
    pkt.order_type  = static_cast<uint8_t>(req.type);
    pkt.reserved    = 0;
    return pkt;
}

// Zero-copy wire decoder: converts raw network bytes straight into OrderRequest.
static inline bool decode_packet(const uint8_t* raw, size_t len,
                                 uint64_t& out_seq, OrderRequest& out_req) noexcept {
    if (len < sizeof(WireOrderPacket)) [[unlikely]] {
        return false;
    }
    WireOrderPacket pkt;
    std::memcpy(&pkt, raw, sizeof(WireOrderPacket));

    out_seq = from_be64(pkt.seq_num_be);
    out_req.id         = from_be64(pkt.order_id_be);
    out_req.price      = static_cast<Price>(from_be64(static_cast<uint64_t>(pkt.price_be)));
    out_req.ingress_ts = from_be64(pkt.send_tsc_be);
    out_req.qty        = from_be32(pkt.qty_be);
    out_req.side       = (pkt.side == 'B') ? Side::Buy : Side::Sell;
    out_req.type       = static_cast<OrderType>(pkt.order_type);
    if (pkt.msg_type == 'A') {
        out_req.action = ActionType::NewOrder;
    } else if (pkt.msg_type == 'X') {
        out_req.action = ActionType::CancelOrder;
    } else if (pkt.msg_type == 'M') {
        out_req.action = ActionType::ModifyOrder;
    } else {
        return false;
    }
    return true;
}

} // namespace hft::proto
