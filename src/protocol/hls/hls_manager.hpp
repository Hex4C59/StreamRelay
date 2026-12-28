#pragma once

#include "media/codec.hpp"
#include "media/packet.hpp"
#include "protocol/hls/ts_muxer.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace streamrelay::hls {

struct HlsConfig {
    std::int64_t target_duration_ms = 2000;
    std::size_t window_size = 5;
    std::size_t grace_segments = 3;
    std::size_t max_segment_bytes = 8u * 1024u * 1024u;
};

struct HlsSegment {
    std::uint64_t sequence = 0;
    double duration_sec = 0.0;
    bool discontinuity = false;
    std::shared_ptr<const std::vector<std::uint8_t>> data;
};

struct HlsStreamStats {
    std::uint64_t published_segments = 0;
    std::uint64_t discarded_oversize_segments = 0;
    std::uint64_t current_media_sequence = 0;
    std::size_t window_count = 0;
    std::size_t retained_segments = 0;
};

// Manages per-stream MPEG-TS memory segmentation, atomic M3U8 snapshots, sliding window eviction,
// and grace retention for in-flight HTTP downloads.
class HlsManager {
public:
    explicit HlsManager(HlsConfig config = {});

    void on_publish_start(const std::string& stream_key, std::uint64_t generation);
    void on_publish_stop(const std::string& stream_key, std::uint64_t generation);

    // Only releases payloads from stopped generations selected by the caller.
    // Existing readers own immutable shared data independently of the window.
    std::size_t release_stopped_if(const std::function<bool(const std::string&)>& eligible);

    media::DemuxStatus on_video_tag(const std::string& stream_key, std::uint64_t generation,
                                    std::uint32_t ts32, const std::uint8_t* data, std::size_t size);
    media::DemuxStatus on_audio_tag(const std::string& stream_key, std::uint64_t generation,
                                    std::uint32_t ts32, const std::uint8_t* data, std::size_t size);

    // Direct packet ingestion helper (used internally and by unit tests).
    void on_media_packet(const std::string& stream_key, const media::MediaPacket& packet,
                         const std::optional<media::VideoConfig>& video_config,
                         const std::optional<media::AudioConfig>& audio_config);

    // Renders the latest published M3U8 playlist snapshot for `stream_key`.
    // `segment_prefix` is prepended to "<seq>.ts" (e.g. "demo/" for /live/demo.m3u8, "" for /live/demo/index.m3u8).
    std::optional<std::string> get_playlist(const std::string& stream_key,
                                            std::string_view segment_prefix = {},
                                            std::string_view segment_suffix = {}) const;

    // Returns an immutable shared_ptr to the published TS segment if present in window or grace pool.
    std::shared_ptr<const std::vector<std::uint8_t>> get_segment(const std::string& stream_key,
                                                                 std::uint64_t sequence) const;

    std::optional<HlsStreamStats> stream_stats(const std::string& stream_key) const;

private:
    struct StreamState {
        std::uint64_t active_generation = 0;
        bool active = false;
        media::MediaDemuxer demuxer;
        TsMuxer muxer;

        bool in_segment = false;
        bool segment_discontinuity = false;
        bool next_discontinuity = false;
        std::int64_t segment_start_dts_ms = 0;
        std::int64_t last_dts_ms = 0;
        std::size_t frames_in_segment = 0;

        std::uint64_t next_sequence = 1;
        std::deque<HlsSegment> window;
        std::deque<std::uint64_t> grace_order;
        std::unordered_map<std::uint64_t, std::shared_ptr<const std::vector<std::uint8_t>>>
            segments_by_seq;

        std::uint64_t published_segments = 0;
        std::uint64_t discarded_oversize_segments = 0;
    };

    StreamState& get_or_create_locked(const std::string& stream_key);
    void seal_current_segment_locked(StreamState& state, std::int64_t end_dts_ms);
    void process_packet_locked(StreamState& state, const media::MediaPacket& packet,
                               const std::optional<media::VideoConfig>& video_config,
                               const std::optional<media::AudioConfig>& audio_config);

    HlsConfig config_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, StreamState> streams_;
};

}  // namespace streamrelay::hls
