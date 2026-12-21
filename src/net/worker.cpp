#include "worker.hpp"

#include "buffer.hpp"

#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/socket.h>

#include <array>
#include <cstdio>

namespace streamrelay {

Worker::Worker(const Options& options, Slots& slots, Shutdown& shutdown, SessionFactory factory)
    : options_(options),
      poller_(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      wake_(checked(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")), slots_(slots),
      shutdown_(shutdown), factory_(std::move(factory)) {
    timer_ = Fd(checked(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC), "timerfd"));
    watch(poller_.get(), EPOLL_CTL_ADD, timer_.get(), EPOLLIN, 1);
    watch(poller_.get(), EPOLL_CTL_ADD, wake_.get(), EPOLLIN, 0);
    thread_ = std::thread([this] {
        loop();
        // The owner releases live sockets even if the main thread is joining a peer.
        clients_.clear();
        inbox_.take();
    });
}

Worker::~Worker() {
    shutdown_.request();
    wake_for_stop();
    thread_.join();
}

void Worker::wake_for_stop() {
    inbox_.stop();
    notify();
}

void Worker::notify() {
    while (eventfd_write(wake_.get(), 1) < 0) {
        if (errno == EAGAIN) {
            return;
        }
        if (errno != EINTR) {
            std::terminate();
        }
    }
}

ConnectionId Worker::submit(Fd client) {
    auto lease = slots_.acquire();
    const auto id = lease.id;
    if (!id) {
        std::fputs("REJECT connection_limit\n", stderr);
        return 0;
    }
    if (!inbox_.post(Connection(std::move(client), std::move(lease)))) {
        std::fputs("REJECT queue_full\n", stderr);
        return 0;
    }
    notify();
    return id;
}

void Worker::request_close(ConnectionId id) {
    inbox_.request_close(id);
    notify();
}

void Worker::receive_clients() {
    eventfd_t count;
    while (eventfd_read(wake_.get(), &count) == 0 || errno == EINTR) {}
    auto batch = inbox_.take();
    for (auto& entry : batch.incoming) {
        if (shutdown_.requested()) {
            break;
        }
        const auto id = entry.lease.id;
        entry.session = factory_ ? factory_() : std::make_unique<EchoSession>();
        watch(poller_.get(), EPOLL_CTL_ADD, entry.fd.get(), EPOLLIN, id);
        entry.deadlines.touch(Clock::now(), options_.idle_timeout_ms);
        clients_.insert(std::move(entry));
    }
    for (auto id : batch.closing) {
        if (id) {
            clients_.close(id);
        }
    }
}

bool Worker::service(Connection& client, std::uint32_t flags) {
    const int fd = client.fd.get();
    auto send_bytes = [this, fd](const char* data, std::size_t size) {
        if (shutdown_.expired(Clock::now())) {
            errno = ETIMEDOUT;
            return static_cast<ssize_t>(-1);
        }
        return send(fd, data, size, MSG_NOSIGNAL);
    };
    std::size_t writes = kIoBudget;
    auto flush = [&] {
        const auto before = client.output.size();
        const bool success = client.flush(send_bytes, writes);
        writes -= before - client.output.size();
        client.deadlines.sent(Clock::now(), options_.write_timeout_ms,
                              client.output.size() != 0, before != client.output.size());
        if (before != client.output.size()) {
            client.deadlines.touch(Clock::now(), options_.idle_timeout_ms);
        }
        return success;
    };
    if (flags & EPOLLOUT) {
        client.blocked = false;
        if (!flush()) {
            return false;
        }
    }
    std::size_t reads = kIoBudget;
    class Sink final : public ConnectionSink {
    public:
        explicit Sink(Connection& conn) : conn_(conn) {}
        bool send(std::string_view data) override {
            if (data.empty()) {
                return true;
            }
            if (!conn_.enqueue(data.data(), data.size())) {
                output_limit_ = true;
                return false;
            }
            return true;
        }
        bool output_limit() const { return output_limit_; }

    private:
        Connection& conn_;
        bool output_limit_ = false;
    };

    while (reads && !client.eof && !shutdown_.requested()) {
        const ssize_t n = recv(fd, input_.reserve_tail(reads), reads, 0);
        if (n > 0) {
            client.deadlines.touch(Clock::now(), options_.idle_timeout_ms);
            reads -= n;
            input_.commit(n);
            Sink sink(client);
            const SessionAction action = client.session->on_data(
                std::string_view(input_.data(), input_.size()), sink);
            input_.consume(n);
            if (sink.output_limit()) {
                std::fputs("CLOSE output_limit\n", stderr);
                return false;
            }
            if (!flush()) {
                return false;
            }
            if (action == SessionAction::kClose) {
                client.eof = true;
                break;
            }
        } else if (n < 0 && errno == EAGAIN) {
            break;
        } else if (n == 0) {
            client.eof = true;
        } else if (errno != EINTR) {
            return false;
        }
    }
    if (client.eof && !client.output.size()) {
        return false;
    }
    if (reads == 0) {
        client.pending |= EPOLLIN;
    }
    if (client.output.size() && !client.blocked) {
        client.pending |= EPOLLOUT;
    }
    return true;
}

void Worker::schedule(std::uint64_t id, std::uint32_t flags) {
    if (auto* client = clients_.find(id)) {
        if (!client->pending) {
            ready_.push_back(id);
        }
        client->pending |= flags;
    }
}

void Worker::arm_timer() {
    itimerspec spec{};
    if (clients_.size()) {
        const auto deadline = draining_ ? shutdown_.deadline() : clients_.earliest();
        const auto left = deadline - Clock::now();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(left).count();
        spec.it_value.tv_sec = ns > 0 ? ns / 1000000000 : 0;
        spec.it_value.tv_nsec = ns > 0 ? ns % 1000000000 : 1;
    }
    checked(timerfd_settime(timer_.get(), 0, &spec, nullptr), "arm timer");
}

void Worker::expire(Time now) {
    while (auto* client = clients_.due(now)) {
        std::fputs(client->deadlines.next() == client->deadlines.write
                       ? "CLOSE write_timeout\n" : "CLOSE idle_timeout\n", stderr);
        clients_.close(client->lease.id);
    }
}

void Worker::loop() {
    std::array<epoll_event, 64> events;
    for (;;) {
        arm_timer();
        int n = epoll_wait(poller_.get(), events.data(), events.size(), ready_.empty() ? -1 : 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        checked(n, "worker wait");
        for (int i = 0; i < n; ++i) {
            const auto id = events[i].data.u64;
            if (id == 0) {
                receive_clients();
            } else if (id == 1) {
                std::uint64_t ticks;
                while (read(timer_.get(), &ticks, sizeof(ticks)) < 0 && errno == EINTR) {}
            } else {
                schedule(id, events[i].events);
            }
        }
        if (shutdown_.requested() && !draining_) {
            draining_ = true;
            clients_.begin_drain();
        }
        if (shutdown_.expired(Clock::now())) {
            if (clients_.size()) {
                std::fprintf(stderr, "CLOSE drain_timeout remaining=%zu\n", clients_.size());
            }
            return;
        }
        // Run one slice per ready connection, including work left by a previous edge.
        for (auto count = ready_.size(); count; --count) {
            const auto id = ready_.front();
            ready_.pop_front();
            auto* current = clients_.find(id);
            if (!current) {
                continue;
            }
            auto& client = *current;
            const auto previous = client.deadlines.next();
            const bool blocked = client.blocked;
            if (!service(client, std::exchange(client.pending, 0))) {
                if (!draining_) clients_.refresh(id, previous, client.deadlines.next());
                clients_.close(id);
                continue;
            }
            if (!draining_) clients_.refresh(id, previous, client.deadlines.next());
            if (client.pending) {
                ready_.push_back(id);
            }
            if (blocked != client.blocked) {
                if (client.blocked) {
                    std::fputs("BACKPRESSURE write_blocked\n", stderr);
                }
                const auto flags = client.blocked ? EPOLLIN | EPOLLOUT : EPOLLIN;
                watch(poller_.get(), EPOLL_CTL_MOD, client.fd.get(), flags, id);
            }
        }
        if (draining_) {
            if (!clients_.size()) {
                return;
            }
        } else if (!shutdown_.requested()) {
            expire(Clock::now());
        }
    }
}

}  // namespace streamrelay
