#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace streamrelay::rtmp {

constexpr std::uint32_t kDefaultChunkSize = 128;
constexpr std::uint32_t kServerOutChunkSize = 4096;
constexpr std::uint32_t kMaxInChunkSize = 65536;
constexpr std::size_t kMaxControlMessageSize = 64 * 1024;
constexpr std::size_t kMaxMediaMessageSize = 2 * 1024 * 1024;
constexpr std::size_t kMaxActiveCsids = 64;

constexpr std::uint8_t kMsgSetChunkSize = 1;
constexpr std::uint8_t kMsgAbort = 2;
constexpr std::uint8_t kMsgAcknowledgement = 3;
constexpr std::uint8_t kMsgUserControl = 4;
constexpr std::uint8_t kMsgWindowAckSize = 5;
constexpr std::uint8_t kMsgSetPeerBandwidth = 6;
constexpr std::uint8_t kMsgAudio = 8;
constexpr std::uint8_t kMsgVideo = 9;
constexpr std::uint8_t kMsgDataAmf0 = 18;
constexpr std::uint8_t kMsgCommandAmf0 = 20;

struct RtmpMessage {
    std::uint32_t timestamp = 0;
    std::uint8_t type_id = 0;
    std::uint32_t stream_id = 0;
    std::string payload;
};

enum class DecodeStatus {
    kOk,
    kError,
};

class ChunkDecoder {
public:
    using MessageCallback = std::function<bool(RtmpMessage&&)>;

    DecodeStatus feed(std::string_view input, const MessageCallback& on_message);
    std::uint32_t in_chunk_size() const { return in_chunk_size_; }

private:
    struct CsState {
        bool initialized = false;
        bool has_extended_ts = false;
        bool last_was_fmt0 = false;
        std::uint32_t timestamp = 0;
        std::uint32_t timestamp_delta = 0;
        std::uint32_t message_length = 0;
        std::uint8_t message_type_id = 0;
        std::uint32_t message_stream_id = 0;
        std::string payload;
    };

    std::uint32_t in_chunk_size_ = kDefaultChunkSize;
    std::string buffer_;
    std::size_t offset_ = 0;
    std::unordered_map<std::uint32_t, CsState> streams_;
};

void encode_chunk(std::uint32_t csid, const RtmpMessage& message,
                  std::uint32_t chunk_size, std::string& out);

}  // namespace streamrelay::rtmp
