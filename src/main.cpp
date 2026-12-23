#include "cluster/edge_relay.hpp"
#include "cluster/http_flv_upstream.hpp"
#include "media/stream_hub.hpp"
#include "net/server.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/hls/hls_manager.hpp"
#include "protocol/rtmp/chunk.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

enum class ServerRole : std::uint8_t {
    kOrigin = 0,
    kEdge = 1,
};

struct CliConfig {
    ServerRole role = ServerRole::kOrigin;
    streamrelay::Options options;
    streamrelay::cluster::OriginEndpoint origin;
    streamrelay::cluster::EdgeRelayConfig relay_config;
};

int parse_int_in_range(std::string_view text, int minimum, int maximum, const std::string& key) {
    int value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < minimum || value > maximum) {
        throw std::invalid_argument("invalid value for " + key);
    }
    return value;
}

CliConfig parse_cli(int argc, char** argv) {
    CliConfig cfg;
    cfg.options.port = 1935;
    cfg.options.http_port = 8080;
    cfg.options.enable_primary = true;
    cfg.options.enable_http = true;
    cfg.options.ready_scheme = "rtmp";

    bool has_rtmp_flag = false;
    bool has_role_flag = false;
    bool has_origin_flag = false;
    bool has_port_flag = false;
    bool has_edge_tuning = false;
    std::set<std::string> seen;

    for (int i = 1; i < argc; ++i) {
        const std::string key = argv[i];
        if (!seen.insert(key).second) {
            throw std::invalid_argument("duplicate " + key);
        }
        if (key == "--rtmp") {
            has_rtmp_flag = true;
            continue;
        }
        if (key != "--role" && key != "--origin" && key != "--origin-grace-ms" &&
            key != "--origin-max-concurrent" && key != "--port" && key != "--http-port" &&
            key != "--workers" && key != "--idle-timeout-ms" && key != "--write-timeout-ms") {
            throw std::invalid_argument("unknown option " + key);
        }
        if (++i == argc) {
            throw std::invalid_argument("missing value for " + key);
        }
        const std::string_view text(argv[i]);
        if (key == "--role") {
            has_role_flag = true;
            if (text == "origin") {
                cfg.role = ServerRole::kOrigin;
            } else if (text == "edge") {
                cfg.role = ServerRole::kEdge;
            } else {
                throw std::invalid_argument("invalid value for --role");
            }
        } else if (key == "--origin") {
            has_origin_flag = true;
            if (!streamrelay::cluster::parse_origin_endpoint(text, cfg.origin)) {
                throw std::invalid_argument("invalid value for --origin");
            }
        } else if (key == "--origin-grace-ms") {
            has_edge_tuning = true;
            cfg.relay_config.grace_period =
                std::chrono::milliseconds(parse_int_in_range(text, 50, 300000, key));
        } else if (key == "--origin-max-concurrent") {
            has_edge_tuning = true;
            cfg.relay_config.max_concurrent_pulls =
                static_cast<std::size_t>(parse_int_in_range(text, 1, 1024, key));
        } else if (key == "--port") {
            has_port_flag = true;
            cfg.options.port = static_cast<std::uint16_t>(parse_int_in_range(text, 0, 65535, key));
        } else if (key == "--http-port") {
            cfg.options.http_port =
                static_cast<std::uint16_t>(parse_int_in_range(text, 0, 65535, key));
        } else if (key == "--workers") {
            cfg.options.workers = parse_int_in_range(text, 1, 32, key);
        } else if (key == "--idle-timeout-ms") {
            cfg.options.idle_timeout_ms = parse_int_in_range(text, 1, 3600000, key);
        } else if (key == "--write-timeout-ms") {
            cfg.options.write_timeout_ms = parse_int_in_range(text, 1, 3600000, key);
        }
    }

    if (!has_rtmp_flag && !has_role_flag) {
        throw std::invalid_argument("missing --rtmp or --role");
    }
    if (cfg.role == ServerRole::kEdge) {
        if (has_rtmp_flag) {
            throw std::invalid_argument("--rtmp conflicts with --role edge");
        }
        if (has_port_flag) {
            throw std::invalid_argument("--port is not allowed in edge mode");
        }
        if (!has_origin_flag) {
            throw std::invalid_argument("missing --origin for --role edge");
        }
        cfg.options.enable_primary = false;
        cfg.options.enable_http = true;
    } else {
        if (has_origin_flag || has_edge_tuning) {
            throw std::invalid_argument("origin relay options require --role edge");
        }
    }
    return cfg;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        auto cfg = parse_cli(argc, argv);
        auto hub = std::make_shared<streamrelay::media::StreamHub>();
        auto hls = std::make_shared<streamrelay::hls::HlsManager>();

        if (cfg.role == ServerRole::kEdge) {
            auto upstream = std::make_shared<streamrelay::cluster::TcpHttpFlvUpstream>(cfg.origin);
            auto relay = std::make_shared<streamrelay::cluster::EdgeRelayManager>(
                hub, hls, upstream, cfg.relay_config);

            streamrelay::flv::EdgeRelayHooks hooks;
            hooks.acquire_flv = [relay](const std::string& key) {
                return relay->acquire_flv(key) == streamrelay::cluster::AcquireStatus::kOk;
            };
            hooks.release_flv = [relay](const std::string& key) { relay->release_flv(key); };
            hooks.touch_hls = [relay](const std::string& key) {
                return relay->touch_hls(key) == streamrelay::cluster::AcquireStatus::kOk;
            };
            hooks.is_pulling = [relay](const std::string& key) {
                return relay->is_stream_pulling(key);
            };

            auto on_tick = [hub, relay]() {
                (void)hub->sweep_expired_waiters();
                relay->tick();
            };

            streamrelay::serve(
                cfg.options, {},
                streamrelay::flv::make_http_flv_session_factory(
                    hub, std::chrono::milliseconds(5000), {}, hls, std::move(hooks)),
                std::move(on_tick));
            relay->shutdown();
            return 0;
        }

        auto registry = std::make_shared<streamrelay::rtmp::PublishRegistry>();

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
            cfg.options,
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
