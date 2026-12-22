#include "protocol/flv/muxer.hpp"

#include <array>
#include <cstdio>

namespace streamrelay::flv {
namespace {

void append_be24(std::uint32_t value, std::string& out) {
    out.push_back(static_cast<char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<char>(value & 0xFFu));
}

void append_be32(std::uint32_t value, std::string& out) {
    out.push_back(static_cast<char>((value >> 24) & 0xFFu));
    out.push_back(static_cast<char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<char>(value & 0xFFu));
}

// RTMP data messages carry an AMF0 "@setDataFrame" string before "onMetaData"; FLV script
// tags must start at "onMetaData". Returns the number of leading bytes to skip (0 or 16).
std::size_t script_prefix_length(const media::PayloadBuffer& payload) {
    static constexpr std::array<std::uint8_t, 16> kSetDataFrame = {
        0x02, 0x00, 0x0D, '@', 's', 'e', 't', 'D', 'a', 't', 'a', 'F', 'r', 'a', 'm', 'e',
    };
    if (payload.size() < kSetDataFrame.size()) {
        return 0;
    }
    for (std::size_t i = 0; i < kSetDataFrame.size(); ++i) {
        if (payload[i] != kSetDataFrame[i]) {
            return 0;
        }
    }
    return kSetDataFrame.size();
}

}  // namespace

void encode_flv_header(std::string& out) {
    static constexpr std::array<std::uint8_t, 13> kHeader = {
        'F', 'L', 'V', 0x01, 0x05, 0x00, 0x00, 0x00, 0x09,
        0x00, 0x00, 0x00, 0x00,  // PreviousTagSize0
    };
    out.append(reinterpret_cast<const char*>(kHeader.data()), kHeader.size());
}

bool encode_flv_tag(const media::MediaPacket& packet, std::string& out) {
    if (!packet.payload || packet.payload->size() > 0xFFFFFFu) {
        return false;
    }

    std::uint8_t tag_type = 0;
    std::size_t skip = 0;
    switch (packet.track) {
        case media::Track::kAudio:
            tag_type = kFlvTagAudio;
            break;
        case media::Track::kVideo:
            tag_type = kFlvTagVideo;
            break;
        case media::Track::kData:
            tag_type = kFlvTagScript;
            skip = script_prefix_length(*packet.payload);
            break;
        default:
            return false;
    }

    const std::uint32_t data_size = static_cast<std::uint32_t>(packet.payload->size() - skip);
    const std::uint32_t ts32 = static_cast<std::uint32_t>(packet.dts_ms & 0xFFFFFFFFu);

    out.reserve(out.size() + 11u + data_size + 4u);
    out.push_back(static_cast<char>(tag_type));
    append_be24(data_size, out);
    append_be24(ts32 & 0xFFFFFFu, out);
    out.push_back(static_cast<char>((ts32 >> 24) & 0xFFu));  // TimestampExtended
    append_be24(0, out);                                     // StreamID = 0
    out.append(reinterpret_cast<const char*>(packet.payload->data() + skip), data_size);
    append_be32(11u + data_size, out);                       // PreviousTagSize
    return true;
}

void encode_http_chunk(std::string_view data, std::string& out) {
    if (data.empty()) {
        return;
    }
    char prefix[32];
    const int n = std::snprintf(prefix, sizeof(prefix), "%zx\r\n", data.size());
    out.append(prefix, static_cast<std::size_t>(n));
    out.append(data.data(), data.size());
    out.append("\r\n", 2);
}

std::string_view http_chunk_terminator() {
    return "0\r\n\r\n";
}

std::string build_http_flv_response_headers() {
    return "HTTP/1.1 200 OK\r\n"
           "Content-Type: video/x-flv\r\n"
           "Transfer-Encoding: chunked\r\n"
           "Cache-Control: no-cache\r\n"
           "Access-Control-Allow-Origin: *\r\n"
           "Connection: close\r\n"
           "\r\n";
}

std::string build_http_simple_response(int status_code, std::string_view reason,
                                       std::string_view body) {
    std::string resp = "HTTP/1.1 " + std::to_string(status_code) + " ";
    resp.append(reason.data(), reason.size());
    resp.append("\r\nAccess-Control-Allow-Origin: *\r\n");
    resp.append("Access-Control-Allow-Methods: GET, OPTIONS\r\n");
    resp.append("Access-Control-Allow-Headers: *\r\n");
    if (body.empty()) {
        resp.append("Content-Length: 0\r\nConnection: close\r\n\r\n");
        return resp;
    }
    resp.append("Content-Type: text/plain; charset=utf-8\r\n");
    resp.append("Content-Length: " + std::to_string(body.size()) + "\r\n");
    resp.append("Connection: close\r\n\r\n");
    resp.append(body.data(), body.size());
    return resp;
}

}  // namespace streamrelay::flv
