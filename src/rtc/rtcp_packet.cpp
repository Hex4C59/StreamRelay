#include "rtc/rtcp_packet.hpp"

namespace streamrelay::rtc {
namespace {

std::uint32_t read_u32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}

bool valid_nack(const std::uint8_t* data, std::size_t size) {
    if (size < 16 || size > 28) return false;
    unsigned count = 0;
    for (std::size_t i = 12; i < size; i += 4) {
        ++count;  // PID itself, plus one sequence for each set bit of the BLP.
        unsigned bits = (static_cast<unsigned>(data[i + 2]) << 8) | data[i + 3];
        while (bits) {
            bits &= bits - 1;
            ++count;
        }
    }
    return count <= 32;
}

}  // namespace

std::optional<RtcpPacket> parse_rtcp_packet(const std::uint8_t* data, std::size_t size) {
    if (!data || size < 12 || size > 1200) return std::nullopt;
    const std::size_t words = (static_cast<std::size_t>(data[2]) << 8) | data[3];
    if ((words + 1) * 4 != size) return std::nullopt;
    const auto type = static_cast<RtcpType>(data[1]);
    // V=2, no padding. Only SR has count zero; the other forms have RC or FMT one.
    if (data[0] != (type == RtcpType::kSenderReport ? 0x80 : 0x81)) return std::nullopt;
    switch (type) {
        case RtcpType::kSenderReport:
            if (size != 28) return std::nullopt;
            break;
        case RtcpType::kReceiverReport:
            if (size != 32) return std::nullopt;
            break;
        case RtcpType::kNack:
            if (!valid_nack(data, size)) return std::nullopt;
            break;
        case RtcpType::kPli:
            if (size != 12) return std::nullopt;
            break;
        default: return std::nullopt;
    }
    const auto sender = read_u32(data + 4);
    return RtcpPacket{type, sender, type == RtcpType::kSenderReport ? sender : read_u32(data + 8)};
}

}  // namespace streamrelay::rtc
