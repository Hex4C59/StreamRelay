#include "media/stream_hub.hpp"
#include "net/server.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/hls/hls_manager.hpp"
#include "protocol/rtmp/chunk.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"

#include <charconv>
#include <cstdint>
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
    options.http_port = 8080;
    options.enable_http = true;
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
        if (key != "--port" && key != "--http-port" && key != "--workers" &&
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
        const bool is_port = (key == "--port" || key == "--http-port");
        const int maximum = is_port ? 65535 : key == "--workers" ? 32 : 3600000;
        if (parsed.ec != std::errc{} || parsed.ptr != end ||
            value < (is_port ? 0 : 1) || value > maximum) {
            throw std::invalid_argument("invalid value for " + key);
        }
        if (key == "--port") {
            options.port = static_cast<std::uint16_t>(value);
        } else if (key == "--http-port") {
            options.http_port = static_cast<std::uint16_t>(value);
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
        auto hub = std::make_shared<streamrelay::media::StreamHub>();
        auto hls = std::make_shared<streamrelay::hls::HlsManager>();

        streamrelay::rtmp::MediaObserver media_observer =
            [hub, hls](const streamrelay::rtmp::StreamKey& key, std::uint64_t generation,
                       const streamrelay::rtmp::RtmpMessage& msg) {
                const auto* data = reinterpret_cast<const std::uint8_t*>(msg.payload.data());
                const std::size_t size = msg.payload.size();
                const std::string key_str = key.to_string();
                if (msg.type_id == streamrelay::rtmp::kMsgVideo) {
                    (void)hub->on_video_tag(key_str, generation, msg.timestamp, data, size);
                    (void)hls->on_video_tag(key_str, generation, msg.timestamp, data, size);
                } else if (msg.type_id == streamrelay::rtmp::kMsgAudio) {
                    (void)hub->on_audio_tag(key_str, generation, msg.timestamp, data, size);
                    (void)hls->on_audio_tag(key_str, generation, msg.timestamp, data, size);
                } else if (msg.type_id == streamrelay::rtmp::kMsgDataAmf0) {
                    (void)hub->on_metadata_tag(key_str, generation, msg.timestamp, data, size);
                }
            };

        streamrelay::rtmp::PublishLifecycleObserver lifecycle_observer =
            [hub, hls](const streamrelay::rtmp::StreamKey& key, std::uint64_t generation,
                       bool started) {
                const std::string key_str = key.to_string();
                if (started) {
                    (void)hub->on_publish_start(key_str, generation);
                    hls->on_publish_start(key_str, generation);
                } else {
                    (void)hub->on_publish_stop(key_str, generation);
                    hls->on_publish_stop(key_str, generation);
                }
            };

        auto on_tick = [hub]() { (void)hub->sweep_expired_waiters(); };

        streamrelay::serve(
            options,
            streamrelay::rtmp::make_rtmp_session_factory(registry, std::move(media_observer),
                                                         std::move(lifecycle_observer)),
            streamrelay::flv::make_http_flv_session_factory(
                hub, std::chrono::milliseconds(5000), {}, hls),
            std::move(on_tick));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "START_FAILED " << error.what() << '\n';
        return 1;
    }
}
