#include "protocol/hls/bitstream.hpp"

#include <array>

namespace streamrelay::hls {
namespace {

constexpr std::uint8_t kFlvCodecAvc = 7;
constexpr std::uint8_t kAvcPacketNalu = 1;
constexpr std::uint8_t kFlvSoundAac = 10;
constexpr std::uint8_t kAacPacketRaw = 1;

constexpr std::array<std::uint8_t, 4> kStartCode4 = {0x00, 0x00, 0x00, 0x01};

std::uint32_t read_nalu_length(const std::uint8_t* ptr, std::uint8_t length_size) {
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < length_size; ++i) {
        value = (value << 8) | static_cast<std::uint32_t>(ptr[i]);
    }
    return value;
}

void append_start_code(std::vector<std::uint8_t>& out) {
    out.insert(out.end(), kStartCode4.begin(), kStartCode4.end());
}

}  // namespace

bool convert_avcc_to_annexb(const std::uint8_t* flv_video_data, std::size_t size,
                            const media::VideoConfig& config, bool prepend_sps_pps,
                            std::vector<std::uint8_t>& out) {
    out.clear();
    if (flv_video_data == nullptr || size < 5) {
        return false;
    }
    if ((flv_video_data[0] & 0x0Fu) != kFlvCodecAvc || flv_video_data[1] != kAvcPacketNalu) {
        return false;
    }
    const std::uint8_t len_size = config.nalu_length_size;
    if (len_size != 1 && len_size != 2 && len_size != 4) {
        return false;
    }
    if (prepend_sps_pps && (config.sps.empty() || config.pps.empty())) {
        return false;
    }

    // First pass: validate all NALU boundaries before committing output.
    std::size_t pos = 5;
    std::size_t nalu_count = 0;
    std::size_t total_nalu_bytes = 0;
    while (pos < size) {
        if (size - pos < len_size) {
            return false;
        }
        const std::uint32_t nalu_len = read_nalu_length(flv_video_data + pos, len_size);
        pos += len_size;
        if (nalu_len == 0 || size - pos < nalu_len) {
            return false;
        }
        total_nalu_bytes += 4u + nalu_len;
        pos += nalu_len;
        ++nalu_count;
    }
    if (nalu_count == 0) {
        return false;
    }

    std::size_t config_bytes = 0;
    if (prepend_sps_pps) {
        for (const auto& sps : config.sps) {
            config_bytes += 4u + sps.size();
        }
        for (const auto& pps : config.pps) {
            config_bytes += 4u + pps.size();
        }
    }
    out.reserve(config_bytes + total_nalu_bytes);

    if (prepend_sps_pps) {
        for (const auto& sps : config.sps) {
            append_start_code(out);
            out.insert(out.end(), sps.begin(), sps.end());
        }
        for (const auto& pps : config.pps) {
            append_start_code(out);
            out.insert(out.end(), pps.begin(), pps.end());
        }
    }

    pos = 5;
    while (pos < size) {
        const std::uint32_t nalu_len = read_nalu_length(flv_video_data + pos, len_size);
        pos += len_size;
        append_start_code(out);
        out.insert(out.end(), flv_video_data + pos, flv_video_data + pos + nalu_len);
        pos += nalu_len;
    }
    return true;
}

bool wrap_aac_adts(const std::uint8_t* flv_audio_data, std::size_t size,
                   const media::AudioConfig& config, std::vector<std::uint8_t>& out) {
    out.clear();
    if (flv_audio_data == nullptr || size < 3) {
        return false;
    }
    const std::uint8_t sound_format = (flv_audio_data[0] >> 4) & 0x0Fu;
    if (sound_format != kFlvSoundAac || flv_audio_data[1] != kAacPacketRaw) {
        return false;
    }
    if (config.audio_object_type == 0 || config.audio_object_type > 4) {
        return false;
    }
    if (config.sampling_frequency_index >= 13) {
        return false;
    }
    if (config.channels == 0 || config.channels > 7) {
        return false;
    }

    const std::size_t raw_size = size - 2;
    const std::size_t frame_length = 7u + raw_size;
    if (frame_length > 0x1FFFu) {
        return false;
    }

    const std::uint8_t profile = static_cast<std::uint8_t>((config.audio_object_type - 1u) & 0x03u);
    const std::uint8_t freq_idx = static_cast<std::uint8_t>(config.sampling_frequency_index & 0x0Fu);
    const std::uint8_t channels = static_cast<std::uint8_t>(config.channels & 0x07u);

    out.reserve(frame_length);
    out.push_back(0xFFu);
    out.push_back(0xF1u);  // MPEG-4 (ID=0), layer=00, protection_absent=1
    out.push_back(static_cast<std::uint8_t>((profile << 6) | (freq_idx << 2) |
                                            ((channels >> 2) & 0x01u)));
    out.push_back(static_cast<std::uint8_t>(((channels & 0x03u) << 6) |
                                            ((frame_length >> 11) & 0x03u)));
    out.push_back(static_cast<std::uint8_t>((frame_length >> 3) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(((frame_length & 0x07u) << 5) | 0x1Fu));
    out.push_back(0xFCu);
    out.insert(out.end(), flv_audio_data + 2, flv_audio_data + size);
    return true;
}

}  // namespace streamrelay::hls
