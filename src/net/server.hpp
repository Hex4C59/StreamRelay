#pragma once

#include "access/control.hpp"
#include "session.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <signal.h>
#include <string>

namespace streamrelay {

struct Options {
    std::uint16_t port = 0;
    std::uint16_t http_port = 8080;
    std::string listen_address = "127.0.0.1";
    bool enable_primary = true;
    bool enable_http = false;
    int workers = 2;
    int idle_timeout_ms = 30000;
    int write_timeout_ms = 5000;
    std::size_t http_output_limit = 2 * 1024 * 1024;
    std::string ready_scheme = "tcp";
    std::uint16_t control_port = 0;
    std::string control_token;
    std::uint16_t rtc_port = 0;
    int rtc_idle_timeout_ms = 30000;
};

using TickCallback = std::function<void()>;

// Call before starting auxiliary workers so only the signalfd consumes shutdown.
sigset_t block_shutdown_signals();

void serve(const Options& options, SessionFactory factory = make_echo_session_factory(),
           SessionFactory http_factory = {}, TickCallback on_tick = {},
           std::shared_ptr<access::GrantStore> grants = {},
           access::StreamStateQuery stream_state = {},
           access::RtcSessionStateQuery rtc_state = {});

}  // namespace streamrelay
