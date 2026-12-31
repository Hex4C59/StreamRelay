#include "protocol/flv/http_session.hpp"

#include "protocol/flv/muxer.hpp"
#include "protocol/rtmp/stream_key.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string>
#include <utility>

namespace streamrelay::flv {
namespace {

std::string to_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::string build_http_binary_headers(std::string_view content_type, std::size_t content_length,
                                      std::string_view cache_control) {
    std::string resp = "HTTP/1.1 200 OK\r\n";
    resp.append("Content-Type: ");
    resp.append(content_type.data(), content_type.size());
    resp.append("\r\nContent-Length: " + std::to_string(content_length) + "\r\n");
    resp.append("Cache-Control: ");
    resp.append(cache_control.data(), cache_control.size());
    resp.append("\r\nAccess-Control-Allow-Origin: *\r\n");
    resp.append("Connection: close\r\n\r\n");
    return resp;
}

}  // namespace

HttpParseStatus HttpRequestParser::feed(std::string_view data, HttpRequest& out) {
    if (buffer_.size() + data.size() > kMaxHttpHeaderBytes) {
        return HttpParseStatus::kError;
    }
    buffer_.append(data.data(), data.size());

    const std::size_t end_pos = buffer_.find("\r\n\r\n");
    if (end_pos == std::string::npos) {
        return HttpParseStatus::kNeedMore;
    }

    const std::string_view head(buffer_.data(), end_pos);
    const std::size_t first_line_end = head.find("\r\n");
    const std::string_view req_line =
        first_line_end == std::string_view::npos ? head : head.substr(0, first_line_end);

    const std::size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        return HttpParseStatus::kError;
    }
    const std::size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 <= sp1 + 1) {
        return HttpParseStatus::kError;
    }

    const std::string_view method = req_line.substr(0, sp1);
    const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = req_line.substr(sp2 + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return HttpParseStatus::kError;
    }
    for (unsigned char c : target) {
        if (c < 0x21 || c == 0x7F) {
            return HttpParseStatus::kError;
        }
    }

    HttpRequest req;
    req.method.assign(method.data(), method.size());
    req.target.assign(target.data(), target.size());
    bool seen_host = false;
    bool seen_relay_token = false;

    if (first_line_end != std::string_view::npos) {
        std::size_t pos = first_line_end + 2;
        while (pos < head.size()) {
            const std::size_t nl = head.find("\r\n", pos);
            const std::string_view line =
                nl == std::string_view::npos ? head.substr(pos) : head.substr(pos, nl - pos);
            pos = nl == std::string_view::npos ? head.size() : nl + 2;

            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                return HttpParseStatus::kError;
            }
            const std::string name = to_lower(trim_ws(line.substr(0, colon)));
            if (name == "host") {
                if (seen_host) {
                    return HttpParseStatus::kError;
                }
                seen_host = true;
                const std::string_view value = trim_ws(line.substr(colon + 1));
                std::string host_only;
                bool is_ip = false;
                if (!rtmp::parse_authority(value, host_only, is_ip)) {
                    return HttpParseStatus::kError;
                }
                req.host.assign(value.data(), value.size());
            } else if (name == "x-relay-token") {
                if (seen_relay_token) {
                    return HttpParseStatus::kError;
                }
                seen_relay_token = true;
                const std::string_view value = trim_ws(line.substr(colon + 1));
                if (value.size() > 256) {
                    return HttpParseStatus::kError;
                }
                for (unsigned char c : value) {
                    if (c <= 0x20 || c == 0x7F) {
                        return HttpParseStatus::kError;
                    }
                }
                req.has_relay_token = true;
                req.relay_token.assign(value.data(), value.size());
            }
        }
    }

    out = std::move(req);
    buffer_.erase(0, end_pos + 4);
    return HttpParseStatus::kOk;
}

void HttpRequestParser::reset() {
    buffer_.clear();
}

