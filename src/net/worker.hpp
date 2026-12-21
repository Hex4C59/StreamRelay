#pragma once

#include "connections.hpp"
#include "inbox.hpp"
#include "server.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace streamrelay {

class Shutdown {
public:
    void request(Time now = Clock::now()) {
        auto unset = Time::max();
        deadline_.compare_exchange_strong(unset, now + std::chrono::seconds(2));
    }
    Time deadline() const { return deadline_.load(); }
    bool requested() const { return deadline() != Time::max(); }
    bool expired(Time now) const { return now >= deadline(); }

private:
    std::atomic<Time> deadline_{Time::max()};
};

class Worker {
public:
    Worker(const Options& options, Slots& slots, Shutdown& shutdown,
           SessionFactory factory = make_echo_session_factory());
    void wake_for_stop();
    ~Worker();
    ConnectionId submit(Fd client);
    void request_close(ConnectionId id);

private:
    void loop();
    void receive_clients();
    void notify();

    Options options_;
    Fd poller_;
    Fd wake_;
    Fd timer_;
    void arm_timer();
    void expire(Time now);
    Slots& slots_;
    Inbox inbox_;
    Shutdown& shutdown_;
    SessionFactory factory_;
    bool draining_ = false;
    bool service(Connection& client, std::uint32_t flags);
    void schedule(std::uint64_t id, std::uint32_t flags);
    std::deque<std::uint64_t> ready_;
    Buffer input_{kInputLimit};
    Connections clients_;

    std::thread thread_;
};

}  // namespace streamrelay
