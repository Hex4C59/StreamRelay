#pragma once

#include "buffer.hpp"
#include "deadlines.hpp"
#include "fd.hpp"
#include "send_queue.hpp"
#include "session.hpp"
#include "slots.hpp"

#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

namespace streamrelay {

constexpr std::size_t kInputLimit = 64 * 1024;
constexpr std::size_t kOutputLimit = 256 * 1024;
constexpr std::size_t kHttpOutputLimit = 2 * 1024 * 1024;

constexpr std::size_t kIoBudget = 64 * 1024;

struct Connection {
    explicit Connection(Fd socket, Slots::Lease slot = {},
                        std::size_t output_limit = kOutputLimit,
                        std::uint8_t kind = 0)
        : fd(std::move(socket)),
          lease(std::move(slot)),
          output(output_limit),
          listener_kind(kind) {}

    Connection(Connection&&) noexcept = default;
    Connection& operator=(Connection&&) noexcept = delete;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    ~Connection() { close_session(); }

    void close_session() {
        if (session) {
            auto owned = std::move(session);
            owned->on_close();
        }
    }

    Fd fd;
    Slots::Lease lease;
    Deadlines deadlines;
    Buffer output;
    SendQueue send_queue;
    std::unique_ptr<Session> session;
    std::uint8_t listener_kind = 0;
    std::uint32_t pending = 0;
    bool blocked = false;
    bool eof = false;

    bool has_pending_output() const noexcept {
        return output.size() > 0 || !send_queue.empty();
    }

    std::size_t total_queued_bytes() const noexcept {
        return output.size() + send_queue.size();
    }

    bool enqueue(const char* data, std::size_t size) {
        char* dest = output.reserve_tail(size);
        if (!dest) {
            return false;
        }
        std::memcpy(dest, data, size);
        output.commit(size);
        return true;
    }

    template <class Send>
    bool flush(Send send, std::size_t budget = kIoBudget) {
        while (budget && output.size() && !blocked) {
            auto sent = send(output.data(), std::min(budget, output.size()));
            if (sent > 0) {
                output.consume(sent);
                budget -= sent;
            } else if (sent < 0 && errno == EAGAIN) {
                blocked = true;
            } else if (sent >= 0 || errno != EINTR) {
                return false;
            }
        }
        return true;
    }

    template <class Writev>
    bool flush_send_queue(Writev&& writev_fn, std::size_t budget, std::size_t& bytes_sent) {
        bytes_sent = 0;
        if (budget == 0 || send_queue.empty() || blocked) {
            return true;
        }
        return send_queue.flush(std::forward<Writev>(writev_fn), budget, blocked, bytes_sent);
    }
};

}  // namespace streamrelay