bool normalize_http_stream_key(std::string_view host, std::string_view target,
                               std::string& out_key) {
    if (target.empty() || target.front() != '/') {
        return false;
    }
    const std::size_t qpos = target.find('?');
    const std::string_view path_only =
        qpos == std::string_view::npos ? target : target.substr(0, qpos);

    std::string_view trimmed = path_only;
    while (!trimmed.empty() && trimmed.front() == '/') {
        trimmed.remove_prefix(1);
    }
    const std::size_t slash = trimmed.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= trimmed.size()) {
        return false;
    }
    const std::string_view app = trimmed.substr(0, slash);
    const std::string_view stream = trimmed.substr(slash + 1);
    if (stream.find('/') != std::string_view::npos) {
        return false;
    }

    std::string tc_url = "rtmp://";
    if (!host.empty()) {
        std::string host_only;
        bool is_ip = false;
        if (!rtmp::parse_authority(host, host_only, is_ip)) {
            return false;
        }
        tc_url.append(host.data(), host.size());
    } else {
        tc_url.append("127.0.0.1");
    }
    tc_url.push_back('/');
    tc_url.append(app.data(), app.size());

    const auto key = rtmp::normalize_stream_key(tc_url, app, stream);
    if (!key) {
        return false;
    }
    out_key = key->to_string();
    return true;
}

HttpFlvSession::HttpFlvSession(std::shared_ptr<media::StreamHub> hub,
                               std::chrono::milliseconds wait_timeout,
                               media::SlowReaderConfig slow_reader_config,
                               std::shared_ptr<hls::HlsManager> hls,
                               EdgeRelayHooks relay_hooks,
                               std::shared_ptr<streamrelay::access::GrantStore> grants)
    : hub_(std::move(hub)),
      wait_timeout_(wait_timeout),
      slow_reader_config_(slow_reader_config),
      hls_(std::move(hls)),
      relay_hooks_(std::move(relay_hooks)),
      grants_(std::move(grants)) {}

HttpFlvSession::~HttpFlvSession() {
    on_close();
}

void HttpFlvSession::on_open(const SessionContext& ctx) {
    ctx_ = ctx;
}

void HttpFlvSession::unsubscribe_if_needed() {
    if (subscribed_.exchange(false, std::memory_order_acq_rel) && hub_ && !stream_key_.empty() &&
        subscriber_id_ != 0) {
        hub_->unsubscribe(stream_key_, subscriber_id_);
    }
}

void HttpFlvSession::release_relay_if_needed() {
    if (relay_acquired_.exchange(false, std::memory_order_acq_rel) && relay_hooks_.release_flv &&
        !stream_key_.empty()) {
        relay_hooks_.release_flv(stream_key_);
    }
}

void HttpFlvSession::on_close() {
    closed_.store(true, std::memory_order_release);
    alive_->store(false, std::memory_order_release);
    unsubscribe_if_needed();
    release_relay_if_needed();
    if (grants_ && !bound_token_.empty()) {
        grants_->detach(bound_token_, ctx_.connection_id);
        bound_token_.clear();
    }
}

bool HttpFlvSession::authorize(const HttpRequest& req, std::string_view stream_key,
                               bool allow_relay_header, ConnectionSink& sink) {
    // Unauthenticated mode keeps open access and ignores credential headers/queries alike.
    if (!grants_) return true;
    if (req.has_relay_token) {
        // Combining X-Relay-Token with ?token= is always an ambiguous request (400).
        if (!access::token_from_query(req.target).empty()) {
            sink.send(build_http_simple_response(400, "Bad Request", "ambiguous relay credential\n"));
            return false;
        }
        // X-Relay-Token only authenticates HTTP-FLV; HLS still requires a watch ticket (403).
        if (!allow_relay_header) {
            sink.send(build_http_simple_response(403, "Forbidden", "relay token not allowed for hls\n"));
            return false;
        }
        if (req.relay_token.empty()) {
            sink.send(build_http_simple_response(403, "Forbidden", "invalid relay token\n"));
            return false;
        }
        if (grants_) {
            if (!grants_->authorize(req.relay_token, stream_key, access::Purpose::kRelay, ctx_)) {
                sink.send(build_http_simple_response(403, "Forbidden", "invalid relay token\n"));
                return false;
            }
            bound_token_.assign(req.relay_token);
        }
        return true;
    }
    if (!grants_) return true;
    const auto token = access::token_from_query(req.target);
    if (!grants_->authorize(token, stream_key, access::Purpose::kWatch, ctx_)) {
        sink.send(build_http_simple_response(403, "Forbidden", "invalid watch token\n"));
        return false;
    }
    bound_token_.assign(token);
    return true;
}

