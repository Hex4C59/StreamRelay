#pragma once

#include "net/send_queue.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace streamrelay {

// Interface exposed only on the connection's owning Worker thread while servicing a posted task.
class ConnectionWriter {
public:
    virtual ~ConnectionWriter() = default;
    virtual std::size_t queued_bytes() const = 0;
    virtual void push_unit(SendUnit unit) = 0;
    virtual DropResult drop_pending_droppable() = 0;
    virtual void close_after_flush() = 0;
    virtual void close_now(std::string_view reason) = 0;
};

using AsyncPostFn = std::function<bool(std::string data, bool close_after)>;
using AsyncTaskFn = std::function<void(ConnectionWriter&)>;
using AsyncPostTaskFn = std::function<bool(AsyncTaskFn task)>;
using AsyncCloseFn = std::function<void()>;

struct SessionContext {
    std::uint64_t connection_id = 0;
    AsyncPostFn post;
    AsyncPostTaskFn post_task;
    AsyncCloseFn close;
};

class ConnectionSink {
public:
    virtual ~ConnectionSink() = default;
    virtual bool send(std::string_view data) = 0;
};

enum class SessionAction {
    kContinue,
    kClose,
};

class Session {
public:
    virtual ~Session() = default;
    virtual void on_open(const SessionContext&) {}
    virtual SessionAction on_data(std::string_view data, ConnectionSink& sink) = 0;
    virtual void on_close() {}
    virtual bool exempt_idle_timeout() const { return false; }
};

using SessionFactory = std::function<std::unique_ptr<Session>()>;

// Built-in echo session used by network-layer unit tests.
class EchoSession final : public Session {
public:
    SessionAction on_data(std::string_view data, ConnectionSink& sink) override {
        return sink.send(data) ? SessionAction::kContinue : SessionAction::kClose;
    }
};

inline SessionFactory make_echo_session_factory() {
    return [] { return std::make_unique<EchoSession>(); };
}

}  // namespace streamrelay
