#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace streamrelay::media {

using PayloadBuffer = std::vector<std::uint8_t>;
using PayloadPtr = std::shared_ptr<const PayloadBuffer>;

enum class Track : std::uint8_t {
    kVideo = 0,
    kAudio = 1,
    kData = 2,
};

enum class Codec : std::uint8_t {
    kUnknown = 0,
    kH264 = 1,
    kAac = 2,
    kMetadata = 3,
};

enum class PacketKind : std::uint8_t {
    kSequenceHeader = 0,
    kMediaFrame = 1,
    kMetadata = 2,
};

struct VideoConfig {
    std::uint8_t nalu_length_size = 4;
    std::vector<std::vector<std::uint8_t>> sps;
    std::vector<std::vector<std::uint8_t>> pps;
    PayloadPtr raw;
};

struct AudioConfig {
    std::uint8_t audio_object_type = 0;
    std::uint8_t sampling_frequency_index = 0;
    std::uint32_t sample_rate = 0;
    std::uint8_t channels = 0;
    PayloadPtr raw;
};

struct MediaPacket {
    Track track = Track::kVideo;
    Codec codec = Codec::kUnknown;
    PacketKind kind = PacketKind::kMediaFrame;
    bool is_idr = false;
    std::uint64_t stream_generation = 0;
    std::uint64_t sequence = 0;
    std::int64_t dts_ms = 0;
    std::int64_t pts_ms = 0;
    std::int32_t cts_ms = 0;
    PayloadPtr payload;

    std::size_t size() const { return payload ? payload->size() : 0; }
};

inline bool payloads_equal(const PayloadPtr& lhs, const PayloadPtr& rhs) {
    if (lhs == rhs) {
        return true;
    }
    if (!lhs || !rhs) {
        return false;
    }
    return *lhs == *rhs;
}

}  // namespace streamrelay::media
