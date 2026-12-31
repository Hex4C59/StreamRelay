#pragma once

#include "media/codec.hpp"
#include "media/gop_cache.hpp"
#include "media/packet.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace streamrelay::media {

using PacketCallback = std::function<void(const MediaPacket&)>;
// Called once with the immutable snapshot before live packets are delivered. The callback may
// retain shared payload references while handing the batch to the subscriber's Worker.
using SnapshotCallback = std::function<void(const GopSnapshot&)>;
using StreamEndCallback = std::function<void(std::uint64_t generation)>;
using ReadyCallback = std::function<void(std::uint64_t generation)>;
using TimeoutCallback = std::function<void()>;

enum class SubscribeStatus : std::uint8_t {
    kSubscribed = 0,
    kTimeout = 1,
    kStreamEnded = 2,
};

struct SubscribeResult {
    SubscribeStatus status = SubscribeStatus::kTimeout;
    std::uint64_t subscriber_id = 0;
    std::uint64_t generation = 0;
    std::uint64_t snapshot_last_sequence = 0;
};

enum class AsyncSubscribeStatus : std::uint8_t {
    kSubscribed = 0,
    kWaiting = 1,
    kNotFound = 2,
    kStreamEnded = 3,
};

struct AsyncSubscribeResult {
    AsyncSubscribeStatus status = AsyncSubscribeStatus::kNotFound;
    std::uint64_t subscriber_id = 0;
    std::uint64_t generation = 0;
};

struct StreamHubConfig {
    GopCacheConfig cache_config{};
    std::chrono::milliseconds default_wait_timeout{5000};
    std::shared_ptr<PayloadPool> payload_pool;
};

class StreamHub {
public:
    explicit StreamHub(StreamHubConfig config = {});
    ~StreamHub();

    bool on_publish_start(const std::string& stream_key, std::uint64_t generation);
    bool on_media_packet(const std::string& stream_key, std::uint64_t generation,
                         MediaPacket packet);
    DemuxStatus on_video_tag(const std::string& stream_key, std::uint64_t generation,
                             std::uint32_t ts32, const std::uint8_t* data, std::size_t size);
    DemuxStatus on_audio_tag(const std::string& stream_key, std::uint64_t generation,
                             std::uint32_t ts32, const std::uint8_t* data, std::size_t size);
    DemuxStatus on_metadata_tag(const std::string& stream_key, std::uint64_t generation,
                                std::uint32_t ts32, const std::uint8_t* data, std::size_t size);
    bool on_publish_stop(const std::string& stream_key, std::uint64_t generation);

    SubscribeResult subscribe(const std::string& stream_key, PacketCallback on_packet,
                              StreamEndCallback on_end = {});
    SubscribeResult subscribe(const std::string& stream_key, PacketCallback on_packet,
                              StreamEndCallback on_end, std::chrono::milliseconds wait_timeout);

    AsyncSubscribeResult subscribe_async(const std::string& stream_key, ReadyCallback on_ready,
                                         PacketCallback on_packet, StreamEndCallback on_end,
                                         TimeoutCallback on_timeout,
                                         std::chrono::milliseconds wait_timeout,
                                         SnapshotCallback on_snapshot = {});
    std::size_t sweep_expired_waiters();

    void unsubscribe(const std::string& stream_key, std::uint64_t subscriber_id);

    bool is_stream_ready(const std::string& stream_key) const;
    bool is_stream_active(const std::string& stream_key) const;
    std::size_t subscriber_count(const std::string& stream_key) const;
    std::size_t waiter_count(const std::string& stream_key) const;
    std::shared_ptr<PayloadPool> payload_pool() const { return config_.payload_pool; }

private:
    struct StreamState;
    struct SubscriberState;
    struct WaiterState;

    std::shared_ptr<StreamState> get_or_create_stream(const std::string& stream_key);
    std::shared_ptr<StreamState> find_stream(const std::string& stream_key) const;
    bool push_locked_and_fanout(const std::shared_ptr<StreamState>& stream,
                                std::uint64_t generation, MediaPacket packet);
    void promote_waiters_locked(const std::shared_ptr<StreamState>& stream,
                                std::vector<std::pair<std::shared_ptr<SubscriberState>, GopSnapshot>>& promoted);
    void deliver_snapshot_and_drain(const std::shared_ptr<StreamState>& stream,
                                    const std::shared_ptr<SubscriberState>& sub,
                                    const GopSnapshot& snapshot);

    StreamHubConfig config_;
    mutable std::mutex hub_mutex_;
    std::atomic<std::uint64_t> next_subscriber_id_{1};
    std::unordered_map<std::string, std::shared_ptr<StreamState>> streams_;
};

}  // namespace streamrelay::media
