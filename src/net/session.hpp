#pragma once

#include <functional>
#include <memory>
#include <string_view>

namespace streamrelay {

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
    virtual SessionAction on_data(std::string_view data, ConnectionSink& sink) = 0;
    virtual void on_close() {}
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
