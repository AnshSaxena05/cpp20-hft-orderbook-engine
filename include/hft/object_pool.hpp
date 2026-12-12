#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace hft {

// Pre-allocated contiguous object pool with O(1) intrusive freelist.
// Guarantees zero dynamic heap allocations (malloc/new) on the matching hot path.
template <typename T>
class ObjectPool {
public:
    explicit ObjectPool(size_t capacity)
        : storage_(capacity), free_indices_(capacity), top_(capacity) {
        for (size_t i = 0; i < capacity; ++i) {
            free_indices_[i] = capacity - 1 - i;
        }
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    [[nodiscard]] T* acquire() noexcept {
        if (top_ == 0) [[unlikely]] {
            return nullptr;
        }
        const size_t idx = free_indices_[--top_];
        return &storage_[idx];
    }

    void release(T* ptr) noexcept {
        const size_t idx = static_cast<size_t>(ptr - storage_.data());
        free_indices_[top_++] = idx;
    }

    [[nodiscard]] size_t available() const noexcept { return top_; }
    [[nodiscard]] size_t capacity() const noexcept { return storage_.size(); }
    [[nodiscard]] size_t in_use() const noexcept { return storage_.size() - top_; }

private:
    std::vector<T>      storage_;
    std::vector<size_t> free_indices_;
    size_t              top_{0};
};

} // namespace hft
