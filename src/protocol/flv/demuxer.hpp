#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace streamrelay::flv {

constexpr std::size_t kMaxFlvDemuxHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxFlvTagPayloadBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxHttpChunkSizeBytes = 4 * 1024 * 1024;

struct FlvTag {
    std::uint8_t type = 0;
    std::uint32_t timestamp = 0;
    std::vector<std::uint8_t> payload;
};

enum class FlvDemuxStatus : std::uint8_t {
    kOk = 0,
    kEof = 1,
    kHttpError = 2,
    kFormatError = 3,
};

using FlvTagCallback = std::function<void(const FlvTag&)>;

// Incremental HTTP/1.1 response (chunked or raw) + FLV stream demuxer for Edge upstream pull.
class HttpFlvClientDemuxer {
public:
    FlvDemuxStatus feed(std::string_view data, const FlvTagCallback& on_tag);
    void reset();

    int http_status() const { return http_status_; }
    bool header_parsed() const { return header_parsed_; }
    bool flv_header_parsed() const { return flv_header_parsed_; }

private:
    enum class HttpStage : std::uint8_t {
        kStatusAndHeaders = 0,
        kChunkSize = 1,
        kChunkData = 2,
        kChunkDataCr = 3,
        kChunkDataLf = 4,
        kChunkTrailer = 5,
        kRawBody = 6,
        kDone = 7,
        kFailed = 8,
    };

    enum class FlvStage : std::uint8_t {
        kHeader = 0,
        kHeaderExtraAndPrev0 = 1,
        kTagHeader = 2,
        kTagBodyAndPrev = 3,
    };

    FlvDemuxStatus feed_flv_bytes(const std::uint8_t* data, std::size_t size,
                                  const FlvTagCallback& on_tag);

    HttpStage http_stage_ = HttpStage::kStatusAndHeaders;
    FlvStage flv_stage_ = FlvStage::kHeader;

    int http_status_ = 0;
    bool header_parsed_ = false;
    bool chunked_ = false;
    bool flv_header_parsed_ = false;

    std::string http_buf_;
    std::size_t chunk_remaining_ = 0;

    std::vector<std::uint8_t> flv_buf_;
    std::size_t flv_extra_skip_ = 0;
    std::uint8_t cur_tag_type_ = 0;
    std::uint32_t cur_tag_ts_ = 0;
    std::size_t cur_tag_size_ = 0;
};

}  // namespace streamrelay::flv
