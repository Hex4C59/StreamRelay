#include "media/payload_pool.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace streamrelay::media {
namespace {

using SteadyClock = std::chrono::steady_clock;

}  // namespace

struct PayloadPool::Impl {
    explicit Impl(PayloadPoolConfig cfg) : config(cfg) {
        std::sort(config.bucket_sizes.begin(), config.bucket_sizes.end());
    }

    ~Impl() {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& list : free_lists) {
            for (std::uint8_t* block : list) {
                delete[] block;
            }
            list.clear();
        }
        stats.free_list_blocks = 0;
        stats.total_pool_bytes = stats.in_flight_bytes;
    }

    // Attempts to free idle blocks across buckets until at least `needed` bytes fit in budget.
    bool evict_idle_for_locked(std::size_t needed) {
        if (stats.total_pool_bytes + needed <= config.max_total_bytes) {
            return true;
        }
        // Evict largest idle buckets first to minimize churn.
        for (std::size_t i = free_lists.size(); i > 0; --i) {
            const std::size_t idx = i - 1;
            const std::size_t bsize = config.bucket_sizes[idx];
            auto& list = free_lists[idx];
            while (!list.empty() && stats.total_pool_bytes + needed > config.max_total_bytes) {
                std::uint8_t* block = list.back();
                list.pop_back();
                delete[] block;
                stats.total_pool_bytes -= bsize;
                stats.free_list_blocks -= 1;
            }
            if (stats.total_pool_bytes + needed <= config.max_total_bytes) {
                return true;
            }
        }
        return stats.total_pool_bytes + needed <= config.max_total_bytes;
    }

    void release_block(std::uint8_t* raw, int bucket_index, std::size_t accounted_bytes,
                       SteadyClock::time_point alloc_time) {
        const auto now = SteadyClock::now();
        const auto latency_ns = static_cast<std::uint64_t>(
            std::max<std::int64_t>(
                0, std::chrono::duration_cast<std::chrono::nanoseconds>(now - alloc_time).count()));

        std::lock_guard<std::mutex> lock(mutex);
        stats.reclaim_count += 1;
        stats.in_flight_blocks -= 1;
        stats.in_flight_bytes -= accounted_bytes;
        stats.total_reclaim_latency_ns += latency_ns;
        if (latency_ns > stats.max_reclaim_latency_ns) {
            stats.max_reclaim_latency_ns = latency_ns;
        }

        if (bucket_index >= 0 && static_cast<std::size_t>(bucket_index) < free_lists.size() &&
            stats.total_pool_bytes <= config.max_total_bytes) {
            free_lists[static_cast<std::size_t>(bucket_index)].push_back(raw);
            stats.free_list_blocks += 1;
        } else {
            delete[] raw;
            stats.total_pool_bytes -= accounted_bytes;
        }
    }

    PayloadPoolConfig config;
    mutable std::mutex mutex;
    std::array<std::vector<std::uint8_t*>, 4> free_lists;
    PayloadPoolStats stats;
};

PayloadPool::PayloadPool(PayloadPoolConfig config)
    : impl_(std::make_shared<Impl>(config)) {}

PayloadPool::~PayloadPool() = default;

PayloadPtr PayloadPool::allocate_copy(const std::uint8_t* data, std::size_t size) {
    if (size > 0 && data == nullptr) {
        return nullptr;
    }

    const std::size_t alloc_size = size == 0 ? 1u : size;
    const auto alloc_time = SteadyClock::now();

    std::uint8_t* raw = nullptr;
    int bucket_index = -1;
    std::size_t accounted_bytes = 0;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stats.alloc_count += 1;

        for (std::size_t i = 0; i < impl_->config.bucket_sizes.size(); ++i) {
            if (alloc_size <= impl_->config.bucket_sizes[i]) {
                bucket_index = static_cast<int>(i);
                accounted_bytes = impl_->config.bucket_sizes[i];
                break;
            }
        }

        if (bucket_index >= 0) {
            auto& list = impl_->free_lists[static_cast<std::size_t>(bucket_index)];
            if (!list.empty()) {
                raw = list.back();
                list.pop_back();
                impl_->stats.free_list_blocks -= 1;
                impl_->stats.pool_hit_count += 1;
                impl_->stats.in_flight_blocks += 1;
                impl_->stats.in_flight_bytes += accounted_bytes;
            } else {
                if (!impl_->evict_idle_for_locked(accounted_bytes)) {
                    impl_->stats.reject_count += 1;
                    return nullptr;
                }
                raw = new std::uint8_t[accounted_bytes];
                impl_->stats.pool_miss_count += 1;
                impl_->stats.total_pool_bytes += accounted_bytes;
                impl_->stats.in_flight_blocks += 1;
                impl_->stats.in_flight_bytes += accounted_bytes;
            }
        } else {
            accounted_bytes = alloc_size;
            if (!impl_->evict_idle_for_locked(accounted_bytes)) {
                impl_->stats.reject_count += 1;
                return nullptr;
            }
            raw = new std::uint8_t[accounted_bytes];
            impl_->stats.oversize_alloc_count += 1;
            impl_->stats.total_pool_bytes += accounted_bytes;
            impl_->stats.in_flight_blocks += 1;
            impl_->stats.in_flight_bytes += accounted_bytes;
        }
    }

    if (size > 0) {
        std::memcpy(raw, data, size);
    }

    auto* wrapper = new PayloadBuffer(PayloadBuffer::from_pool(raw, size));
    std::weak_ptr<Impl> weak_impl = impl_;
    return PayloadPtr(wrapper, [weak_impl, raw, bucket_index, accounted_bytes,
                                alloc_time](const PayloadBuffer* ptr) {
        delete ptr;
        if (auto pool = weak_impl.lock()) {
            pool->release_block(raw, bucket_index, accounted_bytes, alloc_time);
        } else {
            delete[] raw;
        }
    });
}

PayloadPoolStats PayloadPool::stats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stats;
}

const PayloadPoolConfig& PayloadPool::config() const {
    return impl_->config;
}

}  // namespace streamrelay::media
