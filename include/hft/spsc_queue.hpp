#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <vector>

namespace hft {

// Lock-free Single-Producer Single-Consumer (SPSC) bounded ring buffer.
// Cache-line padded (64B) head/tail indices with cached remote indices
// to eliminate false sharing and minimize cross-core cache-coherency traffic.
template <typename T, size_t Capacity>
class SPSCQueue {
    static_assert((Capacity >= 2) && ((Capacity & (Capacity - 1)) == 0),
                  "Capacity must be a power of two >= 2");
    static_assert(std::is_trivially_copyable_v<T>,
                  "T must be trivially copyable for lock-free zero-overhead ring transport");

public:
    SPSCQueue() : buffer_(Capacity) {}

    SPSCQueue(const SPSCQueue&) = delete;
    SPSCQueue& operator=(const SPSCQueue&) = delete;

    [[nodiscard]] bool try_push(const T& item) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t next = (tail + 1) & kMask;

        if (next == cached_head_) {
            cached_head_ = head_.load(std::memory_order_acquire);
            if (next == cached_head_) {
                return false; // Full
            }
        }

        buffer_[tail] = item;
        tail_.store(next, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T& out) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);

        if (head == cached_tail_) {
            cached_tail_ = tail_.load(std::memory_order_acquire);
            if (head == cached_tail_) {
                return false; // Empty
            }
        }

        out = buffer_[head];
        head_.store((head + 1) & kMask, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }

    [[nodiscard]] static constexpr size_t capacity() noexcept {
        return Capacity - 1;
    }

private:
    static constexpr size_t kMask = Capacity - 1;

    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) size_t cached_tail_{0};

    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) size_t cached_head_{0};

    std::vector<T> buffer_;
};

} // namespace hft
