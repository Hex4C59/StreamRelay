#include "worker.hpp"

#include "buffer.hpp"

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

namespace streamrelay {
namespace {

class ConnectionWriterImpl final : public ConnectionWriter {
public:
    explicit ConnectionWriterImpl(Connection& conn) : conn_(conn) {}

    std::size_t queued_bytes() const override { return conn_.total_queued_bytes(); }

    void push_unit(SendUnit unit) override {
        if (close_now_) {
            return;
        }
        conn_.send_queue.push(std::move(unit));
        dirty_ = true;
    }

    DropResult drop_pending_droppable() override {
        return conn_.send_queue.drop_pending_droppable();
    }

    void close_after_flush() override {
        conn_.eof = true;
        dirty_ = true;
    }

    void close_now(std::string_view reason) override {
        close_now_ = true;
        close_reason_.assign(reason.data(), reason.size());
    }

    bool close_now_requested() const noexcept { return close_now_; }
    const std::string& close_reason() const noexcept { return close_reason_; }
    bool needs_schedule() const noexcept { return dirty_; }

private:
    Connection& conn_;
    bool dirty_ = false;
    bool close_now_ = false;
    std::string close_reason_;
};

}  // namespace

void WorkerDispatch::notify() {
    if (wake_pending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::lock_guard lock(wake_mutex);
    if (wake_fd_ < 0) {
        return;
    }
    while (eventfd_write(wake_fd_, 1) < 0) {
        if (errno == EAGAIN) {
            return;
        }
        if (errno != EINTR) {
            std::terminate();
        }
    }
}

void WorkerDispatch::detach() {
    std::lock_guard lock(wake_mutex);
    wake_fd_ = -1;
}

Worker::Worker(const Options& options, Slots& slots, Shutdown& shutdown, SessionFactory factory,
               SessionFactory http_factory, TickCallback on_tick)
    : options_(options),
      poller_(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      wake_(checked(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")),
      slots_(slots),
      shutdown_(shutdown),
      on_tick_(std::move(on_tick)) {
    factories_.push_back(std::move(factory));
    if (http_factory) {
        factories_.push_back(std::move(http_factory));
    }
    timer_ = Fd(checked(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC), "timerfd"));
    watch(poller_.get(), EPOLL_CTL_ADD, timer_.get(), EPOLLIN, 1);
    watch(poller_.get(), EPOLL_CTL_ADD, wake_.get(), EPOLLIN, 0);
    dispatch_ = std::make_shared<WorkerDispatch>(wake_.get());
    thread_ = std::thread([this] {
        loop();
        // The owner releases live sockets even if the main thread is joining a peer.
        clients_.clear();
        dispatch_->inbox.take();
    });
}

Worker::~Worker() {
    shutdown_.request();
    wake_for_stop();
    thread_.join();
    dispatch_->detach();
}

void Worker::wake_for_stop() {
    dispatch_->inbox.stop();
    notify();
}

void Worker::notify() {
    dispatch_->notify();
}

ConnectionId Worker::submit(Fd client, std::uint8_t listener_kind) {
    auto lease = slots_.acquire();
    const auto id = lease.id;
    if (!id) {
        std::fputs("REJECT connection_limit\n", stderr);
        return 0;
    }
    const std::size_t output_limit =
        listener_kind == 1 ? options_.http_output_limit : kOutputLimit;
    if (!dispatch_->inbox.post(Connection(std::move(client), std::move(lease), output_limit,
                                          listener_kind))) {
        std::fputs("REJECT queue_full\n", stderr);
        return 0;
    }
    notify();
    return id;
}

void Worker::request_close(ConnectionId id) {
    dispatch_->inbox.request_close(id);
    notify();
}

SessionContext Worker::make_context(ConnectionId id) {
    SessionContext ctx;
    ctx.connection_id = id;
    std::weak_ptr<WorkerDispatch> weak = dispatch_;
    ctx.post = [weak, id](std::string data, bool close_after) {
        auto dispatch = weak.lock();
        if (!dispatch) {
            return false;
        }
        OutboundTask task;
        task.id = id;
        task.data = std::move(data);
        task.close_after = close_after;
        if (!dispatch->inbox.post_outbound(std::move(task))) {
            dispatch->inbox.request_close(id);
            dispatch->notify();
            return false;
        }
        dispatch->notify();
        return true;
    };
    ctx.post_task = [weak, id](AsyncTaskFn fn) {
        auto dispatch = weak.lock();
        if (!dispatch || !fn) {
            return false;
        }
        WorkerTask task;
        task.id = id;
        task.fn = std::move(fn);
        if (!dispatch->inbox.post_task(std::move(task))) {
            dispatch->inbox.request_close(id);
            dispatch->notify();
            return false;
        }
        dispatch->notify();
        return true;
    };
    ctx.close = [weak, id]() {
        auto dispatch = weak.lock();
        if (!dispatch) {
            return;
        }
        dispatch->inbox.request_close(id);
        dispatch->notify();
    };
    return ctx;
}

void Worker::receive_clients() {
    eventfd_t count;
    while (eventfd_read(wake_.get(), &count) == 0 || errno == EINTR) {}
    dispatch_->wake_pending.store(false, std::memory_order_release);
    auto batch = dispatch_->inbox.take();
    for (auto& entry : batch.incoming) {
        if (shutdown_.requested()) {
            break;
        }
        const auto id = entry.lease.id;
        const std::size_t idx = entry.listener_kind < factories_.size() ? entry.listener_kind : 0;
        entry.session = factories_[idx] ? factories_[idx]() : std::make_unique<EchoSession>();
        entry.session->on_open(make_context(id));
        watch(poller_.get(), EPOLL_CTL_ADD, entry.fd.get(), EPOLLIN, id);
        entry.deadlines.touch(Clock::now(), options_.idle_timeout_ms);
        clients_.insert(std::move(entry));
    }
    for (auto& task : batch.outbound) {
        if (shutdown_.requested()) {
            continue;
        }
        auto* current = clients_.find(task.id);
        if (!current) {
            continue;
        }
        if (!task.data.empty() && !current->enqueue(task.data.data(), task.data.size())) {
            std::fputs("CLOSE output_limit\n", stderr);
            clients_.close(task.id);
            continue;
        }
        if (task.close_after) {
            current->eof = true;
        }
        schedule(task.id, EPOLLOUT);
    }
    for (auto& task : batch.tasks) {
        if (shutdown_.requested()) {
            continue;
        }
        auto* current = clients_.find(task.id);
        if (!current) {
            continue;
        }
        ConnectionWriterImpl writer(*current);
        task.fn(writer);
        if (writer.close_now_requested()) {
            const std::string& reason = writer.close_reason();
            std::fprintf(stderr, "CLOSE %s\n", reason.empty() ? "policy" : reason.c_str());
            clients_.close(task.id);
            continue;
        }
        if (writer.needs_schedule()) {
            schedule(task.id, EPOLLOUT);
        }
    }
    for (std::size_t slot : batch.closing_indices) {
        const auto id = batch.closing[slot];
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
    auto send_iovecs = [this, fd](const iovec* iov, int iov_count) {
        if (shutdown_.expired(Clock::now())) {
            errno = ETIMEDOUT;
            return static_cast<ssize_t>(-1);
        }
        msghdr msg{};
        msg.msg_iov = const_cast<iovec*>(iov);
        msg.msg_iovlen = static_cast<std::size_t>(iov_count);
        return sendmsg(fd, &msg, MSG_NOSIGNAL);
    };
    const bool exempt_idle = client.session && client.session->exempt_idle_timeout();
    std::size_t writes = kIoBudget;
    auto flush = [&] {
        const auto before = client.total_queued_bytes();
        bool success = true;
        if (client.output.size() > 0 && writes > 0 && !client.blocked) {
            const auto out_before = client.output.size();
            success = client.flush(send_bytes, writes);
            writes -= (out_before - client.output.size());
        }
        if (success && !client.send_queue.empty() && writes > 0 && !client.blocked) {
            std::size_t queue_sent = 0;
            success = client.flush_send_queue(send_iovecs, writes, queue_sent);
            writes -= queue_sent;
        }
        const auto after = client.total_queued_bytes();
        const bool made_progress = after < before;
        client.deadlines.sent(Clock::now(), options_.write_timeout_ms, after != 0, made_progress);
        if (exempt_idle) {
            client.deadlines.idle = Time::max();
        } else if (made_progress) {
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
            if (!exempt_idle) {
                client.deadlines.touch(Clock::now(), options_.idle_timeout_ms);
            }
            reads -= n;
            input_.commit(n);
            Sink sink(client);
            const SessionAction action = client.session->on_data(
                std::string_view(input_.data(), input_.size()), sink);
            input_.consume(n);
            if (client.session->exempt_idle_timeout()) {
                client.deadlines.idle = Time::max();
            }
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
    if (client.eof && !client.has_pending_output()) {
        return false;
    }
    if (reads == 0) {
        client.pending |= EPOLLIN;
    }
    if (client.has_pending_output() && !client.blocked) {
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
        if (deadline != Time::max()) {
            const auto left = deadline - Clock::now();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(left).count();
            spec.it_value.tv_sec = ns > 0 ? ns / 1000000000 : 0;
            spec.it_value.tv_nsec = ns > 0 ? ns % 1000000000 : 1;
        }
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
    std::array<epoll_event, 256> events;
    for (;;) {
        arm_timer();
        const int wait_ms = ready_.empty() ? (on_tick_ ? 50 : -1) : 0;
        int n = epoll_wait(poller_.get(), events.data(), events.size(), wait_ms);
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
        if (on_tick_ && !shutdown_.requested()) {
            on_tick_();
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
