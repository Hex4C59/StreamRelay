#include "rtc/rtp_packet.hpp"

namespace streamrelay::rtc {

std::optional<RtpPacket> parse_rtp_packet(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 12) return std::nullopt;
    const std::uint8_t first = data[0];
    if ((first >> 6) != kRtpVersion) return std::nullopt;

    const bool padding = (first & 0x20) != 0;
    const bool extension = (first & 0x10) != 0;
    const std::size_t csrc_count = first & 0x0F;
    const std::uint8_t payload_type = data[1] & 0x7F;
    if (payload_type != kPayloadTypeH264 && payload_type != kPayloadTypeAac) {
        return std::nullopt;
    }

    std::size_t offset = 12;
    const std::size_t csrc_bytes = csrc_count * 4;
    if (csrc_bytes > size - offset) return std::nullopt;
    offset += csrc_bytes;

    if (extension) {
        if (size - offset < 4) return std::nullopt;
        const std::size_t words = (static_cast<std::size_t>(data[offset + 2]) << 8) | data[offset + 3];
        if (words > (size - offset - 4) / 4) return std::nullopt;
        offset += 4 + words * 4;
    }

    std::size_t payload_end = size;
    if (padding) {
        const std::uint8_t pad = data[size - 1];
        if (pad == 0 || pad > payload_end - offset) return std::nullopt;
        payload_end -= pad;
    }
    if (payload_end == offset) return std::nullopt;

    RtpPacket packet;
    packet.payload_type = payload_type;
    packet.sequence = static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[2]) << 8) | data[3]);
    packet.timestamp = (static_cast<std::uint32_t>(data[4]) << 24) |
                       (static_cast<std::uint32_t>(data[5]) << 16) |
                       (static_cast<std::uint32_t>(data[6]) << 8) |
                       static_cast<std::uint32_t>(data[7]);
    packet.ssrc = (static_cast<std::uint32_t>(data[8]) << 24) |
                  (static_cast<std::uint32_t>(data[9]) << 16) |
                  (static_cast<std::uint32_t>(data[10]) << 8) |
                  static_cast<std::uint32_t>(data[11]);
    packet.payload = data + offset;
    packet.payload_size = payload_end - offset;
    return packet;
}

}  // namespace streamrelay::rtc