SessionAction HttpFlvSession::handle_hls_playlist(const HttpRequest& req,
                                                  std::string_view path_only,
                                                  ConnectionSink& sink) {
    if (path_only.empty() || path_only.front() != '/' || path_only.find("..") != std::string_view::npos) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls path\n"));
        return SessionAction::kClose;
    }

    std::string_view trimmed = path_only;
    while (!trimmed.empty() && trimmed.front() == '/') {
        trimmed.remove_prefix(1);
    }

    std::string stream_target;
    std::string segment_prefix;
    if (ends_with(trimmed, "/index.m3u8")) {
        const std::string_view base = trimmed.substr(0, trimmed.size() - std::string_view("/index.m3u8").size());
        stream_target.push_back('/');
        stream_target.append(base.data(), base.size());
        segment_prefix.clear();
    } else if (ends_with(trimmed, ".m3u8")) {
        const std::string_view base = trimmed.substr(0, trimmed.size() - std::string_view(".m3u8").size());
        const std::size_t slash = base.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= base.size() ||
            base.find('/', slash + 1) != std::string_view::npos) {
            sink.send(build_http_simple_response(400, "Bad Request", "invalid hls playlist path\n"));
            return SessionAction::kClose;
        }
        stream_target.push_back('/');
        stream_target.append(base.data(), base.size());
        segment_prefix.assign(base.data() + slash + 1, base.size() - slash - 1);
        segment_prefix.push_back('/');
    } else {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls playlist path\n"));
        return SessionAction::kClose;
    }

    std::string key;
    if (!normalize_http_stream_key(req.host, stream_target, key)) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid stream path\n"));
        return SessionAction::kClose;
    }
    if (!authorize(req, key, /*allow_relay_header=*/false, sink)) {
        return SessionAction::kClose;
    }

    if (!hls_) {
        sink.send(build_http_simple_response(404, "Not Found", "hls not enabled\n"));
        return SessionAction::kClose;
    }

    if (relay_hooks_.touch_hls &&
        relay_hooks_.touch_hls(key) != RelayAcquireResult::kOk) {
        sink.send(build_http_simple_response(503, "Service Unavailable", "relay concurrency limit\n"));
        return SessionAction::kClose;
    }

    std::string segment_suffix;
    if (grants_) {
        const std::string_view token = streamrelay::access::token_from_query(req.target);
        segment_suffix = "?token=";
        segment_suffix.append(token);
    }
    const auto playlist = hls_->get_playlist(key, segment_prefix, segment_suffix);
    if (!playlist.has_value()) {
        if (relay_hooks_.is_pulling && relay_hooks_.is_pulling(key)) {
            const std::string body = "playlist warming up\n";
            std::string resp = "HTTP/1.1 503 Service Unavailable\r\n";
            resp.append("Content-Type: text/plain\r\n");
            resp.append("Content-Length: " + std::to_string(body.size()) + "\r\n");
            resp.append("Retry-After: 1\r\n");
            resp.append("Access-Control-Allow-Origin: *\r\n");
            resp.append("Connection: close\r\n\r\n");
            resp.append(body);
            sink.send(resp);
            return SessionAction::kClose;
        }
        sink.send(build_http_simple_response(404, "Not Found", "playlist not ready\n"));
        return SessionAction::kClose;
    }

    std::string resp = build_http_binary_headers("application/vnd.apple.mpegurl", playlist->size(),
                                                 "no-cache");
    resp.append(*playlist);
    sink.send(resp);
    return SessionAction::kClose;
}

