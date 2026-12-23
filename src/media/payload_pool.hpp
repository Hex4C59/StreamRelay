#pragma once

#include "media/packet.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace streamrelay::media {

struct PayloadPoolConfig {
    std::array<std::size_t, 4> bucket_sizes = {
        2u * 1024u,
        16u * 1024u,
        64u * 1024u,
        256u * 1024u,
    };
    std::size_t max_total_bytes = 64u * 1024u * 1024u;
};

struct PayloadPoolStats {
    std::uint64_t alloc_count = 0;
    std::uint64_t pool_hit_count = 0;
    std::uint64_t pool_miss_count = 0;
    std::uint64_t oversize_alloc_count = 0;
    std::uint64_t reject_count = 0;
    std::uint64_t reclaim_count = 0;
    std::uint64_t in_flight_blocks = 0;
    std::uint64_t in_flight_bytes = 0;
    std::uint64_t total_pool_bytes = 0;
    std::uint64_t free_list_blocks = 0;
    std::uint64_t total_reclaim_latency_ns = 0;
    std::uint64_t max_reclaim_latency_ns = 0;
    std::uint64_t fanout_payload_copy_count = 0;
};

// Thread-safe bounded size-classed memory pool for immutable MediaPacket payloads.
// Blocks are never reused until the last PayloadPtr holder releases its reference.
class PayloadPool {
public:
    explicit PayloadPool(PayloadPoolConfig config = {});
    ~PayloadPool();

    PayloadPool(const PayloadPool&) = delete;
    PayloadPool& operator=(const PayloadPool&) = delete;

    // Copies [data, data + size) once into a pool-managed immutable payload block.
    // Returns nullptr if the global max_total_bytes budget cannot accommodate the request.
    PayloadPtr allocate_copy(const std::uint8_t* data, std::size_t size);

    PayloadPoolStats stats() const;
    const PayloadPoolConfig& config() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace streamrelay::media
