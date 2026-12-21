#pragma once

#include <chrono>
#include <cstdint>
#include <set>
#include <utility>

namespace streamrelay {

using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Milliseconds = std::chrono::milliseconds;
using ConnectionId = std::uint64_t;

struct Deadlines {
    Time idle;
    Time write = Time::max();

    void touch(Time now, int timeout_ms) {
        idle = now + Milliseconds(timeout_ms);
    }
    void sent(Time now, int timeout_ms, bool pending, bool progressed) {
        if (!pending) {
            write = Time::max();
        } else if (progressed || write == Time::max()) {
            write = now + Milliseconds(timeout_ms);
        }
    }
    Time next() const { return write < idle ? write : idle; }
};

using Alarms = std::set<std::pair<Time, ConnectionId>>;

}  // namespace streamrelay
