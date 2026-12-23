#pragma once

#include "deadlines.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace streamrelay {

constexpr std::size_t kCapacity = 4096;

// A reservation travels with its socket from accept to the owning worker.
class Slots {
public:
    struct Lease {
        Slots* owner = nullptr;
        ConnectionId id = 0;

        Lease() = default;
        Lease(Slots& slots, ConnectionId key) : owner(&slots), id(key) {}
        Lease(Lease&& other) noexcept : owner(std::exchange(other.owner, nullptr)), id(other.id) {}
        ~Lease() {
            if (owner) {
                owner->release(id);
            }
        }
    };

    Lease acquire() {
        std::lock_guard lock(mutex_);
        for (std::size_t w = 0; w < kWords; ++w) {
            const std::uint64_t free_mask = ~used_bits_[w];
            if (free_mask != 0) {
                const unsigned bit = static_cast<unsigned>(__builtin_ctzll(free_mask));
                const std::size_t idx = w * 64 + bit;
                used_bits_[w] |= (std::uint64_t{1} << bit);
                active_[idx] = (++generation_ * kCapacity) + idx;
                return Lease(*this, active_[idx]);
            }
        }
        return {};
    }

private:
    static constexpr std::size_t kWords = kCapacity / 64;
    static_assert(kCapacity % 64 == 0, "kCapacity must be a multiple of 64");

    void release(ConnectionId id) {
        std::lock_guard lock(mutex_);
        const std::size_t idx = id % kCapacity;
        active_[idx] = 0;
        used_bits_[idx / 64] &= ~(std::uint64_t{1} << (idx % 64));
    }

    std::mutex mutex_;
    std::array<std::uint64_t, kWords> used_bits_{};
    std::array<ConnectionId, kCapacity> active_{};
    ConnectionId generation_ = 0;
};

}  // namespace streamrelay