SessionAction HttpFlvSession::handle_hls_segment(const HttpRequest& req,
                                                 std::string_view path_only,
                                                 ConnectionSink& sink) {
    if (path_only.empty() || path_only.front() != '/' || path_only.find("..") != std::string_view::npos) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls segment path\n"));
        return SessionAction::kClose;
    }

    std::string_view trimmed = path_only;
    while (!trimmed.empty() && trimmed.front() == '/') {
        trimmed.remove_prefix(1);
    }

    const std::size_t slash1 = trimmed.find('/');
    if (slash1 == std::string_view::npos || slash1 == 0) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls segment path\n"));
        return SessionAction::kClose;
    }
    const std::size_t slash2 = trimmed.find('/', slash1 + 1);
    if (slash2 == std::string_view::npos || slash2 <= slash1 + 1 || slash2 + 1 >= trimmed.size() ||
        trimmed.find('/', slash2 + 1) != std::string_view::npos) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls segment path\n"));
        return SessionAction::kClose;
    }

    const std::string_view seg_file = trimmed.substr(slash2 + 1);
    if (!ends_with(seg_file, ".ts") || seg_file.size() <= 3) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls segment name\n"));
        return SessionAction::kClose;
    }
    const std::string_view seq_str = seg_file.substr(0, seg_file.size() - 3);
    std::uint64_t seq = 0;
    const auto parsed = std::from_chars(seq_str.data(), seq_str.data() + seq_str.size(), seq);
    if (parsed.ec != std::errc{} || parsed.ptr != seq_str.data() + seq_str.size()) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid hls sequence\n"));
        return SessionAction::kClose;
    }

    std::string stream_target = "/";
    stream_target.append(trimmed.data(), slash2);

    std::string key;
    if (!normalize_http_stream_key(req.host, stream_target, key)) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid stream path\n"));
        return SessionAction::kClose;
    }
    if (!authorize(req, key, /*allow_relay_header=*/false, sink)) {
        return SessionAction::kClose;
    }

    if (!hls_) {
        sink.send(build_http_simple_response(404, "Not Found", "hls not enabled\n"));
        return SessionAction::kClose;
    }

    if (relay_hooks_.touch_hls &&
        relay_hooks_.touch_hls(key) != RelayAcquireResult::kOk) {
        sink.send(build_http_simple_response(503, "Service Unavailable", "relay touch failed\n"));
        return SessionAction::kClose;
    }

    auto seg = hls_->get_segment(key, seq);
    if (!seg) {
        sink.send(build_http_simple_response(404, "Not Found", "segment not found\n"));
        return SessionAction::kClose;
    }

    std::string hdr = build_http_binary_headers("video/mp2t", seg->size(), "public, max-age=10");
    if (ctx_.post_task) {
        auto alive = alive_;
        const bool ok = ctx_.post_task([alive, hdr = std::move(hdr), seg = std::move(seg)](
                                           ConnectionWriter& writer) mutable {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            writer.push_unit(encode_raw_bytes_unit(std::move(hdr), /*droppable=*/false));
            SendUnit body;
            body.owner = seg;
            body.payload_data = reinterpret_cast<const char*>(seg->data());
            body.payload_size = seg->size();
            body.droppable = false;
            writer.push_unit(std::move(body));
            writer.close_after_flush();
        });
        if (!ok) {
            return SessionAction::kClose;
        }
        return SessionAction::kContinue;
    }

    // Synchronous fallback for unit tests using only ConnectionSink.
    sink.send(hdr);
    sink.send(std::string_view(reinterpret_cast<const char*>(seg->data()), seg->size()));
    return SessionAction::kClose;
}

