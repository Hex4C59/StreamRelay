#pragma once

#include "session.hpp"

#include <cstdint>
#include <string>

namespace streamrelay {

struct Options {
    std::uint16_t port = 0;
    int workers = 2;
    int idle_timeout_ms = 30000;
    int write_timeout_ms = 5000;
    std::string ready_scheme = "tcp";
};

void serve(const Options& options, SessionFactory factory = make_echo_session_factory());

}  // namespace streamrelay
