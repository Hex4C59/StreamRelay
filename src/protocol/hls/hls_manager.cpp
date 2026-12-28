#include "protocol/hls/hls_manager.hpp"

#include "protocol/hls/bitstream.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace streamrelay::hls {
namespace {

constexpr double kMinSegmentDurationSec = 0.001;

}  // namespace

HlsManager::HlsManager(HlsConfig config) : config_(config) {
    if (config_.target_duration_ms <= 0) {
        config_.target_duration_ms = 2000;
    }
    if (config_.window_size == 0) {
        config_.window_size = 1;
    }
    if (config_.max_segment_bytes < kTsPacketSize * 4) {
        config_.max_segment_bytes = kTsPacketSize * 4;
    }
}

HlsManager::StreamState& HlsManager::get_or_create_locked(const std::string& stream_key) {
    return streams_[stream_key];
}

void HlsManager::seal_current_segment_locked(StreamState& state, std::int64_t end_dts_ms) {
    if (!state.in_segment || state.frames_in_segment == 0 || state.muxer.empty()) {
        state.in_segment = false;
        state.frames_in_segment = 0;
        state.muxer.start_segment();
        return;
    }

    auto raw = std::make_shared<std::vector<std::uint8_t>>(state.muxer.take_segment());
    const std::int64_t delta_ms =
        end_dts_ms > state.segment_start_dts_ms ? (end_dts_ms - state.segment_start_dts_ms)
                                                : std::max<std::int64_t>(1, state.last_dts_ms -
                                                                                state.segment_start_dts_ms);
    const double duration_sec = std::max(kMinSegmentDurationSec, static_cast<double>(delta_ms) / 1000.0);

    HlsSegment seg;
    seg.sequence = state.next_sequence++;
    seg.duration_sec = duration_sec;
    seg.discontinuity = state.segment_discontinuity;
    seg.data = raw;

    // Publish segment bytes BEFORE adding to M3U8 window so playlist never points to missing data.
    state.segments_by_seq[seg.sequence] = seg.data;
    state.window.push_back(std::move(seg));
    state.published_segments += 1;

    while (state.window.size() > config_.window_size) {
        const std::uint64_t evicted_seq = state.window.front().sequence;
        state.window.pop_front();
        state.grace_order.push_back(evicted_seq);
    }

    while (state.grace_order.size() > config_.grace_segments) {
        const std::uint64_t expired_seq = state.grace_order.front();
        state.grace_order.pop_front();
        state.segments_by_seq.erase(expired_seq);
    }

    state.in_segment = false;
    state.segment_discontinuity = false;
    state.frames_in_segment = 0;
}

void HlsManager::on_publish_start(const std::string& stream_key, std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = get_or_create_locked(stream_key);
    if (generation < state.active_generation) {
        return;
    }
    if (state.active_generation != 0 && generation != state.active_generation) {
        if (state.in_segment && state.frames_in_segment > 0) {
            seal_current_segment_locked(state, state.last_dts_ms + 33);
        }
        state.next_discontinuity = true;
    }
    state.active_generation = generation;
    state.active = true;
    state.demuxer.reset();
    state.muxer.start_segment();
    state.in_segment = false;
    state.frames_in_segment = 0;
}

void HlsManager::on_publish_stop(const std::string& stream_key, std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = streams_.find(stream_key);
    if (it == streams_.end()) {
        return;
    }
    auto& state = it->second;
    if (generation != state.active_generation) {
        return;
    }
    if (state.in_segment && state.frames_in_segment > 0) {
        seal_current_segment_locked(state, state.last_dts_ms + 33);
    }
    state.active = false;
    state.next_discontinuity = true;
}

