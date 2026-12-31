#include "access/control.hpp"
#include "cluster/edge_relay.hpp"
#include "cluster/http_flv_upstream.hpp"
#include "media/stream_hub.hpp"
#include "net/server.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/hls/hls_manager.hpp"
#include "protocol/rtmp/chunk.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"
#include "rtc/rtc_server.hpp"

#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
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
    streamrelay::cluster::OriginTlsConfig origin_tls;
    streamrelay::cluster::EdgeRelayConfig relay_config;
    std::string origin_relay_token;
    std::string grant_state_path;
    bool has_control_port = false;
    bool has_control_token = false;
    bool has_rtc_port = false;
    bool has_rtc_idle_timeout = false;
    bool has_origin_tls = false;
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

std::string parse_listen_ipv4(std::string_view text) {
    in_addr addr{};
    if (text.empty() || text.size() > 15 ||
        inet_pton(AF_INET, std::string(text).c_str(), &addr) != 1) {
        throw std::invalid_argument("invalid value for --listen (expected IPv4 address)");
    }
    // inet_pton on glibc rejects non-canonical short forms like "127.1"; re-format to be certain.
    char canonical[INET_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET, &addr, canonical, sizeof(canonical)) == nullptr || text != canonical) {
        throw std::invalid_argument("invalid value for --listen (expected canonical IPv4 address)");
    }
    return std::string(text);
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
        if (key == "--origin-tls") {
            cfg.has_origin_tls = true;
            cfg.origin_tls.enabled = true;
            continue;
        }
        if (key != "--role" && key != "--origin" && key != "--origin-grace-ms" &&
            key != "--origin-max-concurrent" && key != "--origin-relay-token" &&
            key != "--origin-ca" && key != "--origin-server-name" && key != "--grant-state" &&
            key != "--port" && key != "--http-port" &&
            key != "--listen" && key != "--workers" && key != "--idle-timeout-ms" &&
            key != "--write-timeout-ms" && key != "--control-port" && key != "--control-token" &&
            key != "--rtc-port" && key != "--rtc-idle-timeout-ms") {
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
        } else if (key == "--origin-relay-token") {
            if (text.empty()) {
                throw std::invalid_argument("empty --origin-relay-token");
            }
            cfg.origin_relay_token = std::string(text);
        } else if (key == "--origin-ca") {
            if (text.empty()) {
                throw std::invalid_argument("empty --origin-ca");
            }
            cfg.origin_tls.ca_file = std::string(text);
        } else if (key == "--origin-server-name") {
            if (text.empty()) {
                throw std::invalid_argument("empty --origin-server-name");
            }
            cfg.origin_tls.server_name = std::string(text);
        } else if (key == "--grant-state") {
            if (text.empty()) {
                throw std::invalid_argument("empty --grant-state");
            }
            cfg.grant_state_path = std::string(text);
        } else if (key == "--port") {
            has_port_flag = true;
            cfg.options.port = static_cast<std::uint16_t>(parse_int_in_range(text, 0, 65535, key));
        } else if (key == "--http-port") {
            cfg.options.http_port =
                static_cast<std::uint16_t>(parse_int_in_range(text, 0, 65535, key));
        } else if (key == "--listen") {
            cfg.options.listen_address = parse_listen_ipv4(text);
        } else if (key == "--workers") {
            cfg.options.workers = parse_int_in_range(text, 1, 32, key);
        } else if (key == "--idle-timeout-ms") {
            cfg.options.idle_timeout_ms = parse_int_in_range(text, 1, 3600000, key);
        } else if (key == "--write-timeout-ms") {
            cfg.options.write_timeout_ms = parse_int_in_range(text, 1, 3600000, key);
        } else if (key == "--control-port") {
            cfg.has_control_port = true;
            cfg.options.control_port =
                static_cast<std::uint16_t>(parse_int_in_range(text, 1, 65535, key));
        } else if (key == "--control-token") {
            cfg.has_control_token = true;
            cfg.options.control_token = std::string(text);
        } else if (key == "--rtc-port") {
            cfg.has_rtc_port = true;
            cfg.options.rtc_port =
                static_cast<std::uint16_t>(parse_int_in_range(text, 0, 65535, key));
        } else if (key == "--rtc-idle-timeout-ms") {
            cfg.has_rtc_idle_timeout = true;
            cfg.options.rtc_idle_timeout_ms = parse_int_in_range(text, 1, 3600000, key);
        }
    }

    if (const char* env_token = std::getenv("STREAMRELAY_CONTROL_TOKEN");
        env_token != nullptr && env_token[0] != '\0') {
        if (cfg.has_control_token && cfg.options.control_token != env_token) {
            throw std::invalid_argument("conflicting control token");
        }
        cfg.options.control_token = env_token;
        cfg.has_control_token = true;
    }
    if (const char* env_relay_token = std::getenv("STREAMRELAY_ORIGIN_RELAY_TOKEN");
        env_relay_token != nullptr && env_relay_token[0] != '\0') {
        if (cfg.role != ServerRole::kEdge) {
            throw std::invalid_argument("STREAMRELAY_ORIGIN_RELAY_TOKEN requires --role edge");
        }
        if (!cfg.origin_relay_token.empty() && cfg.origin_relay_token != env_relay_token) {
            throw std::invalid_argument("conflicting --origin-relay-token and environment token");
        }
        cfg.origin_relay_token = env_relay_token;
    }

    if (cfg.has_control_port != cfg.has_control_token) {
        throw std::invalid_argument("--control-port and --control-token must be provided together");
    }
    if (cfg.has_control_token && cfg.options.control_token.empty()) {
        throw std::invalid_argument("empty control token");
    }
    if (cfg.has_rtc_port && !cfg.has_control_port) {
        throw std::invalid_argument("--rtc-port requires --control-port and --control-token");
    }
    if (cfg.has_rtc_idle_timeout && !cfg.has_rtc_port) {
        throw std::invalid_argument("--rtc-idle-timeout-ms requires --rtc-port");
    }
    if (!cfg.grant_state_path.empty() && !cfg.has_control_port) {
        throw std::invalid_argument("--grant-state requires --control-port and --control-token");
    }
    const bool has_tls_option = cfg.has_origin_tls || !cfg.origin_tls.ca_file.empty() ||
                                !cfg.origin_tls.server_name.empty();
    if (cfg.role != ServerRole::kEdge && has_tls_option) {
        throw std::invalid_argument("origin TLS options require --role edge");
    }
    if (has_tls_option && !cfg.has_origin_tls) {
        throw std::invalid_argument("--origin-ca and --origin-server-name require --origin-tls");
    }
    if (cfg.has_origin_tls && cfg.origin_tls.ca_file.empty()) {
        throw std::invalid_argument("missing --origin-ca");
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
        if (has_origin_flag || has_edge_tuning || !cfg.origin_relay_token.empty()) {
            throw std::invalid_argument("origin relay options require --role edge");
        }
    }
    return cfg;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        auto cfg = parse_cli(argc, argv);
        streamrelay::block_shutdown_signals();
        auto hub = std::make_shared<streamrelay::media::StreamHub>();
        auto hls = std::make_shared<streamrelay::hls::HlsManager>();
        std::shared_ptr<streamrelay::access::GrantStore> grants;
        std::shared_ptr<streamrelay::rtc::RtcServer> rtc;
        if (cfg.has_control_port) {
            grants = std::make_shared<streamrelay::access::GrantStore>(cfg.grant_state_path);
            if (cfg.has_rtc_port) {
                streamrelay::rtc::RtcConfig rtc_config;
                rtc_config.port = cfg.options.rtc_port;
                rtc_config.listen_address = cfg.options.listen_address;
                rtc_config.idle_timeout =
                    std::chrono::milliseconds(cfg.options.rtc_idle_timeout_ms);
                rtc = std::make_shared<streamrelay::rtc::RtcServer>(rtc_config, grants);
                if (!rtc->started()) throw std::runtime_error(rtc->start_error());
                cfg.options.rtc_port = rtc->port();
            }
        }
        streamrelay::access::RtcSessionStateQuery rtc_state;
        if (rtc) {
            rtc_state = [rtc](const std::string& key) {
                const auto s = rtc->state(key);
                streamrelay::access::RtcSessionState out;
                out.publishers = s.publishers;
                out.subscribers = s.subscribers;
                out.receiving = s.receiving;
                out.generation = s.generation;
                out.rtp_packets = s.rtp_packets;
                out.dropped = s.dropped;
                return out;
            };
        }

        if (cfg.role == ServerRole::kEdge) {
            auto upstream = std::make_shared<streamrelay::cluster::TcpHttpFlvUpstream>(
                cfg.origin, cfg.origin_relay_token, cfg.origin_tls);
            auto relay = std::make_shared<streamrelay::cluster::EdgeRelayManager>(
                hub, hls, upstream, cfg.relay_config);

            auto map_acquire = [](streamrelay::cluster::AcquireStatus st) {
                using streamrelay::flv::RelayAcquireResult;
                if (st == streamrelay::cluster::AcquireStatus::kOk) return RelayAcquireResult::kOk;
                if (st == streamrelay::cluster::AcquireStatus::kUpstreamDenied) {
                    return RelayAcquireResult::kUpstreamDenied;
                }
                return RelayAcquireResult::kLimited;
            };
            streamrelay::flv::EdgeRelayHooks hooks;
            hooks.acquire_flv = [relay, map_acquire](const std::string& key) {
                return map_acquire(relay->acquire_flv(key));
            };
            hooks.release_flv = [relay](const std::string& key) { relay->release_flv(key); };
            hooks.touch_hls = [relay, map_acquire](const std::string& key) {
                return map_acquire(relay->touch_hls(key));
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
                    hub, std::chrono::milliseconds(5000), {}, hls, std::move(hooks), grants),
                std::move(on_tick), grants, {}, std::move(rtc_state));
            relay->shutdown();
            rtc.reset();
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

        auto on_tick = [hub, hls, grants, rtc_enabled = cfg.has_rtc_port,
                        next_release = std::chrono::steady_clock::time_point{}]() mutable {
            (void)hub->sweep_expired_waiters();
            if (!rtc_enabled || !grants) return;
            const auto now = std::chrono::steady_clock::now();
            if (now < next_release) return;
            next_release = now + std::chrono::milliseconds(200);
            hls->release_stopped_if([&](const std::string& key) {
                return grants->can_release_media(key);
            });
        };

        streamrelay::access::StreamStateQuery stream_state;
        if (grants) {
            stream_state = [hub, registry](const std::string& key_str) {
                streamrelay::access::StreamState state;
                state.ready = hub->is_stream_ready(key_str);
                state.subscribers = hub->subscriber_count(key_str);
                std::string normalized = key_str;
                const auto slash1 = normalized.find('/');
                if (slash1 == std::string::npos) return state;
                const auto slash2 = normalized.find('/', slash1 + 1);
                if (slash2 == std::string::npos) return state;
                const streamrelay::rtmp::StreamKey key{normalized.substr(0, slash1),
                                                       normalized.substr(slash1 + 1, slash2 - slash1 - 1),
                                                       normalized.substr(slash2 + 1)};
                const auto gen = registry->active_generation(key);
                state.publishing = gen.has_value();
                state.generation = gen.value_or(0);
                return state;
            };
        }

        streamrelay::serve(
            cfg.options,
            streamrelay::rtmp::make_rtmp_session_factory(registry, std::move(media_observer),
                                                         std::move(lifecycle_observer), grants),
            streamrelay::flv::make_http_flv_session_factory(
                hub, std::chrono::milliseconds(5000), {}, hls, {}, grants),
            std::move(on_tick), grants, std::move(stream_state), std::move(rtc_state));
        rtc.reset();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "START_FAILED " << error.what() << '\n';
        return 1;
    }
}
