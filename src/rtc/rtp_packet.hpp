#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace streamrelay::rtc {

constexpr std::uint8_t kRtpVersion = 2;
constexpr std::uint8_t kPayloadTypeH264 = 96;
constexpr std::uint8_t kPayloadTypeAac = 97;

struct RtpPacket {
    std::uint8_t payload_type = 0;
    std::uint16_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
};

// Strictly validates an RFC 3550 fixed header with CSRC, extension and padding.
// Returns std::nullopt on any truncated, malformed or unsupported input.
// The payload view borrows from `data` and must not outlive the datagram buffer.
std::optional<RtpPacket> parse_rtp_packet(const std::uint8_t* data, std::size_t size);

}  // namespace streamrelay::rtc
