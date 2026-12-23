#pragma once

#include "connections.hpp"
#include "inbox.hpp"
#include "server.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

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

struct WorkerDispatch {
    explicit WorkerDispatch(int wake_fd) : wake_fd_(wake_fd) {}

    Inbox inbox;
    std::mutex wake_mutex;
    int wake_fd_ = -1;
    std::atomic<bool> wake_pending{false};

    void notify();
    void detach();
};

class Worker {
public:
    Worker(const Options& options, Slots& slots, Shutdown& shutdown,
           SessionFactory factory = make_echo_session_factory(),
           SessionFactory http_factory = {}, TickCallback on_tick = {});
    void wake_for_stop();
    ~Worker();
    ConnectionId submit(Fd client, std::uint8_t listener_kind = 0);
    void request_close(ConnectionId id);

private:
    void loop();
    void receive_clients();
    void notify();
    SessionContext make_context(ConnectionId id);

    Options options_;
    Fd poller_;
    Fd wake_;
    Fd timer_;
    void arm_timer();
    void expire(Time now);
    Slots& slots_;
    std::shared_ptr<WorkerDispatch> dispatch_;
    Shutdown& shutdown_;
    std::vector<SessionFactory> factories_;
    TickCallback on_tick_;
    bool draining_ = false;
    bool service(Connection& client, std::uint32_t flags);
    void schedule(std::uint64_t id, std::uint32_t flags);
    std::deque<std::uint64_t> ready_;
    Buffer input_{kInputLimit};
    Connections clients_;

    std::thread thread_;
};

}  // namespace streamrelay
