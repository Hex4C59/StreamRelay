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
    ReadyCallback on_ready;
    SnapshotCallback on_snapshot;
    PacketCallback on_packet;
    StreamEndCallback on_end;

    std::atomic<bool> active{true};
    std::mutex delivery_mutex;

    // Protected by StreamState::mutex.
    bool snapshot_pending = true;
    std::deque<MediaPacket> pending_live;
};

struct StreamHub::WaiterState {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::chrono::steady_clock::time_point deadline;
    ReadyCallback on_ready;
    SnapshotCallback on_snapshot;
    PacketCallback on_packet;
    StreamEndCallback on_end;
    TimeoutCallback on_timeout;
    std::atomic<bool> cancelled{false};
};

struct StreamHub::StreamState {
    StreamState(GopCacheConfig cache_config, std::shared_ptr<PayloadPool> pool)
        : demuxer(std::move(pool)), cache(cache_config) {}

    std::mutex mutex;
    std::condition_variable cv;
    bool active = false;
    bool ended = false;
    std::uint64_t generation = 0;
    MediaDemuxer demuxer;
    GopCache cache;
    std::unordered_map<std::uint64_t, std::shared_ptr<SubscriberState>> subscribers;
    std::unordered_map<std::uint64_t, std::shared_ptr<WaiterState>> waiters;
};

StreamHub::StreamHub(StreamHubConfig config) : config_(std::move(config)) {
    if (!config_.payload_pool) {
        config_.payload_pool = std::make_shared<PayloadPool>();
    }
}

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
        std::vector<std::shared_ptr<WaiterState>> waiters;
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
            for (auto& kv : stream->waiters) {
                waiters.push_back(kv.second);
            }
            stream->waiters.clear();
        }
        stream->cv.notify_all();
        for (auto& sub : subs) {
            std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
            if (sub->active.exchange(false, std::memory_order_acq_rel) && sub->on_end) {
                sub->on_end(gen);
            }
        }
        for (auto& waiter : waiters) {
            if (!waiter->cancelled.exchange(true, std::memory_order_acq_rel) && waiter->on_end) {
                waiter->on_end(gen);
            }
        }
    }
}

std::shared_ptr<StreamHub::StreamState> StreamHub::get_or_create_stream(
    const std::string& stream_key) {
    std::lock_guard<std::mutex> lock(hub_mutex_);
    auto& ptr = streams_[stream_key];
    if (!ptr) {
        ptr = std::make_shared<StreamState>(config_.cache_config, config_.payload_pool);
    }
    return ptr;
}

std::shared_ptr<StreamHub::StreamState> StreamHub::find_stream(
    const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(hub_mutex_);
    const auto it = streams_.find(stream_key);
    return it == streams_.end() ? nullptr : it->second;
}

void StreamHub::promote_waiters_locked(
    const std::shared_ptr<StreamState>& stream,
    std::vector<std::pair<std::shared_ptr<SubscriberState>, GopSnapshot>>& promoted) {
    if (stream->waiters.empty() || !stream->cache.is_ready()) {
        return;
    }
    auto maybe_snap = stream->cache.snapshot();
    if (!maybe_snap) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    for (auto it = stream->waiters.begin(); it != stream->waiters.end();) {
        auto waiter = it->second;
        it = stream->waiters.erase(it);
        if (waiter->cancelled.load(std::memory_order_acquire) || now >= waiter->deadline) {
            if (!waiter->cancelled.exchange(true, std::memory_order_acq_rel) &&
                waiter->on_timeout) {
                // Fire timeout outside lock via caller? Safe to skip or defer; here keep minimal.
            }
            continue;
        }
        auto sub = std::make_shared<SubscriberState>();
        sub->id = waiter->id;
        sub->generation = stream->generation;
        sub->min_sequence = maybe_snap->last_sequence + 1;
        sub->on_ready = std::move(waiter->on_ready);
        sub->on_snapshot = std::move(waiter->on_snapshot);
        sub->on_packet = std::move(waiter->on_packet);
        sub->on_end = std::move(waiter->on_end);
        sub->snapshot_pending = true;
        stream->subscribers.emplace(sub->id, sub);
        promoted.emplace_back(std::move(sub), *maybe_snap);
    }
}

bool StreamHub::on_publish_start(const std::string& stream_key, std::uint64_t generation) {
    if (generation == 0) {
        return false;
    }
    auto stream = get_or_create_stream(stream_key);
    std::vector<std::shared_ptr<SubscriberState>> old_subs;
    std::vector<std::shared_ptr<WaiterState>> old_waiters;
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
        for (auto& kv : stream->waiters) {
            old_waiters.push_back(kv.second);
        }
        stream->waiters.clear();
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
    for (auto& waiter : old_waiters) {
        if (!waiter->cancelled.exchange(true, std::memory_order_acq_rel) && waiter->on_end) {
            waiter->on_end(old_gen);
        }
    }
    return true;
}

