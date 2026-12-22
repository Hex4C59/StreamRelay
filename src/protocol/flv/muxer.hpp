#pragma once

#include "media/packet.hpp"

#include <string>
#include <string_view>

namespace streamrelay::flv {

constexpr std::uint8_t kFlvTagAudio = 8;
constexpr std::uint8_t kFlvTagVideo = 9;
constexpr std::uint8_t kFlvTagScript = 18;

// Appends the 9-byte FLV header (audio+video flags=0x05, offset=9) + 4-byte PreviousTagSize0.
void encode_flv_header(std::string& out);

// Appends 11-byte FLV Tag header + packet payload + 4-byte PreviousTagSize. Script tags drop a
// leading AMF0 "@setDataFrame" string so the tag starts at "onMetaData"; the shared payload is
// never modified.
bool encode_flv_tag(const media::MediaPacket& packet, std::string& out);

// Wraps data in one HTTP/1.1 chunk: "<hex-size>\r\n<data>\r\n".
void encode_http_chunk(std::string_view data, std::string& out);

// Returns the final chunk terminator "0\r\n\r\n".
std::string_view http_chunk_terminator();

// Returns HTTP/1.1 200 OK chunked FLV response headers with CORS enabled.
std::string build_http_flv_response_headers();

// Returns an HTTP/1.1 error or OPTIONS response.
std::string build_http_simple_response(int status_code, std::string_view reason,
                                       std::string_view body = {});

}  // namespace streamrelay::flv
