#pragma once

#include "deadlines.hpp"

#include <array>
#include <cstddef>
#include <mutex>
#include <utility>

namespace streamrelay {

constexpr std::size_t kCapacity = 256;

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
        for (std::size_t i = 0; i < kCapacity; ++i) {
            if (!active_[i]) {
                active_[i] = (++generation_ * kCapacity) + i;
                return Lease(*this, active_[i]);
            }
        }
        return {};
    }

private:
    void release(ConnectionId id) {
        std::lock_guard lock(mutex_);
        active_[id % kCapacity] = 0;
    }

    std::mutex mutex_;
    std::array<ConnectionId, kCapacity> active_{};
    ConnectionId generation_ = 0;
};

}  // namespace streamrelay