SessionAction HttpFlvSession::on_data(std::string_view data, ConnectionSink& sink) {
    if (closed_.load(std::memory_order_acquire)) {
        return SessionAction::kClose;
    }
    if (header_received_) {
        // Ignore extra client bytes once streaming/waiting has started.
        return SessionAction::kContinue;
    }

    HttpRequest req;
    const HttpParseStatus status = parser_.feed(data, req);
    if (status == HttpParseStatus::kNeedMore) {
        return SessionAction::kContinue;
    }
    if (status == HttpParseStatus::kError) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid http request\n"));
        return SessionAction::kClose;
    }

    header_received_ = true;

    if (req.method == "OPTIONS") {
        sink.send(build_http_simple_response(204, "No Content"));
        return SessionAction::kClose;
    }
    if (req.method != "GET") {
        sink.send(build_http_simple_response(405, "Method Not Allowed", "only GET supported\n"));
        return SessionAction::kClose;
    }

    const std::size_t qpos = req.target.find('?');
    const std::string_view path_only =
        qpos == std::string::npos ? std::string_view(req.target)
                                  : std::string_view(req.target.data(), qpos);
    if (ends_with(path_only, ".m3u8")) {
        return handle_hls_playlist(req, path_only, sink);
    }
    if (ends_with(path_only, ".ts")) {
        return handle_hls_segment(req, path_only, sink);
    }

    std::string key;
    if (!normalize_http_stream_key(req.host, req.target, key)) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid stream path\n"));
        return SessionAction::kClose;
    }
    stream_key_ = key;
    if (!authorize(req, key, /*allow_relay_header=*/true, sink)) {
        stream_key_.clear();
        return SessionAction::kClose;
    }

    if (relay_hooks_.acquire_flv) {
        const RelayAcquireResult acq = relay_hooks_.acquire_flv(stream_key_);
        if (acq != RelayAcquireResult::kOk) {
            const char* reason = acq == RelayAcquireResult::kUpstreamDenied
                                     ? "upstream denied\n"
                                     : "relay concurrency limit\n";
            sink.send(build_http_simple_response(503, "Service Unavailable", reason));
            stream_key_.clear();
            return SessionAction::kClose;
        }
        relay_acquired_.store(true, std::memory_order_release);
    }

    auto alive = alive_;
    auto streaming = streaming_;

    if (ctx_.post_task) {
        auto post_task = ctx_.post_task;
        auto policy = std::make_shared<media::SlowReaderPolicy>(slow_reader_config_);

        auto on_ready = [alive, streaming](std::uint64_t) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            streaming->store(true, std::memory_order_release);
        };

        const auto push_packet = [alive](ConnectionWriter& writer,
                                    const std::shared_ptr<media::SlowReaderPolicy>& policy,
                                    const media::MediaPacket& pkt) {
            const auto decision = policy->on_packet(pkt, writer.queued_bytes());
            if (decision.disconnect) {
                alive->store(false, std::memory_order_release);
                writer.close_now(
                    media::slow_reader_disconnect_reason_name(decision.disconnect_reason));
                return;
            }
            if (decision.drop_pending_units) {
                (void)writer.drop_pending_droppable();
            }
            if (decision.resend_video_config && policy->latest_video_config().has_value()) {
                SendUnit cfg_unit;
                if (encode_flv_tag_unit(*policy->latest_video_config(), cfg_unit,
                                        /*droppable=*/false, decision.config_dts_ms)) {
                    writer.push_unit(std::move(cfg_unit));
                }
            }
            if (decision.resend_audio_config && policy->latest_audio_config().has_value()) {
                SendUnit cfg_unit;
                if (encode_flv_tag_unit(*policy->latest_audio_config(), cfg_unit,
                                        /*droppable=*/false, decision.config_dts_ms)) {
                    writer.push_unit(std::move(cfg_unit));
                }
            }
            if (decision.send_packet) {
                const bool droppable = (pkt.kind == media::PacketKind::kMediaFrame);
                SendUnit unit;
                if (encode_flv_tag_unit(pkt, unit, droppable, decision.output_dts_ms)) {
                    writer.push_unit(std::move(unit));
                }
            }
        };

        auto on_snapshot = [alive, post_task, policy, push_packet](
                               const media::GopSnapshot& snapshot) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            (void)post_task([alive, policy, snapshot, push_packet](ConnectionWriter& writer) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                std::string head = build_http_flv_response_headers();
                std::string flv_hdr;
                encode_flv_header(flv_hdr);
                encode_http_chunk(flv_hdr, head);
                writer.push_unit(encode_raw_bytes_unit(std::move(head), /*droppable=*/false));
                if (snapshot.metadata) {
                    push_packet(writer, policy, *snapshot.metadata);
                }
                if (snapshot.video_config) {
                    push_packet(writer, policy, *snapshot.video_config);
                }
                if (snapshot.audio_config) {
                    push_packet(writer, policy, *snapshot.audio_config);
                }
                for (const auto& pkt : snapshot.packets) {
                    push_packet(writer, policy, pkt);
                }
            });
        };

        auto on_packet = [alive, post_task, policy, push_packet](const media::MediaPacket& pkt) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            (void)post_task([alive, policy, pkt, push_packet](ConnectionWriter& writer) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                push_packet(writer, policy, pkt);
            });
        };

        auto on_end = [alive, streaming, post_task](std::uint64_t) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            (void)post_task([alive, streaming](ConnectionWriter& writer) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (streaming->load(std::memory_order_acquire)) {
                    writer.push_unit(encode_raw_bytes_unit(std::string(http_chunk_terminator()),
                                                           /*droppable=*/false));
                } else {
                    // No 200 response header has been sent yet: emit a valid HTTP status response.
                    writer.push_unit(encode_raw_bytes_unit(
                        build_http_simple_response(503, "Service Unavailable",
                                                   "stream ended before ready\n"),
                        /*droppable=*/false));
                }
                writer.close_after_flush();
            });
        };

        auto on_timeout = [alive, post_task]() {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            (void)post_task([alive](ConnectionWriter& writer) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                writer.push_unit(encode_raw_bytes_unit(
                    build_http_simple_response(504, "Gateway Timeout", "stream start timeout\n"),
                    /*droppable=*/false));
                writer.close_after_flush();
            });
        };

        const auto res = hub_->subscribe_async(stream_key_, std::move(on_ready),
                                               std::move(on_packet), std::move(on_end),
                                               std::move(on_timeout), wait_timeout_,
                                               std::move(on_snapshot));
        if (res.status == media::AsyncSubscribeStatus::kNotFound ||
            res.status == media::AsyncSubscribeStatus::kStreamEnded) {
            release_relay_if_needed();
            sink.send(build_http_simple_response(404, "Not Found", "stream not found\n"));
            return SessionAction::kClose;
        }

        subscriber_id_ = res.subscriber_id;
        subscribed_.store(true, std::memory_order_release);
        if (res.status == media::AsyncSubscribeStatus::kSubscribed) {
            streaming_->store(true, std::memory_order_release);
        }
        return SessionAction::kContinue;
    }

    // Legacy fallback for unit tests that inject only ctx_.post.
    auto post = ctx_.post;
    auto send_fn = [alive, post](std::string bytes, bool close_after) {
        if (!alive->load(std::memory_order_acquire) || !post) {
            return false;
        }
        return post(std::move(bytes), close_after);
    };

    auto on_ready = [alive, streaming, send_fn](std::uint64_t) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        streaming->store(true, std::memory_order_release);
        std::string head = build_http_flv_response_headers();
        std::string flv_hdr;
        encode_flv_header(flv_hdr);
        encode_http_chunk(flv_hdr, head);
        (void)send_fn(std::move(head), false);
    };

    auto on_packet = [alive, send_fn](const media::MediaPacket& pkt) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        std::string tag;
        if (!encode_flv_tag(pkt, tag)) {
            return;
        }
        std::string chunk;
        encode_http_chunk(tag, chunk);
        (void)send_fn(std::move(chunk), false);
    };

    auto on_end = [alive, send_fn](std::uint64_t) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        (void)send_fn(std::string(http_chunk_terminator()), true);
    };

    auto on_timeout = [alive, send_fn]() {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        (void)send_fn(build_http_simple_response(504, "Gateway Timeout",
                                                 "stream start timeout\n"),
                      true);
    };

    const auto res = hub_->subscribe_async(stream_key_, std::move(on_ready), std::move(on_packet),
                                           std::move(on_end), std::move(on_timeout), wait_timeout_);
    if (res.status == media::AsyncSubscribeStatus::kNotFound ||
        res.status == media::AsyncSubscribeStatus::kStreamEnded) {
        release_relay_if_needed();
        sink.send(build_http_simple_response(404, "Not Found", "stream not found\n"));
        return SessionAction::kClose;
    }

    subscriber_id_ = res.subscriber_id;
    subscribed_.store(true, std::memory_order_release);
    if (res.status == media::AsyncSubscribeStatus::kSubscribed) {
        streaming_->store(true, std::memory_order_release);
    }
    return SessionAction::kContinue;
}

SessionFactory make_http_flv_session_factory(std::shared_ptr<media::StreamHub> hub,
                                             std::chrono::milliseconds wait_timeout,
                                             media::SlowReaderConfig slow_reader_config,
                                             std::shared_ptr<hls::HlsManager> hls,
                                             EdgeRelayHooks relay_hooks,
                                             std::shared_ptr<streamrelay::access::GrantStore> grants) {
    return [hub = std::move(hub), wait_timeout, slow_reader_config, hls = std::move(hls),
            relay_hooks = std::move(relay_hooks), grants = std::move(grants)] {
        return std::make_unique<HttpFlvSession>(hub, wait_timeout, slow_reader_config, hls,
                                                relay_hooks, grants);
    };
}

}  // namespace streamrelay::flv
