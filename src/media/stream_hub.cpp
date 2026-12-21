#include "media/stream_hub.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <utility>
#include <vector>

namespace streamrelay::media {

struct StreamHub::SubscriberState {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::uint64_t min_sequence = 0;
    PacketCallback on_packet;
    StreamEndCallback on_end;

    std::atomic<bool> active{true};
    std::mutex delivery_mutex;

    // Protected by StreamState::mutex.
    bool snapshot_pending = true;
    std::deque<MediaPacket> pending_live;
};

struct StreamHub::StreamState {
    explicit StreamState(GopCacheConfig cache_config) : cache(cache_config) {}

    std::mutex mutex;
    std::condition_variable cv;
    bool active = false;
    bool ended = false;
    std::uint64_t generation = 0;
    MediaDemuxer demuxer;
    GopCache cache;
    std::unordered_map<std::uint64_t, std::shared_ptr<SubscriberState>> subscribers;
};

StreamHub::StreamHub(StreamHubConfig config) : config_(config) {}

StreamHub::~StreamHub() {
    std::vector<std::shared_ptr<StreamState>> all_streams;
    {
        std::lock_guard<std::mutex> lock(hub_mutex_);
        all_streams.reserve(streams_.size());
        for (auto& kv : streams_) {
            all_streams.push_back(kv.second);
        }
    }
    for (auto& stream : all_streams) {
        std::vector<std::shared_ptr<SubscriberState>> subs;
        std::uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lock(stream->mutex);
            stream->active = false;
            stream->ended = true;
            gen = stream->generation;
            for (auto& kv : stream->subscribers) {
                subs.push_back(kv.second);
            }
            stream->subscribers.clear();
        }
        stream->cv.notify_all();
        for (auto& sub : subs) {
            std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
            if (sub->active.exchange(false, std::memory_order_acq_rel) && sub->on_end) {
                sub->on_end(gen);
            }
        }
    }
}

std::shared_ptr<StreamHub::StreamState> StreamHub::get_or_create_stream(
    const std::string& stream_key) {
    std::lock_guard<std::mutex> lock(hub_mutex_);
    auto& ptr = streams_[stream_key];
    if (!ptr) {
        ptr = std::make_shared<StreamState>(config_.cache_config);
    }
    return ptr;
}

std::shared_ptr<StreamHub::StreamState> StreamHub::find_stream(
    const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(hub_mutex_);
    const auto it = streams_.find(stream_key);
    return it == streams_.end() ? nullptr : it->second;
}

bool StreamHub::on_publish_start(const std::string& stream_key, std::uint64_t generation) {
    if (generation == 0) {
        return false;
    }
    auto stream = get_or_create_stream(stream_key);
    std::vector<std::shared_ptr<SubscriberState>> old_subs;
    std::uint64_t old_gen = 0;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (generation <= stream->generation) {
            return false;
        }
        old_gen = stream->generation;
        for (auto& kv : stream->subscribers) {
            old_subs.push_back(kv.second);
        }
        stream->subscribers.clear();
        stream->generation = generation;
        stream->active = true;
        stream->ended = false;
        stream->demuxer.reset();
        stream->cache.reset();
    }
    stream->cv.notify_all();

    for (auto& sub : old_subs) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.exchange(false, std::memory_order_acq_rel) && sub->on_end) {
            sub->on_end(old_gen);
        }
    }
    return true;
}

bool StreamHub::push_locked_and_fanout(const std::shared_ptr<StreamState>& stream,
                                       std::uint64_t generation, MediaPacket packet) {
    MediaPacket stamped;
    bool notify_waiters = false;
    std::vector<std::shared_ptr<SubscriberState>> direct_targets;

    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active || stream->generation != generation) {
            return false;
        }
        packet.stream_generation = generation;
        PushResult res = stream->cache.push(std::move(packet));
        stamped = std::move(res.packet);
        notify_waiters = res.became_ready;

        direct_targets.reserve(stream->subscribers.size());
        for (auto& kv : stream->subscribers) {
            auto& sub = kv.second;
            if (!sub->active.load(std::memory_order_acquire) ||
                stamped.sequence < sub->min_sequence) {
                continue;
            }
            if (sub->snapshot_pending) {
                sub->pending_live.push_back(stamped);
            } else {
                direct_targets.push_back(sub);
            }
        }
    }

    if (notify_waiters) {
        stream->cv.notify_all();
    }

    for (auto& sub : direct_targets) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.load(std::memory_order_acquire) && sub->on_packet) {
            sub->on_packet(stamped);
        }
    }
    return true;
}

bool StreamHub::on_media_packet(const std::string& stream_key, std::uint64_t generation,
                                MediaPacket packet) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return false;
    }
    return push_locked_and_fanout(stream, generation, std::move(packet));
}