std::size_t HlsManager::release_stopped_if(
    const std::function<bool(const std::string&)>& eligible) {
    std::vector<std::pair<std::string, std::uint64_t>> stopped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, state] : streams_) {
            if (!state.active && !state.segments_by_seq.empty())
                stopped.emplace_back(key, state.active_generation);
        }
    }
    std::size_t released = 0;
    for (const auto& [key, generation] : stopped) {
        // Never enter the authorization registry under the HLS lock.
        if (!eligible(key)) continue;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = streams_.find(key);
        if (it == streams_.end()) continue;
        auto& state = it->second;
        if (state.active || state.active_generation != generation || state.segments_by_seq.empty())
            continue;
        state.window.clear();
        state.grace_order.clear();
        state.segments_by_seq.clear();
        state.demuxer.reset();
        state.muxer = TsMuxer{};
        // Preserve next_sequence and the discontinuity flag on a later publish.
        ++released;
    }
    return released;
}

media::DemuxStatus HlsManager::on_video_tag(const std::string& stream_key,
                                            std::uint64_t generation, std::uint32_t ts32,
                                            const std::uint8_t* data, std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = get_or_create_locked(stream_key);
    if (!state.active || generation != state.active_generation) {
        return media::DemuxStatus::kIgnored;
    }
    media::MediaPacket pkt;
    const auto status = state.demuxer.demux_video(ts32, generation, data, size, pkt);
    if (status != media::DemuxStatus::kOk) {
        return status;
    }
    process_packet_locked(state, pkt, state.demuxer.video_config(), state.demuxer.audio_config());
    return media::DemuxStatus::kOk;
}

media::DemuxStatus HlsManager::on_audio_tag(const std::string& stream_key,
                                            std::uint64_t generation, std::uint32_t ts32,
                                            const std::uint8_t* data, std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = get_or_create_locked(stream_key);
    if (!state.active || generation != state.active_generation) {
        return media::DemuxStatus::kIgnored;
    }
    media::MediaPacket pkt;
    const auto status = state.demuxer.demux_audio(ts32, generation, data, size, pkt);
    if (status != media::DemuxStatus::kOk) {
        return status;
    }
    process_packet_locked(state, pkt, state.demuxer.video_config(), state.demuxer.audio_config());
    return media::DemuxStatus::kOk;
}

void HlsManager::on_media_packet(const std::string& stream_key, const media::MediaPacket& packet,
                                 const std::optional<media::VideoConfig>& video_config,
                                 const std::optional<media::AudioConfig>& audio_config) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = get_or_create_locked(stream_key);
    if (state.active_generation == 0) {
        state.active_generation = packet.stream_generation;
        state.active = true;
    } else if (packet.stream_generation != 0 && packet.stream_generation < state.active_generation) {
        return;
    } else if (packet.stream_generation > state.active_generation) {
        if (state.in_segment && state.frames_in_segment > 0) {
            seal_current_segment_locked(state, state.last_dts_ms + 33);
        }
        state.active_generation = packet.stream_generation;
        state.active = true;
        state.next_discontinuity = true;
    }
    process_packet_locked(state, packet, video_config, audio_config);
}

