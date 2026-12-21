#include "net/server.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"

#include <charconv>
#include <exception>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

streamrelay::Options parse_options(int argc, char** argv) {
    streamrelay::Options options;
    options.port = 1935;
    options.ready_scheme = "rtmp";
    std::set<std::string> seen;
    for (int i = 1; i < argc; ++i) {
        const std::string key = argv[i];
        if (!seen.insert(key).second) {
            throw std::invalid_argument("duplicate " + key);
        }
        if (key == "--rtmp") {
            continue;
        }
        if (key != "--port" && key != "--workers" &&
            key != "--idle-timeout-ms" && key != "--write-timeout-ms") {
            throw std::invalid_argument("unknown option " + key);
        }
        if (++i == argc) {
            throw std::invalid_argument("missing value for " + key);
        }
        const std::string_view text(argv[i]);
        int value = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        const int maximum = key == "--port" ? 65535 : key == "--workers" ? 32 : 3600000;
        if (parsed.ec != std::errc{} || parsed.ptr != end ||
            value < (key == "--port" ? 0 : 1) || value > maximum) {
            throw std::invalid_argument("invalid value for " + key);
        }
        if (key == "--port") {
            options.port = static_cast<std::uint16_t>(value);
        } else if (key == "--workers") {
            options.workers = value;
        } else if (key == "--idle-timeout-ms") {
            options.idle_timeout_ms = value;
        } else {
            options.write_timeout_ms = value;
        }
    }
    if (!seen.count("--rtmp")) {
        throw std::invalid_argument("missing --rtmp");
    }
    return options;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        auto options = parse_options(argc, argv);
        auto registry = std::make_shared<streamrelay::rtmp::PublishRegistry>();
        streamrelay::serve(options, streamrelay::rtmp::make_rtmp_session_factory(registry));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "START_FAILED " << error.what() << '\n';
        return 1;
    }
}