DemuxStatus StreamHub::on_video_tag(const std::string& stream_key, std::uint64_t generation,
                                    std::uint32_t ts32, const std::uint8_t* data,
                                    std::size_t size) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return DemuxStatus::kError;
    }

    MediaPacket stamped;
    bool notify_waiters = false;
    std::vector<std::shared_ptr<SubscriberState>> direct_targets;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active || stream->generation != generation) {
            return DemuxStatus::kIgnored;
        }
        MediaPacket pkt;
        const DemuxStatus status = stream->demuxer.demux_video(ts32, generation, data, size, pkt);
        if (status != DemuxStatus::kOk) {
            return status;
        }
        PushResult res = stream->cache.push(std::move(pkt));
        stamped = std::move(res.packet);
        notify_waiters = res.became_ready;

        direct_targets.reserve(stream->subscribers.size());
        for (auto& kv : stream->subscribers) {
            auto& sub = kv.second;
            if (!sub->active.load(std::memory_order_acquire) ||
                stamped.sequence < sub->min_sequence) {
                continue;
            }
            if (sub->snapshot_pending) {
                sub->pending_live.push_back(stamped);
            } else {
                direct_targets.push_back(sub);
            }
        }
    }

    if (notify_waiters) {
        stream->cv.notify_all();
    }
    for (auto& sub : direct_targets) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.load(std::memory_order_acquire) && sub->on_packet) {
            sub->on_packet(stamped);
        }
    }
    return DemuxStatus::kOk;
}

DemuxStatus StreamHub::on_audio_tag(const std::string& stream_key, std::uint64_t generation,
                                    std::uint32_t ts32, const std::uint8_t* data,
                                    std::size_t size) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return DemuxStatus::kError;
    }

    MediaPacket stamped;
    bool notify_waiters = false;
    std::vector<std::shared_ptr<SubscriberState>> direct_targets;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active || stream->generation != generation) {
            return DemuxStatus::kIgnored;
        }
        MediaPacket pkt;
        const DemuxStatus status = stream->demuxer.demux_audio(ts32, generation, data, size, pkt);
        if (status != DemuxStatus::kOk) {
            return status;
        }
        PushResult res = stream->cache.push(std::move(pkt));
        stamped = std::move(res.packet);
        notify_waiters = res.became_ready;

        direct_targets.reserve(stream->subscribers.size());
        for (auto& kv : stream->subscribers) {
            auto& sub = kv.second;
            if (!sub->active.load(std::memory_order_acquire) ||
                stamped.sequence < sub->min_sequence) {
                continue;
            }
            if (sub->snapshot_pending) {
                sub->pending_live.push_back(stamped);
            } else {
                direct_targets.push_back(sub);
            }
        }
    }

    if (notify_waiters) {
        stream->cv.notify_all();
    }
    for (auto& sub : direct_targets) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.load(std::memory_order_acquire) && sub->on_packet) {
            sub->on_packet(stamped);
        }
    }
    return DemuxStatus::kOk;
}

DemuxStatus StreamHub::on_metadata_tag(const std::string& stream_key, std::uint64_t generation,
                                       std::uint32_t ts32, const std::uint8_t* data,
                                       std::size_t size) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return DemuxStatus::kError;
    }

    MediaPacket stamped;
    std::vector<std::shared_ptr<SubscriberState>> direct_targets;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active || stream->generation != generation) {
            return DemuxStatus::kIgnored;
        }
        MediaPacket pkt;
        const DemuxStatus status =
            stream->demuxer.demux_metadata(ts32, generation, data, size, pkt);
        if (status != DemuxStatus::kOk) {
            return status;
        }
        PushResult res = stream->cache.push(std::move(pkt));
        stamped = std::move(res.packet);

        direct_targets.reserve(stream->subscribers.size());
        for (auto& kv : stream->subscribers) {
            auto& sub = kv.second;
            if (!sub->active.load(std::memory_order_acquire) ||
                stamped.sequence < sub->min_sequence) {
                continue;
            }
            if (sub->snapshot_pending) {
                sub->pending_live.push_back(stamped);
            } else {
                direct_targets.push_back(sub);
            }
        }
    }

    for (auto& sub : direct_targets) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.load(std::memory_order_acquire) && sub->on_packet) {
            sub->on_packet(stamped);
        }
    }
    return DemuxStatus::kOk;
}

