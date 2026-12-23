#pragma once

#include "media/packet.hpp"
#include "media/payload_pool.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace streamrelay::media {

enum class DemuxStatus : std::uint8_t {
    kOk = 0,
    kIgnored = 1,
    kError = 2,
};

class TimestampUnwrapper {
public:
    std::int64_t unwrap(std::uint32_t ts32);
    void reset();

private:
    bool initialized_ = false;
    std::uint32_t last_ts32_ = 0;
    std::int64_t last_unwrapped_ = 0;
};

bool parse_avc_decoder_config(const std::uint8_t* data, std::size_t size, VideoConfig& out,
                              const std::shared_ptr<PayloadPool>& pool = nullptr);
bool parse_aac_audio_config(const std::uint8_t* data, std::size_t size, AudioConfig& out,
                            const std::shared_ptr<PayloadPool>& pool = nullptr);

class MediaDemuxer {
public:
    explicit MediaDemuxer(std::shared_ptr<PayloadPool> pool = nullptr);

    DemuxStatus demux_video(std::uint32_t ts32, std::uint64_t generation,
                            const std::uint8_t* data, std::size_t size, MediaPacket& out);
    DemuxStatus demux_audio(std::uint32_t ts32, std::uint64_t generation,
                            const std::uint8_t* data, std::size_t size, MediaPacket& out);
    DemuxStatus demux_metadata(std::uint32_t ts32, std::uint64_t generation,
                               const std::uint8_t* data, std::size_t size, MediaPacket& out);

    const std::optional<VideoConfig>& video_config() const { return video_config_; }
    const std::optional<AudioConfig>& audio_config() const { return audio_config_; }
    const std::shared_ptr<PayloadPool>& payload_pool() const { return pool_; }

    void reset();

private:
    std::shared_ptr<PayloadPool> pool_;
    TimestampUnwrapper timestamp_unwrapper_;
    std::optional<VideoConfig> video_config_;
    std::optional<AudioConfig> audio_config_;
};

}  // namespace streamrelay::media
