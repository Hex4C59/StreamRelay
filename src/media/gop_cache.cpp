#include "media/gop_cache.hpp"

#include <algorithm>
#include <utility>

namespace streamrelay::media {

GopCache::GopCache(GopCacheConfig config) : config_(config) {}

void GopCache::reset() {
    last_sequence_ = 0;
    has_last_video_dts_ = false;
    last_video_dts_ms_ = 0;
    metadata_.reset();
    video_config_.reset();
    audio_config_.reset();
    completed_gop_.clear();
    current_gop_.clear();
}

bool GopCache::is_ready() const {
    return video_config_.has_value() && current_gop_.has_idr && !current_gop_.packets.empty();
}

std::optional<GopSnapshot> GopCache::snapshot() const {
    if (!is_ready()) {
        return std::nullopt;
    }
    GopSnapshot snap;
    snap.metadata = metadata_;
    snap.video_config = video_config_;
    snap.audio_config = audio_config_;
    snap.packets = current_gop_.packets;
    snap.last_sequence = last_sequence_;
    return snap;
}

std::int64_t GopCache::total_duration_ms() const {
    if (completed_gop_.empty()) {
        return current_gop_.duration_ms();
    }
    if (current_gop_.empty()) {
        return completed_gop_.duration_ms();
    }
    if (current_gop_.end_dts_ms >= completed_gop_.start_dts_ms) {
        return current_gop_.end_dts_ms - completed_gop_.start_dts_ms;
    }
    return completed_gop_.duration_ms() + current_gop_.duration_ms();
}

void GopCache::invalidate_gops() {
    completed_gop_.clear();
    current_gop_.clear();
}

void GopCache::enforce_limits() {
    const auto exceeds_total = [&]() {
        return total_bytes() > config_.max_bytes || total_duration_ms() > config_.max_duration_ms;
    };

    if (exceeds_total() && !completed_gop_.empty()) {
        completed_gop_.clear();
    }
    if (current_gop_.bytes > config_.max_bytes ||
        current_gop_.duration_ms() > config_.max_duration_ms) {
        current_gop_.clear();
    }
}

PushResult GopCache::push(MediaPacket packet) {
    const bool was_ready = is_ready();
    bool invalidated = false;

    packet.sequence = ++last_sequence_;

    if (packet.kind == PacketKind::kMetadata) {
        metadata_ = packet;
        PushResult res;
        res.packet = std::move(packet);
        res.became_ready = !was_ready && is_ready();
        res.cache_invalidated = false;
        return res;
    }

    if (packet.kind == PacketKind::kSequenceHeader) {
        if (packet.track == Track::kVideo) {
            if (video_config_.has_value() &&
                !payloads_equal(video_config_->payload, packet.payload)) {
                invalidate_gops();
                invalidated = true;
            }
            video_config_ = packet;
        } else if (packet.track == Track::kAudio) {
            if (audio_config_.has_value() &&
                !payloads_equal(audio_config_->payload, packet.payload)) {
                invalidate_gops();
                invalidated = true;
            }
            audio_config_ = packet;
        }
        PushResult res;
        res.packet = std::move(packet);
        res.became_ready = !was_ready && is_ready();
        res.cache_invalidated = invalidated;
        return res;
    }

    // Video media frame: detect video timeline discontinuity. Audio packets may
    // lead video briefly and must not invalidate the current video GOP.
    if (packet.track == Track::kVideo) {
        if (has_last_video_dts_) {
            if (packet.dts_ms < last_video_dts_ms_ ||
                (packet.dts_ms - last_video_dts_ms_) > config_.max_timestamp_gap_ms) {
                invalidate_gops();
                invalidated = true;
            }
        }
        has_last_video_dts_ = true;
        last_video_dts_ms_ = packet.dts_ms;
    }

    if (packet.track == Track::kVideo && packet.is_idr) {
        if (current_gop_.has_idr && !current_gop_.packets.empty()) {
            completed_gop_ = std::move(current_gop_);
            current_gop_.clear();
        }
        current_gop_.has_idr = true;
        current_gop_.start_dts_ms = packet.dts_ms;
        current_gop_.end_dts_ms = packet.dts_ms;
        current_gop_.bytes = packet.size();
        current_gop_.packets.push_back(packet);
        enforce_limits();
    } else if (current_gop_.has_idr) {
        current_gop_.end_dts_ms = std::max(current_gop_.end_dts_ms, packet.dts_ms);
        current_gop_.bytes += packet.size();
        current_gop_.packets.push_back(packet);
        enforce_limits();
    }

    PushResult res;
    res.packet = std::move(packet);
    res.became_ready = !was_ready && is_ready();
    res.cache_invalidated = invalidated;
    return res;
}

}  // namespace streamrelay::media
