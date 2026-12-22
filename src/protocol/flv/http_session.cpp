#include "protocol/flv/http_session.hpp"

#include "protocol/flv/muxer.hpp"
#include "protocol/rtmp/stream_key.hpp"

#include <algorithm>
#include <cctype>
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
                req.host = std::string(trim_ws(line.substr(colon + 1)));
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
                               std::chrono::milliseconds wait_timeout)
    : hub_(std::move(hub)), wait_timeout_(wait_timeout) {}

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

void HttpFlvSession::on_close() {
    closed_.store(true, std::memory_order_release);
    alive_->store(false, std::memory_order_release);
    unsubscribe_if_needed();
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

    std::string key;
    if (!normalize_http_stream_key(req.host, req.target, key)) {
        sink.send(build_http_simple_response(400, "Bad Request", "invalid stream path\n"));
        return SessionAction::kClose;
    }
    stream_key_ = key;

    auto alive = alive_;
    auto streaming = streaming_;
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
                                             std::chrono::milliseconds wait_timeout) {
    return [hub = std::move(hub), wait_timeout] {
        return std::make_unique<HttpFlvSession>(hub, wait_timeout);
    };
}

}  // namespace streamrelay::flv