void HlsManager::process_packet_locked(StreamState& state, const media::MediaPacket& packet,
                                       const std::optional<media::VideoConfig>& video_config,
                                       const std::optional<media::AudioConfig>& audio_config) {
    if (packet.kind != media::PacketKind::kMediaFrame || !packet.payload) {
        return;
    }

    if (packet.track == media::Track::kVideo) {
        if (!video_config.has_value()) {
            return;
        }
        if (packet.is_idr) {
            if (state.in_segment &&
                (packet.dts_ms - state.segment_start_dts_ms) >= config_.target_duration_ms) {
                seal_current_segment_locked(state, packet.dts_ms);
            }
            if (!state.in_segment) {
                state.muxer.start_segment();
                state.muxer.write_pat_pmt();
                state.in_segment = true;
                state.segment_discontinuity = state.next_discontinuity;
                state.next_discontinuity = false;
                state.segment_start_dts_ms = packet.dts_ms;
                state.last_dts_ms = packet.dts_ms;
                state.frames_in_segment = 0;
            }
        }
        if (!state.in_segment) {
            return;
        }

        std::vector<std::uint8_t> annexb;
        if (!convert_avcc_to_annexb(packet.payload->data(), packet.payload->size(), *video_config,
                                    /*prepend_sps_pps=*/packet.is_idr, annexb)) {
            return;
        }
        state.muxer.write_video(annexb.data(), annexb.size(), packet.pts_ms, packet.dts_ms,
                                packet.is_idr);
        state.frames_in_segment += 1;
        state.last_dts_ms = std::max(state.last_dts_ms, packet.dts_ms);
    } else if (packet.track == media::Track::kAudio) {
        if (!state.in_segment || !audio_config.has_value()) {
            return;
        }
        std::vector<std::uint8_t> adts;
        if (!wrap_aac_adts(packet.payload->data(), packet.payload->size(), *audio_config, adts)) {
            return;
        }
        state.muxer.write_audio(adts.data(), adts.size(), packet.pts_ms);
        state.frames_in_segment += 1;
        state.last_dts_ms = std::max(state.last_dts_ms, packet.dts_ms);
    } else {
        return;
    }

    if (state.muxer.current_size() > config_.max_segment_bytes) {
        state.muxer.start_segment();
        state.in_segment = false;
        state.frames_in_segment = 0;
        state.next_discontinuity = true;
        state.discarded_oversize_segments += 1;
    }
}

std::optional<std::string> HlsManager::get_playlist(const std::string& stream_key,
                                                    std::string_view segment_prefix,
                                                    std::string_view segment_suffix) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    if (it == streams_.end() || it->second.window.empty()) {
        return std::nullopt;
    }
    const auto& window = it->second.window;

    int target_duration_sec =
        static_cast<int>(std::ceil(static_cast<double>(config_.target_duration_ms) / 1000.0));
    for (const auto& seg : window) {
        const int ceil_dur = static_cast<int>(std::ceil(seg.duration_sec));
        if (ceil_dur > target_duration_sec) {
            target_duration_sec = ceil_dur;
        }
    }
    if (target_duration_sec < 1) {
        target_duration_sec = 1;
    }

    std::string m3u8;
    m3u8.reserve(128 + window.size() * 64);
    m3u8.append("#EXTM3U\n");
    m3u8.append("#EXT-X-VERSION:3\n");
    m3u8.append("#EXT-X-TARGETDURATION:" + std::to_string(target_duration_sec) + "\n");
    m3u8.append("#EXT-X-MEDIA-SEQUENCE:" + std::to_string(window.front().sequence) + "\n");

    for (const auto& seg : window) {
        if (seg.discontinuity) {
            m3u8.append("#EXT-X-DISCONTINUITY\n");
        }
        char line[64];
        const int n = std::snprintf(line, sizeof(line), "#EXTINF:%.3f,\n", seg.duration_sec);
        m3u8.append(line, static_cast<std::size_t>(n));
        m3u8.append(segment_prefix.data(), segment_prefix.size());
        m3u8.append(std::to_string(seg.sequence));
        m3u8.append(".ts");
        m3u8.append(segment_suffix.data(), segment_suffix.size());
        m3u8.append("\n");
    }
    return m3u8;
}

std::shared_ptr<const std::vector<std::uint8_t>> HlsManager::get_segment(
    const std::string& stream_key, std::uint64_t sequence) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    if (it == streams_.end()) {
        return nullptr;
    }
    const auto seg_it = it->second.segments_by_seq.find(sequence);
    if (seg_it == it->second.segments_by_seq.end()) {
        return nullptr;
    }
    return seg_it->second;
}

std::optional<HlsStreamStats> HlsManager::stream_stats(const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    if (it == streams_.end()) {
        return std::nullopt;
    }
    HlsStreamStats stats;
    stats.published_segments = it->second.published_segments;
    stats.discarded_oversize_segments = it->second.discarded_oversize_segments;
    stats.current_media_sequence =
        it->second.window.empty() ? 0 : it->second.window.front().sequence;
    stats.window_count = it->second.window.size();
    stats.retained_segments = it->second.segments_by_seq.size();
    return stats;
}

}  // namespace streamrelay::hls
