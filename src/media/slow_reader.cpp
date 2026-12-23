#include "media/slow_reader.hpp"

namespace streamrelay::media {

SlowReaderPolicy::SlowReaderPolicy(SlowReaderConfig config) : config_(config) {}

std::int64_t SlowReaderPolicy::advance_monotonic_dts(std::int64_t candidate_dts_ms) {
    if (!has_output_dts_) {
        has_output_dts_ = true;
        last_output_dts_ms_ = candidate_dts_ms;
        return last_output_dts_ms_;
    }
    if (candidate_dts_ms > last_output_dts_ms_) {
        last_output_dts_ms_ = candidate_dts_ms;
    }
    return last_output_dts_ms_;
}

SlowReaderDisconnectReason SlowReaderPolicy::check_timeout(TimePoint now) {
    if (state_ == SlowReaderState::kWaitingIdr &&
        (now - wait_idr_since_) >= config_.max_wait_idr) {
        state_ = SlowReaderState::kDisconnect;
        return SlowReaderDisconnectReason::kIdrTimeout;
    }
    return SlowReaderDisconnectReason::kNone;
}

SlowReaderDecision SlowReaderPolicy::on_packet(const MediaPacket& packet,
                                               std::size_t queued_bytes,
                                               TimePoint now) {
    SlowReaderDecision decision;
    if (state_ == SlowReaderState::kDisconnect) {
        decision.disconnect = true;
        decision.disconnect_reason = SlowReaderDisconnectReason::kHardLimit;
        return decision;
    }

    // Track latest codec sequence headers regardless of current recovery state.
    if (packet.kind == PacketKind::kSequenceHeader) {
        if (packet.track == Track::kVideo) {
            latest_video_config_ = packet;
        } else if (packet.track == Track::kAudio) {
            latest_audio_config_ = packet;
        }
    }

    if (queued_bytes > config_.hard_limit_bytes) {
        state_ = SlowReaderState::kDisconnect;
        decision.disconnect = true;
        decision.disconnect_reason = SlowReaderDisconnectReason::kHardLimit;
        return decision;
    }

    if (state_ == SlowReaderState::kNormal) {
        if (packet.kind == PacketKind::kSequenceHeader || packet.kind == PacketKind::kMetadata) {
            decision.send_packet = true;
            decision.output_dts_ms = advance_monotonic_dts(packet.dts_ms);
            return decision;
        }

        if (queued_bytes > config_.high_watermark_bytes) {
            state_ = SlowReaderState::kWaitingIdr;
            wait_idr_since_ = now;
            stats_.skip_gop_count += 1;
            stats_.dropped_packets += 1;
            decision.drop_pending_units = true;
            decision.send_packet = false;
            return decision;
        }

        if (packet.track == Track::kAudio && has_audio_floor_ &&
            packet.dts_ms < audio_floor_dts_ms_) {
            stats_.dropped_stale_audio += 1;
            decision.send_packet = false;
            return decision;
        }

        decision.send_packet = true;
        decision.output_dts_ms = advance_monotonic_dts(packet.dts_ms);
        return decision;
    }

    // state_ == SlowReaderState::kWaitingIdr
    if ((now - wait_idr_since_) >= config_.max_wait_idr) {
        state_ = SlowReaderState::kDisconnect;
        decision.disconnect = true;
        decision.disconnect_reason = SlowReaderDisconnectReason::kIdrTimeout;
        return decision;
    }

    if (packet.kind == PacketKind::kSequenceHeader || packet.kind == PacketKind::kMetadata) {
        // Cached above; will be re-emitted atomically upon IDR recovery.
        decision.send_packet = false;
        return decision;
    }

    if (packet.track == Track::kVideo && packet.kind == PacketKind::kMediaFrame && packet.is_idr &&
        queued_bytes <= config_.low_watermark_bytes) {
        state_ = SlowReaderState::kNormal;
        stats_.recovered_count += 1;
        const std::int64_t resume_dts = advance_monotonic_dts(packet.dts_ms);
        has_audio_floor_ = true;
        audio_floor_dts_ms_ = packet.dts_ms;

        decision.send_packet = true;
        decision.resend_video_config = latest_video_config_.has_value();
        decision.resend_audio_config = latest_audio_config_.has_value();
        decision.config_dts_ms = resume_dts;
        decision.output_dts_ms = resume_dts;
        return decision;
    }

    stats_.dropped_packets += 1;
    decision.send_packet = false;
    return decision;
}

const char* slow_reader_disconnect_reason_name(SlowReaderDisconnectReason reason) {
    switch (reason) {
        case SlowReaderDisconnectReason::kHardLimit:
            return "slow_reader_hard_limit";
        case SlowReaderDisconnectReason::kIdrTimeout:
            return "slow_reader_idr_timeout";
        case SlowReaderDisconnectReason::kNone:
        default:
            return "none";
    }
}

}  // namespace streamrelay::media
