#pragma once

#include "stream_key.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace streamrelay::rtmp {

class PublishRegistry {
public:
    std::optional<std::uint64_t> try_acquire(const StreamKey& key);
    bool release(const StreamKey& key, std::uint64_t generation);
    std::size_t active_count() const;
    std::optional<std::uint64_t> active_generation(const StreamKey& key) const;

private:
    mutable std::mutex mutex_;
    std::uint64_t next_generation_ = 1;
    std::unordered_map<StreamKey, std::uint64_t, StreamKeyHash> active_;
};

}  // namespace streamrelay::rtmp
