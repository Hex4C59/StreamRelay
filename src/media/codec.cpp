#include "media/codec.hpp"

#include <array>
#include <utility>

namespace streamrelay::media {
namespace {

constexpr std::uint8_t kFlvCodecAvc = 7;
constexpr std::uint8_t kFlvSoundAac = 10;

constexpr std::uint8_t kAvcPacketSequenceHeader = 0;
constexpr std::uint8_t kAvcPacketNalu = 1;
constexpr std::uint8_t kAvcPacketEndOfSequence = 2;

constexpr std::uint8_t kAacPacketSequenceHeader = 0;
constexpr std::uint8_t kAacPacketRaw = 1;

constexpr std::uint8_t kH264NaluTypeIdr = 5;

constexpr std::array<std::uint32_t, 13> kAacSampleRates = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025, 8000, 7350,
};

PayloadPtr make_payload(const std::uint8_t* data, std::size_t size,
                        const std::shared_ptr<PayloadPool>& pool) {
    if (pool) {
        return pool->allocate_copy(data, size);
    }
    return std::make_shared<PayloadBuffer>(data, data + size);
}

std::uint16_t read_be16(const std::uint8_t* ptr) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(ptr[0]) << 8) |
                                      static_cast<std::uint16_t>(ptr[1]));
}

std::uint32_t read_be24(const std::uint8_t* ptr) {
    return (static_cast<std::uint32_t>(ptr[0]) << 16) |
           (static_cast<std::uint32_t>(ptr[1]) << 8) |
           static_cast<std::uint32_t>(ptr[2]);
}

std::int32_t read_signed_be24(const std::uint8_t* ptr) {
    std::uint32_t raw = read_be24(ptr);
    if ((raw & 0x800000u) != 0u) {
        raw |= 0xFF000000u;
    }
    return static_cast<std::int32_t>(raw);
}

std::uint32_t read_nalu_length(const std::uint8_t* ptr, std::uint8_t length_size) {
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < length_size; ++i) {
        value = (value << 8) | static_cast<std::uint32_t>(ptr[i]);
    }
    return value;
}

}  // namespace

std::int64_t TimestampUnwrapper::unwrap(std::uint32_t ts32) {
    if (!initialized_) {
        initialized_ = true;
        last_ts32_ = ts32;
        last_unwrapped_ = static_cast<std::int64_t>(ts32);
        return last_unwrapped_;
    }
    const std::int32_t delta = static_cast<std::int32_t>(ts32 - last_ts32_);
    last_ts32_ = ts32;
    last_unwrapped_ += static_cast<std::int64_t>(delta);
    return last_unwrapped_;
}

void TimestampUnwrapper::reset() {
    initialized_ = false;
    last_ts32_ = 0;
    last_unwrapped_ = 0;
}