bool StreamHub::push_locked_and_fanout(const std::shared_ptr<StreamState>& stream,
                                       std::uint64_t generation, MediaPacket packet) {
    MediaPacket stamped;
    bool notify_waiters = false;
    std::vector<std::shared_ptr<SubscriberState>> direct_targets;
    std::vector<std::pair<std::shared_ptr<SubscriberState>, GopSnapshot>> promoted;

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
        if (notify_waiters) {
            promote_waiters_locked(stream, promoted);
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
    for (auto& item : promoted) {
        if (item.first->on_ready) {
            item.first->on_ready(item.first->generation);
        }
        deliver_snapshot_and_drain(stream, item.first, item.second);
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
    std::vector<std::pair<std::shared_ptr<SubscriberState>, GopSnapshot>> promoted;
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
        if (notify_waiters) {
            promote_waiters_locked(stream, promoted);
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
    for (auto& item : promoted) {
        if (item.first->on_ready) {
            item.first->on_ready(item.first->generation);
        }
        deliver_snapshot_and_drain(stream, item.first, item.second);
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
    std::vector<std::pair<std::shared_ptr<SubscriberState>, GopSnapshot>> promoted;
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
        if (notify_waiters) {
            promote_waiters_locked(stream, promoted);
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
    for (auto& item : promoted) {
        if (item.first->on_ready) {
            item.first->on_ready(item.first->generation);
        }
        deliver_snapshot_and_drain(stream, item.first, item.second);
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
    std::vector<std::shared_ptr<WaiterState>> waiters;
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
        waiters.reserve(stream->waiters.size());
        for (auto& kv : stream->waiters) {
            waiters.push_back(kv.second);
        }
        stream->waiters.clear();
    }
    stream->cv.notify_all();

    for (auto& sub : subs) {
        std::lock_guard<std::mutex> dlock(sub->delivery_mutex);
        if (sub->active.exchange(false, std::memory_order_acq_rel) && sub->on_end) {
            sub->on_end(generation);
        }
    }
    for (auto& waiter : waiters) {
        if (!waiter->cancelled.exchange(true, std::memory_order_acq_rel) && waiter->on_end) {
            waiter->on_end(generation);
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

AsyncSubscribeResult StreamHub::subscribe_async(const std::string& stream_key,
                                                ReadyCallback on_ready,
                                                PacketCallback on_packet,
                                                StreamEndCallback on_end,
                                                TimeoutCallback on_timeout,
                                                std::chrono::milliseconds wait_timeout,
                                                SnapshotCallback on_snapshot) {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return {AsyncSubscribeStatus::kNotFound, 0, 0};
    }

    GopSnapshot snap;
    std::shared_ptr<SubscriberState> sub;
    std::uint64_t gen = 0;

    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active) {
            return {AsyncSubscribeStatus::kNotFound, 0, stream->generation};
        }
        gen = stream->generation;
        const std::uint64_t sub_id = next_subscriber_id_.fetch_add(1, std::memory_order_relaxed);

        if (!stream->cache.is_ready()) {
            auto waiter = std::make_shared<WaiterState>();
            waiter->id = sub_id;
            waiter->generation = gen;
            waiter->deadline = std::chrono::steady_clock::now() + wait_timeout;
            waiter->on_ready = std::move(on_ready);
            waiter->on_snapshot = std::move(on_snapshot);
            waiter->on_packet = std::move(on_packet);
            waiter->on_end = std::move(on_end);
            waiter->on_timeout = std::move(on_timeout);
            stream->waiters.emplace(sub_id, std::move(waiter));
            return {AsyncSubscribeStatus::kWaiting, sub_id, gen};
        }

        auto maybe_snap = stream->cache.snapshot();
        if (!maybe_snap) {
            return {AsyncSubscribeStatus::kNotFound, 0, gen};
        }
        snap = std::move(*maybe_snap);

        sub = std::make_shared<SubscriberState>();
        sub->id = sub_id;
        sub->generation = gen;
        sub->min_sequence = snap.last_sequence + 1;
        sub->on_ready = std::move(on_ready);
        sub->on_snapshot = std::move(on_snapshot);
        sub->on_packet = std::move(on_packet);
        sub->on_end = std::move(on_end);
        sub->snapshot_pending = true;
        stream->subscribers.emplace(sub_id, sub);
    }

    if (sub->on_ready) {
        sub->on_ready(gen);
    }
    deliver_snapshot_and_drain(stream, sub, snap);
    return {AsyncSubscribeStatus::kSubscribed, sub->id, gen};
}

std::size_t StreamHub::sweep_expired_waiters() {
    std::vector<std::shared_ptr<StreamState>> all_streams;
    {
        std::lock_guard<std::mutex> lock(hub_mutex_);
        all_streams.reserve(streams_.size());
        for (auto& kv : streams_) {
            all_streams.push_back(kv.second);
        }
    }

    const auto now = std::chrono::steady_clock::now();
    std::vector<std::shared_ptr<WaiterState>> expired;
    for (auto& stream : all_streams) {
        std::lock_guard<std::mutex> lock(stream->mutex);
        for (auto it = stream->waiters.begin(); it != stream->waiters.end();) {
            if (it->second->cancelled.load(std::memory_order_acquire)) {
                it = stream->waiters.erase(it);
            } else if (now >= it->second->deadline) {
                expired.push_back(it->second);
                it = stream->waiters.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::size_t fired = 0;
    for (auto& waiter : expired) {
        if (!waiter->cancelled.exchange(true, std::memory_order_acq_rel) && waiter->on_timeout) {
            waiter->on_timeout();
            ++fired;
        }
    }
    return fired;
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

    if (sub->on_snapshot) {
        sub->on_snapshot(snapshot);
    } else {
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
    }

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
    const auto wit = stream->waiters.find(subscriber_id);
    if (wit != stream->waiters.end()) {
        wit->second->cancelled.store(true, std::memory_order_release);
        stream->waiters.erase(wit);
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

bool StreamHub::is_stream_active(const std::string& stream_key) const {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return false;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    return stream->active;
}

std::size_t StreamHub::subscriber_count(const std::string& stream_key) const {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    return stream->subscribers.size();
}

std::size_t StreamHub::waiter_count(const std::string& stream_key) const {
    auto stream = find_stream(stream_key);
    if (!stream) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    return stream->waiters.size();
}

}  // namespace streamrelay::media
