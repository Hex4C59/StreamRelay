#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace streamrelay::rtc {

enum class RtcpType : std::uint8_t { kSenderReport = 200, kReceiverReport = 201, kNack = 205, kPli = 206 };

// Only routing fields are materialized; the entire datagram stays in the caller's buffer.
struct RtcpPacket {
    RtcpType type;
    std::uint32_t sender_ssrc;
    std::uint32_t media_ssrc;
};

std::optional<RtcpPacket> parse_rtcp_packet(const std::uint8_t* data, std::size_t size);

}  // namespace streamrelay::rtc
