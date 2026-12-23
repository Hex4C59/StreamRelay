#pragma once

#include "media/packet.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace streamrelay::media {

struct SlowReaderConfig {
    std::size_t low_watermark_bytes = 128u * 1024u;
    std::size_t high_watermark_bytes = 512u * 1024u;
    std::size_t hard_limit_bytes = 2u * 1024u * 1024u;
    std::chrono::milliseconds max_wait_idr{10000};
};

enum class SlowReaderState : std::uint8_t {
    kNormal = 0,
    kWaitingIdr = 1,
    kDisconnect = 2,
};

enum class SlowReaderDisconnectReason : std::uint8_t {
    kNone = 0,
    kHardLimit = 1,
    kIdrTimeout = 2,
};

struct SlowReaderDecision {
    bool disconnect = false;
    SlowReaderDisconnectReason disconnect_reason = SlowReaderDisconnectReason::kNone;
    bool drop_pending_units = false;
    bool send_packet = false;
    bool resend_video_config = false;
    bool resend_audio_config = false;
    std::int64_t config_dts_ms = 0;
    std::int64_t output_dts_ms = 0;
};

struct SlowReaderStats {
    std::uint64_t skip_gop_count = 0;
    std::uint64_t dropped_packets = 0;
    std::uint64_t recovered_count = 0;
    std::uint64_t dropped_stale_audio = 0;
};

// Per-subscriber slow-reader recovery policy owned exclusively by the subscriber's worker thread.
class SlowReaderPolicy {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit SlowReaderPolicy(SlowReaderConfig config = {});

    SlowReaderDecision on_packet(const MediaPacket& packet, std::size_t queued_bytes,
                                 TimePoint now = Clock::now());

    // Checks whether an idle wait in kWaitingIdr has exceeded max_wait_idr.
    SlowReaderDisconnectReason check_timeout(TimePoint now = Clock::now());

    SlowReaderState state() const noexcept { return state_; }
    const SlowReaderStats& stats() const noexcept { return stats_; }
    const std::optional<MediaPacket>& latest_video_config() const noexcept {
        return latest_video_config_;
    }
    const std::optional<MediaPacket>& latest_audio_config() const noexcept {
        return latest_audio_config_;
    }

private:
    std::int64_t advance_monotonic_dts(std::int64_t candidate_dts_ms);

    SlowReaderConfig config_;
    SlowReaderState state_ = SlowReaderState::kNormal;
    TimePoint wait_idr_since_{};
    std::optional<MediaPacket> latest_video_config_;
    std::optional<MediaPacket> latest_audio_config_;
    bool has_output_dts_ = false;
    std::int64_t last_output_dts_ms_ = 0;
    bool has_audio_floor_ = false;
    std::int64_t audio_floor_dts_ms_ = 0;
    SlowReaderStats stats_{};
};

const char* slow_reader_disconnect_reason_name(SlowReaderDisconnectReason reason);

}  // namespace streamrelay::media