bool parse_avc_decoder_config(const std::uint8_t* data, std::size_t size, VideoConfig& out,
                              const std::shared_ptr<PayloadPool>& pool) {
    if (data == nullptr || size < 12) {
        return false;
    }
    const std::uint8_t codec_id = data[0] & 0x0Fu;
    if (codec_id != kFlvCodecAvc || data[1] != kAvcPacketSequenceHeader) {
        return false;
    }

    // AVCDecoderConfigurationRecord starts at byte 5.
    std::size_t pos = 5;
    if (data[pos] != 1) {  // configurationVersion must be 1
        return false;
    }
    const std::uint8_t length_size = static_cast<std::uint8_t>((data[pos + 4] & 0x03u) + 1u);
    if (length_size != 1 && length_size != 2 && length_size != 4) {
        return false;
    }

    const std::uint8_t num_sps = data[pos + 5] & 0x1Fu;
    pos += 6;

    VideoConfig parsed;
    parsed.nalu_length_size = length_size;
    parsed.sps.reserve(num_sps);
    for (std::uint8_t i = 0; i < num_sps; ++i) {
        if (size - pos < 2) {
            return false;
        }
        const std::uint16_t sps_len = read_be16(data + pos);
        pos += 2;
        if (sps_len == 0 || size - pos < sps_len) {
            return false;
        }
        parsed.sps.emplace_back(data + pos, data + pos + sps_len);
        pos += sps_len;
    }

    if (size - pos < 1) {
        return false;
    }
    const std::uint8_t num_pps = data[pos++];
    parsed.pps.reserve(num_pps);
    for (std::uint8_t i = 0; i < num_pps; ++i) {
        if (size - pos < 2) {
            return false;
        }
        const std::uint16_t pps_len = read_be16(data + pos);
        pos += 2;
        if (pps_len == 0 || size - pos < pps_len) {
            return false;
        }
        parsed.pps.emplace_back(data + pos, data + pos + pps_len);
        pos += pps_len;
    }

    if (parsed.sps.empty() || parsed.pps.empty()) {
        return false;
    }

    parsed.raw = make_payload(data, size, pool);
    if (!parsed.raw) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool parse_aac_audio_config(const std::uint8_t* data, std::size_t size, AudioConfig& out,
                            const std::shared_ptr<PayloadPool>& pool) {
    if (data == nullptr || size < 4) {
        return false;
    }
    const std::uint8_t sound_format = (data[0] >> 4) & 0x0Fu;
    if (sound_format != kFlvSoundAac || data[1] != kAacPacketSequenceHeader) {
        return false;
    }

    const std::uint8_t* asc = data + 2;
    const std::size_t asc_size = size - 2;
    const std::uint8_t object_type = static_cast<std::uint8_t>((asc[0] >> 3) & 0x1Fu);
    if (object_type == 0 || object_type == 31) {
        return false;
    }

    const std::uint8_t freq_index =
        static_cast<std::uint8_t>(((asc[0] & 0x07u) << 1) | ((asc[1] >> 7) & 0x01u));

    std::uint32_t sample_rate = 0;
    std::uint8_t channels = 0;
    if (freq_index < kAacSampleRates.size()) {
        sample_rate = kAacSampleRates[freq_index];
        channels = static_cast<std::uint8_t>((asc[1] >> 3) & 0x0Fu);
    } else if (freq_index == 0x0Fu) {
        if (asc_size < 5) {
            return false;
        }
        // 24-bit explicit samplingFrequency spans bit 9..32 (asc[1] low 7 bits, asc[2], asc[3], asc[4] top 1 bit).
        sample_rate = (static_cast<std::uint32_t>(asc[1] & 0x7Fu) << 17) |
                      (static_cast<std::uint32_t>(asc[2]) << 9) |
                      (static_cast<std::uint32_t>(asc[3]) << 1) |
                      static_cast<std::uint32_t>((asc[4] >> 7) & 0x01u);
        if (sample_rate == 0) {
            return false;
        }
        channels = static_cast<std::uint8_t>((asc[4] >> 3) & 0x0Fu);
    } else {
        return false;
    }

    if (channels == 0 || channels > 7) {
        return false;
    }

    AudioConfig parsed;
    parsed.audio_object_type = object_type;
    parsed.sampling_frequency_index = freq_index;
    parsed.sample_rate = sample_rate;
    parsed.channels = channels;
    parsed.raw = make_payload(data, size, pool);
    if (!parsed.raw) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

MediaDemuxer::MediaDemuxer(std::shared_ptr<PayloadPool> pool) : pool_(std::move(pool)) {}

DemuxStatus MediaDemuxer::demux_video(std::uint32_t ts32, std::uint64_t generation,
                                      const std::uint8_t* data, std::size_t size,
                                      MediaPacket& out) {
    if (data == nullptr || size < 5) {
        return DemuxStatus::kError;
    }
    const std::uint8_t codec_id = data[0] & 0x0Fu;
    if (codec_id != kFlvCodecAvc) {
        return DemuxStatus::kError;
    }
    const std::uint8_t avc_type = data[1];
    const std::int32_t cts_ms = read_signed_be24(data + 2);

    if (avc_type == kAvcPacketEndOfSequence) {
        return DemuxStatus::kIgnored;
    }

    if (avc_type == kAvcPacketSequenceHeader) {
        VideoConfig cfg;
        if (!parse_avc_decoder_config(data, size, cfg, pool_)) {
            return DemuxStatus::kError;
        }
        const std::int64_t dts_ms = static_cast<std::int64_t>(ts32);
        video_config_ = cfg;

        MediaPacket pkt;
        pkt.track = Track::kVideo;
        pkt.codec = Codec::kH264;
        pkt.kind = PacketKind::kSequenceHeader;
        pkt.is_idr = false;
        pkt.stream_generation = generation;
        pkt.dts_ms = dts_ms;
        pkt.cts_ms = 0;
        pkt.pts_ms = dts_ms;
        pkt.payload = cfg.raw;
        out = std::move(pkt);
        return DemuxStatus::kOk;
    }

    if (avc_type != kAvcPacketNalu) {
        return DemuxStatus::kError;
    }
    if (!video_config_.has_value()) {
        return DemuxStatus::kError;
    }

    const std::uint8_t len_size = video_config_->nalu_length_size;
    std::size_t pos = 5;
    std::size_t nalu_count = 0;
    bool has_idr = false;
    while (pos < size) {
        if (size - pos < len_size) {
            return DemuxStatus::kError;
        }
        const std::uint32_t nalu_len = read_nalu_length(data + pos, len_size);
        pos += len_size;
        if (nalu_len == 0 || size - pos < nalu_len) {
            return DemuxStatus::kError;
        }
        const std::uint8_t nalu_type = data[pos] & 0x1Fu;
        if (nalu_type == kH264NaluTypeIdr) {
            has_idr = true;
        }
        pos += nalu_len;
        ++nalu_count;
    }
    if (nalu_count == 0) {
        return DemuxStatus::kError;
    }

    PayloadPtr payload = make_payload(data, size, pool_);
    if (!payload) {
        return DemuxStatus::kError;
    }

    const std::int64_t dts_ms = timestamp_unwrapper_.unwrap(ts32);
    MediaPacket pkt;
    pkt.track = Track::kVideo;
    pkt.codec = Codec::kH264;
    pkt.kind = PacketKind::kMediaFrame;
    pkt.is_idr = has_idr;
    pkt.stream_generation = generation;
    pkt.dts_ms = dts_ms;
    pkt.cts_ms = cts_ms;
    pkt.pts_ms = dts_ms + static_cast<std::int64_t>(cts_ms);
    pkt.payload = std::move(payload);
    out = std::move(pkt);
    return DemuxStatus::kOk;
}

DemuxStatus MediaDemuxer::demux_audio(std::uint32_t ts32, std::uint64_t generation,
                                      const std::uint8_t* data, std::size_t size,
                                      MediaPacket& out) {
    if (data == nullptr || size < 2) {
        return DemuxStatus::kError;
    }
    const std::uint8_t sound_format = (data[0] >> 4) & 0x0Fu;
    if (sound_format != kFlvSoundAac) {
        return DemuxStatus::kError;
    }
    const std::uint8_t aac_type = data[1];

    if (aac_type == kAacPacketSequenceHeader) {
        AudioConfig cfg;
        if (!parse_aac_audio_config(data, size, cfg, pool_)) {
            return DemuxStatus::kError;
        }
        const std::int64_t dts_ms = static_cast<std::int64_t>(ts32);
        audio_config_ = cfg;

        MediaPacket pkt;
        pkt.track = Track::kAudio;
        pkt.codec = Codec::kAac;
        pkt.kind = PacketKind::kSequenceHeader;
        pkt.is_idr = false;
        pkt.stream_generation = generation;
        pkt.dts_ms = dts_ms;
        pkt.cts_ms = 0;
        pkt.pts_ms = dts_ms;
        pkt.payload = cfg.raw;
        out = std::move(pkt);
        return DemuxStatus::kOk;
    }

    if (aac_type != kAacPacketRaw || size < 3) {
        return DemuxStatus::kError;
    }

    PayloadPtr payload = make_payload(data, size, pool_);
    if (!payload) {
        return DemuxStatus::kError;
    }

    const std::int64_t dts_ms = timestamp_unwrapper_.unwrap(ts32);
    MediaPacket pkt;
    pkt.track = Track::kAudio;
    pkt.codec = Codec::kAac;
    pkt.kind = PacketKind::kMediaFrame;
    pkt.is_idr = false;
    pkt.stream_generation = generation;
    pkt.dts_ms = dts_ms;
    pkt.cts_ms = 0;
    pkt.pts_ms = dts_ms;
    pkt.payload = std::move(payload);
    out = std::move(pkt);
    return DemuxStatus::kOk;
}

DemuxStatus MediaDemuxer::demux_metadata(std::uint32_t ts32, std::uint64_t generation,
                                         const std::uint8_t* data, std::size_t size,
                                         MediaPacket& out) {
    if (data == nullptr || size == 0) {
        return DemuxStatus::kError;
    }
    PayloadPtr payload = make_payload(data, size, pool_);
    if (!payload) {
        return DemuxStatus::kError;
    }
    const std::int64_t dts_ms = static_cast<std::int64_t>(ts32);
    MediaPacket pkt;
    pkt.track = Track::kData;
    pkt.codec = Codec::kMetadata;
    pkt.kind = PacketKind::kMetadata;
    pkt.is_idr = false;
    pkt.stream_generation = generation;
    pkt.dts_ms = dts_ms;
    pkt.cts_ms = 0;
    pkt.pts_ms = dts_ms;
    pkt.payload = std::move(payload);
    out = std::move(pkt);
    return DemuxStatus::kOk;
}

void MediaDemuxer::reset() {
    timestamp_unwrapper_.reset();
    video_config_.reset();
    audio_config_.reset();
}

}  // namespace streamrelay::media
