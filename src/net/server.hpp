#pragma once

#include <cstdint>

namespace streamrelay {

struct Options {
    std::uint16_t port = 0;
    int workers = 2;
    int idle_timeout_ms = 30000;
    int write_timeout_ms = 5000;
};

void serve(const Options& options);

}  // namespace streamrelay
