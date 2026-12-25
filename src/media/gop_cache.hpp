#pragma once

#include "media/packet.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace streamrelay::media {

struct GopCacheConfig {
    std::size_t max_bytes = 16u * 1024u * 1024u;
    std::int64_t max_duration_ms = 10000;
    std::int64_t max_timestamp_gap_ms = 10000;
};

struct GopGroup {
    bool has_idr = false;
    std::int64_t start_dts_ms = 0;
    std::int64_t end_dts_ms = 0;
    std::size_t bytes = 0;
    std::vector<MediaPacket> packets;

    std::int64_t duration_ms() const {
        if (packets.empty() || end_dts_ms < start_dts_ms) {
            return 0;
        }
        return end_dts_ms - start_dts_ms;
    }

    bool empty() const { return packets.empty(); }

    void clear() {
        has_idr = false;
        start_dts_ms = 0;
        end_dts_ms = 0;
        bytes = 0;
        packets.clear();
    }
};

struct GopSnapshot {
    std::optional<MediaPacket> metadata;
    std::optional<MediaPacket> video_config;
    std::optional<MediaPacket> audio_config;
    std::vector<MediaPacket> packets;
    std::uint64_t last_sequence = 0;
};

struct PushResult {
    MediaPacket packet;
    bool became_ready = false;
    bool cache_invalidated = false;
};

class GopCache {
public:
    explicit GopCache(GopCacheConfig config = {});

    PushResult push(MediaPacket packet);
    void reset();

    bool is_ready() const;
    std::optional<GopSnapshot> snapshot() const;

    const std::optional<MediaPacket>& metadata() const { return metadata_; }
    const std::optional<MediaPacket>& video_config() const { return video_config_; }
    const std::optional<MediaPacket>& audio_config() const { return audio_config_; }
    const GopGroup& completed_gop() const { return completed_gop_; }
    const GopGroup& current_gop() const { return current_gop_; }
    std::size_t total_bytes() const { return completed_gop_.bytes + current_gop_.bytes; }
    std::uint64_t last_sequence() const { return last_sequence_; }

private:
    std::int64_t total_duration_ms() const;
    void invalidate_gops();
    void enforce_limits();

    GopCacheConfig config_;
    std::uint64_t last_sequence_ = 0;
    bool has_last_video_dts_ = false;
    std::int64_t last_video_dts_ms_ = 0;

    std::optional<MediaPacket> metadata_;
    std::optional<MediaPacket> video_config_;
    std::optional<MediaPacket> audio_config_;
    GopGroup completed_gop_;
    GopGroup current_gop_;
};

}  // namespace streamrelay::media
