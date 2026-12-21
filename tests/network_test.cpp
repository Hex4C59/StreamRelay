#include "net/buffer.hpp"
#include "net/worker.hpp"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <fcntl.h>

#include <string>

namespace streamrelay {
namespace {

void check_short_write(bool half_close) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    Fd server(pair[0]);
    Fd peer(pair[1]);
    ASSERT_EQ(fcntl(server.get(), F_SETFL, O_NONBLOCK), 0);
    const int send_size = 4096;
    const timeval timeout{2, 0};
    ASSERT_EQ(setsockopt(server.get(), SOL_SOCKET, SO_SNDBUF, &send_size, sizeof(send_size)), 0);
    ASSERT_EQ(setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    const std::string data = std::string(60000, 'a') + "tail";
    ASSERT_EQ(send(peer.get(), data.data(), data.size(), MSG_NOSIGNAL), ssize_t(data.size()));
    if (half_close) {
        ASSERT_EQ(shutdown(peer.get(), SHUT_WR), 0);
    }
    Slots slots;
    Shutdown stop;
    Worker worker(Options{}, slots, stop);
    worker.submit(std::move(server));
    std::string response(data.size(), ' ');
    ASSERT_EQ(recv(peer.get(), response.data(), response.size(), MSG_WAITALL),
              ssize_t(data.size()));
    EXPECT_EQ(response, data);
    if (half_close) {
        EXPECT_EQ(recv(peer.get(), response.data(), 1, 0), 0);
    }
}

TEST(Network, AC09ShortWriteResumes) {
    check_short_write(false);
}

TEST(Network, AC11HalfClose) {
    check_short_write(true);
}

TEST(Network, AC09InterruptedAndBlocked) {
    Connection client(Fd{});
    ASSERT_TRUE(client.enqueue("abcdef", 6));
    int calls = 0;
    auto send_bytes = [&](const char*, std::size_t) {
        ++calls;
        if (calls == 1) {
            return 3;
        }
        errno = calls == 2 ? EINTR : EAGAIN;
        return -1;
    };
    ASSERT_TRUE(client.flush(send_bytes));
    EXPECT_TRUE(client.blocked);
    ASSERT_TRUE(client.enqueue("ghi", 3));
    ASSERT_TRUE(client.flush(send_bytes));
    EXPECT_EQ(calls, 3);
    client.blocked = false;
    ASSERT_TRUE(client.flush([](const char* ptr, std::size_t size) {
        EXPECT_EQ(std::string(ptr, size), "defghi");
        return size;
    }));
    EXPECT_EQ(client.output.size(), 0u);
    EXPECT_FALSE(client.blocked);
}

TEST(Network, AC10YieldAtBudget) {
    Connection client(Fd{});
    std::string payload(65537, 'z');
    ASSERT_TRUE(client.enqueue(payload.data(), payload.size()));
    auto accept = [](const char*, std::size_t size) { return ssize_t(size); };
    ASSERT_TRUE(client.flush(accept));
    ASSERT_EQ(client.output.size(), 1u);
    EXPECT_FALSE(client.blocked);
    ASSERT_TRUE(client.flush(accept));
    EXPECT_EQ(client.output.size(), 0u);
}

TEST(Network, AC12BufferBounds) {
    Connection client(Fd{});
    const std::string full(kOutputLimit, 'x');
    ASSERT_TRUE(client.enqueue(full.data(), full.size()));
    EXPECT_FALSE(client.enqueue("!", 1));
    EXPECT_EQ(client.output.size(), kOutputLimit);
    client.output.consume(1);
    EXPECT_TRUE(client.enqueue("!", 1));
    EXPECT_EQ(client.output.data()[kOutputLimit - 1], '!');
    Buffer input(kInputLimit);
    ASSERT_NE(input.reserve_tail(kInputLimit), nullptr);
    input.commit(kInputLimit);
    EXPECT_EQ(input.reserve_tail(1), nullptr);
}

TEST(Network, AC13IdleBoundary) {
    Deadlines idle, active;
    idle.touch(Time{}, 1000);
    active.touch(Time{}, 1000);
    active.touch(Time{} + Milliseconds(900), 1000);
    EXPECT_GT(idle.next(), Time{} + Milliseconds(999));
    EXPECT_EQ(idle.next(), Time{} + Milliseconds(1000));
    EXPECT_GT(active.next(), Time{} + Milliseconds(1899));
    EXPECT_EQ(active.next(), Time{} + Milliseconds(1900));
}

TEST(Network, AC14WriteDeadline) {
    Deadlines d;
    d.touch(Time{}, 2000);
    d.sent(Time{}, 500, true, false);
    d.touch(Time{} + Milliseconds(300), 2000);
    d.sent(Time{} + Milliseconds(300), 500, true, false);
    EXPECT_EQ(d.next(), Time{} + Milliseconds(500));
    d.sent(Time{} + Milliseconds(400), 500, true, true);
    EXPECT_EQ(d.next(), Time{} + Milliseconds(900));
    d.sent(Time{} + Milliseconds(800), 500, false, true);
    EXPECT_EQ(d.next(), d.idle);
}

TEST(Network, AC16CloseWhileIdle) {
    Slots slots;
    Shutdown stop;
    Worker worker(Options{}, slots, stop);
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    Fd server(pair[0]), peer(pair[1]);
    ASSERT_EQ(fcntl(server.get(), F_SETFL, O_NONBLOCK), 0);
    const timeval timeout{1, 0};
    ASSERT_EQ(setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    const auto id = worker.submit(std::move(server));
    ASSERT_NE(id, 0u);
    ASSERT_EQ(write(peer.get(), "a", 1), 1);
    char value;
    ASSERT_EQ(read(peer.get(), &value, 1), 1);
    worker.request_close(id);
    EXPECT_EQ(read(peer.get(), &value, 1), 0);
}

TEST(Network, AC17BoundedHandoff) {
    Slots slots;
    Inbox inbox;
    std::vector<ConnectionId> ids;
    for (int i = 0; i < 64; ++i) {
        auto slot = slots.acquire();
        ids.push_back(slot.id);
        ASSERT_TRUE(inbox.post(Connection(Fd{}, std::move(slot))));
    }
    EXPECT_FALSE(inbox.post(Connection(Fd{}, slots.acquire())));
    inbox.request_close(ids[0]);
    inbox.request_close(ids[0]);
    inbox.stop();
    auto batch = inbox.take();
    ASSERT_EQ(batch.incoming.size(), ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        EXPECT_EQ(batch.incoming[i].lease.id, ids[i]);
    }
    EXPECT_EQ(batch.closing[ids[0] % kCapacity], ids[0]);
    EXPECT_TRUE(inbox.take().incoming.empty());
    EXPECT_FALSE(inbox.post(Connection(Fd{}, slots.acquire())));
    batch.incoming.clear();
    std::vector<Slots::Lease> held;
    for (std::size_t i = 0; i < kCapacity; ++i) {
        held.push_back(slots.acquire());
        EXPECT_NE(held.back().id, 0u);
    }
    EXPECT_EQ(slots.acquire().id, 0u);
}

TEST(Network, AC18ReusedDescriptor) {
    Slots slots;
    Shutdown stop;
    Worker worker(Options{}, slots, stop);
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    const int original = pair[0];
    Fd first_peer(pair[1]);
    ASSERT_EQ(fcntl(original, F_SETFL, O_NONBLOCK), 0);
    const timeval timeout{2, 0};
    ASSERT_EQ(setsockopt(first_peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    const auto old = worker.submit(Fd(original));
    worker.request_close(old);
    char data;
    ASSERT_EQ(read(first_peer.get(), &data, 1), 0);

    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    Fd second(pair[0]), peer(pair[1]);
    ASSERT_EQ(second.get(), original);
    ASSERT_EQ(fcntl(second.get(), F_SETFL, O_NONBLOCK), 0);
    ASSERT_EQ(setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    auto current = worker.submit(std::move(second));
    ASSERT_NE(current, old);
    ASSERT_EQ(current % kCapacity, old % kCapacity);
    worker.request_close(old);
    ASSERT_EQ(send(peer.get(), "z", 1, MSG_NOSIGNAL), 1);
    ASSERT_EQ(read(peer.get(), &data, 1), 1);
    EXPECT_EQ(data, 'z');
    worker.request_close(current);
    worker.request_close(old);
    ASSERT_EQ(read(peer.get(), &data, 1), 0);
}

TEST(Network, AC18LateEvents) {
    Slots slots;
    Connections clients;
    Connection first(Fd{}, slots.acquire());
    const auto old = first.lease.id;
    first.deadlines.touch(Time{}, 1);
    clients.insert(std::move(first));
    ASSERT_TRUE(clients.close(old));
    Connection next(Fd{}, slots.acquire());
    const auto current = next.lease.id;
    next.deadlines.touch(Time{}, 10);
    clients.insert(std::move(next));
    EXPECT_EQ(old % kCapacity, current % kCapacity);
    EXPECT_EQ(clients.find(old), nullptr);
    EXPECT_EQ(clients.due(Time{} + Milliseconds(1)), nullptr);
    EXPECT_FALSE(clients.close(old));
    ASSERT_NE(clients.find(current), nullptr);
    EXPECT_EQ(clients.find(current)->pending, 0u);
    EXPECT_EQ(clients.size(), 1u);
}

TEST(Network, AC19CancelledDeadlines) {
    Slots slots;
    Connections clients;
    Connection entry(Fd{}, slots.acquire());
    const auto id = entry.lease.id;
    entry.deadlines.touch(Time{}, 1000);
    entry.deadlines.sent(Time{}, 500, true, false);
    clients.insert(std::move(entry));
    auto& d = clients.find(id)->deadlines;
    const auto old_write = clients.earliest();
    d.sent(Time{} + Milliseconds(1), 500, false, true);
    clients.refresh(id, old_write, d.next());
    EXPECT_EQ(clients.due(old_write), nullptr);
    for (int i = 1; i <= 2000; ++i) {
        const auto old_idle = clients.earliest();
        d.touch(Time{} + Milliseconds(i), 1000);
        clients.refresh(id, old_idle, d.next());
        ASSERT_EQ(clients.due(old_idle), nullptr);
        ASSERT_EQ(clients.alarm_count(), 1u);
    }
    EXPECT_EQ(clients.due(Time{} + Milliseconds(3000)), clients.find(id));
}

TEST(Network, AC20CloseOrders) {
    Slots slots;
    Connections clients;
    std::array<int, 3> events{0, 1, 2};
    do {
        Connection entry(Fd{}, slots.acquire());
        const auto id = entry.lease.id;
        entry.deadlines.touch(Time{}, 10);
        ASSERT_TRUE(entry.enqueue("test", 4));
        clients.insert(std::move(entry));
        int ended = 0;
        for (int event : events) {
            if (event == 0 && clients.due(Time{} + Milliseconds(10))) {
                ended += clients.close(id);
            } else if (event == 1) {
                Inbox inbox;
                inbox.request_close(id);
                ended += clients.close(inbox.take().closing[id % kCapacity]);
            } else if (event == 2 && clients.find(id)) {
                ended += clients.close(id);
            }
        }
        EXPECT_EQ(ended, 1);
        EXPECT_EQ(clients.size(), 0u);
        EXPECT_EQ(clients.alarm_count(), 0u);
        EXPECT_FALSE(clients.close(id));
    } while (std::next_permutation(events.begin(), events.end()));
}

TEST(Network, AC20ConcurrentClose) {
    Slots slots;
    {
        Options options;
        options.idle_timeout_ms = 2;
        Shutdown stop;
        Worker worker(options, slots, stop);
        for (int i = 0; i < 40; ++i) {
            int pair[2];
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair), 0);
            Fd peer(pair[1]);
            const auto id = worker.submit(Fd(pair[0]));
            ASSERT_NE(id, 0u);
            std::thread closer([&worker, id] {
                worker.request_close(id);
                worker.request_close(id);
            });
            peer = Fd{};
            closer.join();
        }
    }
    std::vector<Slots::Lease> held;
    for (std::size_t i = 0; i < kCapacity; ++i) {
        held.push_back(slots.acquire());
        ASSERT_NE(held.back().id, 0u);
    }
}

TEST(Network, AC06SingleDeadline) {
    Shutdown stop;
    stop.request(Time{});
    stop.request(Time{} + Milliseconds(1000));
    EXPECT_FALSE(stop.expired(Time{} + Milliseconds(1999)));
    EXPECT_TRUE(stop.expired(Time{} + Milliseconds(2000)));
    EXPECT_EQ(stop.deadline(), Time{} + Milliseconds(2000));
}

TEST(Network, AC06OwnerReclaimsAtDeadline) {
    Slots slots;
    Shutdown stop;
    Worker worker(Options{}, slots, stop);
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    Fd server(pair[0]), peer(pair[1]);
    ASSERT_EQ(fcntl(server.get(), F_SETFL, O_NONBLOCK), 0);
    int capacity = 4096;
    timeval timeout{1, 0};
    ASSERT_EQ(setsockopt(server.get(), SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)), 0);
    ASSERT_EQ(setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    std::string data(60000, 'x');
    ASSERT_EQ(write(peer.get(), data.data(), data.size()), ssize_t(data.size()));
    worker.submit(std::move(server));
    ASSERT_EQ(recv(peer.get(), data.data(), 1, MSG_PEEK), 1);
    stop.request(Clock::now() - std::chrono::seconds(3));
    worker.wake_for_stop();
    ssize_t count;
    do {
        count = read(peer.get(), data.data(), data.size());
    } while (count > 0);
    EXPECT_EQ(count, 0);
}

}  // namespace
}  // namespace streamrelay