bool StreamHub::on_publish_stop(const std::string& stream_key, std::uint64_t generation) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return false;
    }
    std::vector<std::shared_ptr<SubscriberState>> subs;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (stream->generation != generation || !stream->active) {
            return false;
        }
        stream->active = false;
        stream->ended = true;
        stream->cache.reset();
        stream->demuxer.reset();
        subs.reserve(stream->subscribers.size());
        for (auto& kv : stream->subscribers) {
            subs.push_back(kv.second);
        }
        stream->subscribers.clear();
    }
    stream->cv.notify_all();

    for (auto& sub : subs) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.exchange(false, std::memory_order_acq_rel) && sub->on_end) {
            sub->on_end(generation);
        }
    }
    return true;
}

SubscribeResult StreamHub::subscribe(const std::string& stream_key, PacketCallback on_packet,
                                     StreamEndCallback on_end) {
    return subscribe(stream_key, std::move(on_packet), std::move(on_end),
                     config_.default_wait_timeout);
}

SubscribeResult StreamHub::subscribe(const std::string& stream_key, PacketCallback on_packet,
                                     StreamEndCallback on_end,
                                     std::chrono::milliseconds wait_timeout) {
    auto stream = get_or_create_stream(stream_key);
    const auto deadline = std::chrono::steady_clock::now() + wait_timeout;

    GopSnapshot snap;
    std::shared_ptr<SubscriberState> sub;
    std::uint64_t gen = 0;

    {
        std::unique_lock<std::mutex> lock(stream->mutex);
        auto ready_or_ended = [&]() {
            return stream->ended || (stream->active && stream->cache.is_ready());
        };

        if (!ready_or_ended()) {
            if (wait_timeout <= std::chrono::milliseconds::zero()) {
                return {SubscribeStatus::kTimeout, 0, 0, 0};
            }
            if (!stream->cv.wait_until(lock, deadline, ready_or_ended)) {
                return {SubscribeStatus::kTimeout, 0, 0, 0};
            }
        }

        if (stream->ended || !stream->active) {
            return {SubscribeStatus::kStreamEnded, 0, stream->generation, 0};
        }

        auto maybe_snap = stream->cache.snapshot();
        if (!maybe_snap) {
            return {SubscribeStatus::kTimeout, 0, 0, 0};
        }
        snap = std::move(*maybe_snap);
        gen = stream->generation;

        const std::uint64_t sub_id = next_subscriber_id_.fetch_add(1, std::memory_order_relaxed);

        sub = std::make_shared<SubscriberState>();
        sub->id = sub_id;
        sub->generation = gen;
        sub->min_sequence = snap.last_sequence + 1;
        sub->on_packet = std::move(on_packet);
        sub->on_end = std::move(on_end);
        sub->snapshot_pending = true;
        stream->subscribers.emplace(sub_id, sub);
    }

    deliver_snapshot_and_drain(stream, sub, snap);

    SubscribeResult result;
    result.status = SubscribeStatus::kSubscribed;
    result.subscriber_id = sub->id;
    result.generation = gen;
    result.snapshot_last_sequence = snap.last_sequence;
    return result;
}

void StreamHub::deliver_snapshot_and_drain(const std::shared_ptr<StreamState>& stream,
                                           const std::shared_ptr<SubscriberState>& sub,
                                           const GopSnapshot& snapshot) {
    std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
    const auto emit = [&](const MediaPacket& pkt) {
        if (sub->active.load(std::memory_order_acquire) && sub->on_packet) {
            sub->on_packet(pkt);
        }
    };

    if (snapshot.metadata) {
        emit(*snapshot.metadata);
    }
    if (snapshot.video_config) {
        emit(*snapshot.video_config);
    }
    if (snapshot.audio_config) {
        emit(*snapshot.audio_config);
    }
    for (const auto& pkt : snapshot.packets) {
        emit(pkt);
    }

    // Drain any live packets queued while snapshot was being delivered, then switch to direct mode.
    for (;;) {
        std::deque<MediaPacket> batch;
        {
            std::lock_guard<std::mutex> lock(stream->mutex);
            if (sub->pending_live.empty()) {
                sub->snapshot_pending = false;
                break;
            }
            batch.swap(sub->pending_live);
        }
        for (const auto& pkt : batch) {
            emit(pkt);
        }
    }
}

void StreamHub::unsubscribe(const std::string& stream_key, std::uint64_t subscriber_id) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    const auto it = stream->subscribers.find(subscriber_id);
    if (it != stream->subscribers.end()) {
        it->second->active.store(false, std::memory_order_release);
        stream->subscribers.erase(it);
    }
}

bool StreamHub::is_stream_ready(const std::string& stream_key) const {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return false;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    return stream->active && stream->cache.is_ready();
}

std::size_t StreamHub::subscriber_count(const std::string& stream_key) const {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    return stream->subscribers.size();
}

}  // namespace streamrelay::media
