#include "handshake.hpp"

#include <algorithm>

namespace streamrelay::rtmp {

HandshakeStatus Handshake::feed(std::string_view input, std::string& out_response,
                                std::size_t& consumed) {
    consumed = 0;
    if (state_ == State::kDone) {
        return HandshakeStatus::kDone;
    }
    if (state_ == State::kFailed) {
        return HandshakeStatus::kError;
    }

    while (consumed < input.size()) {
        if (state_ == State::kWaitC0C1) {
            if (buffer_.empty()) {
                const auto version = static_cast<std::uint8_t>(input[consumed]);
                if (version != kRtmpVersion) {
                    state_ = State::kFailed;
                    return HandshakeStatus::kError;
                }
            }
            const std::size_t target = 1 + kHandshakePacketSize;
            const std::size_t take = std::min(target - buffer_.size(), input.size() - consumed);
            buffer_.append(input.data() + consumed, take);
            consumed += take;
            if (buffer_.size() < target) {
                return HandshakeStatus::kNeedMore;
            }

            // S0 (1B) + S1 (1536B) + S2 (1536B echoing C1).
            out_response.reserve(out_response.size() + 1 + 2 * kHandshakePacketSize);
            out_response.push_back(static_cast<char>(kRtmpVersion));
            // S1: 4 bytes time (0), 4 bytes zero (0), 1528 bytes deterministic payload.
            out_response.append(8, '\0');
            for (std::size_t i = 8; i < kHandshakePacketSize; ++i) {
                out_response.push_back(static_cast<char>((i * 31 + 17) & 0xFF));
            }
            // S2 echoes C1 verbatim.
            out_response.append(buffer_.data() + 1, kHandshakePacketSize);

            buffer_.clear();
            state_ = State::kWaitC2;
        } else if (state_ == State::kWaitC2) {
            const std::size_t take =
                std::min(kHandshakePacketSize - buffer_.size(), input.size() - consumed);
            buffer_.append(input.data() + consumed, take);
            consumed += take;
            if (buffer_.size() < kHandshakePacketSize) {
                return HandshakeStatus::kNeedMore;
            }
            buffer_.clear();
            state_ = State::kDone;
            return HandshakeStatus::kDone;
        }
    }

    return HandshakeStatus::kNeedMore;
}

}  // namespace streamrelay::rtmp
