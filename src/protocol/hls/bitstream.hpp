#pragma once

#include "media/packet.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace streamrelay::hls {

// Converts an FLV AVC NALU video tag payload (5-byte AVC header + length-prefixed NALUs)
// to H.264 Annex B byte stream (4-byte 0x00000001 start codes). When `prepend_sps_pps` is true,
// prepends all SPS and PPS from `config` before the frame NALUs.
// The input buffer is never modified.
bool convert_avcc_to_annexb(const std::uint8_t* flv_video_data, std::size_t size,
                            const media::VideoConfig& config, bool prepend_sps_pps,
                            std::vector<std::uint8_t>& out);

// Wraps an FLV raw AAC audio tag payload (2-byte AAC header + raw frame) with a 7-byte ADTS header.
// The input buffer is never modified.
bool wrap_aac_adts(const std::uint8_t* flv_audio_data, std::size_t size,
                   const media::AudioConfig& config, std::vector<std::uint8_t>& out);

}  // namespace streamrelay::hls
