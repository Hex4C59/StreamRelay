#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace streamrelay::rtmp {

constexpr std::uint8_t kRtmpVersion = 0x03;
constexpr std::size_t kHandshakePacketSize = 1536;

enum class HandshakeStatus {
    kNeedMore,
    kDone,
    kError,
};

class Handshake {
public:
    HandshakeStatus feed(std::string_view input, std::string& out_response, std::size_t& consumed);
    bool done() const { return state_ == State::kDone; }

private:
    enum class State {
        kWaitC0C1,
        kWaitC2,
        kDone,
        kFailed,
    };

    State state_ = State::kWaitC0C1;
    std::string buffer_;
};

}  // namespace streamrelay::rtmp
