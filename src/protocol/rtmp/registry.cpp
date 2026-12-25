#include "registry.hpp"

namespace streamrelay::rtmp {

std::optional<std::uint64_t> PublishRegistry::try_acquire(const StreamKey& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_.find(key) != active_.end()) {
        return std::nullopt;
    }
    const std::uint64_t generation = next_generation_++;
    active_.emplace(key, generation);
    return generation;
}

bool PublishRegistry::release(const StreamKey& key, std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_.find(key);
    if (it == active_.end() || it->second != generation) {
        return false;
    }
    active_.erase(it);
    return true;
}

std::size_t PublishRegistry::active_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_.size();
}

std::optional<std::uint64_t> PublishRegistry::active_generation(const StreamKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_.find(key);
    if (it == active_.end()) {
        return std::nullopt;
    }
    return it->second;
}

}  // namespace streamrelay::rtmp
