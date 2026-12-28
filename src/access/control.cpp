#include "access/control.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace streamrelay::access {

namespace {

constexpr std::size_t kMaxHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxBodyBytes = 4 * 1024;
constexpr int kIoTimeoutMs = 2000;

bool valid_scope(std::string_view scope) {
    return !scope.empty() && scope.size() <= 128 &&
           std::all_of(scope.begin(), scope.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':';
           });
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool append_escaped(std::string& out, std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.reserve(out.size() + value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return true;
}

std::string json_error(const char* code, const char* message) {
    std::string out = "{\"ok\":false,\"error\":\"";
    out.append(code);
    out.append("\",\"message\":\"");
    append_escaped(out, message);
    out.append("\"}");
    return out;
}

std::string http_response(int status, const char* reason, std::string_view body) {
    std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                       "\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    resp.append(body);
    return resp;
}

bool wait_readable(int fd, int timeout_ms) {
    pollfd pfd{fd, POLLIN, 0};
    const int rc = poll(&pfd, 1, timeout_ms);
    return rc > 0 && (pfd.revents & POLLIN) != 0;
}

bool read_headers(int fd, std::string& header_buf) {
    while (true) {
        const auto end = header_buf.find("\r\n\r\n");
        if (end != std::string::npos) return end + 4 <= kMaxHeaderBytes;
        if (header_buf.size() >= kMaxHeaderBytes) return false;
        if (!wait_readable(fd, kIoTimeoutMs)) return false;
        char buf[1024];
        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return false;
        header_buf.append(buf, static_cast<std::size_t>(n));
    }
}

bool read_body(int fd, const std::string& header_buf, std::string& body, std::size_t content_length) {
    if (content_length > kMaxBodyBytes) return false;
    const auto header_end = header_buf.find("\r\n\r\n") + 4;
    body.assign(header_buf.substr(header_end));
    if (body.size() > content_length) return false;
    while (body.size() < content_length) {
        if (!wait_readable(fd, kIoTimeoutMs)) return false;
        char buf[1024];
        const ssize_t n = recv(fd, buf, std::min(sizeof(buf), content_length - body.size()), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return false;
        body.append(buf, static_cast<std::size_t>(n));
    }
    body.resize(content_length);
    return true;
}

void send_all(int fd, std::string_view response) {
    std::size_t sent = 0;
    while (sent < response.size()) {
        const ssize_t n = send(fd, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        sent += static_cast<std::size_t>(n);
    }
}

}  // namespace

std::string_view token_from_query(std::string_view target) {
    const std::size_t qpos = target.find('?');
    if (qpos == std::string_view::npos) return {};
    std::string_view query = target.substr(qpos + 1);
    while (!query.empty()) {
        const std::size_t amp = query.find('&');
        const std::string_view part = amp == std::string_view::npos ? query : query.substr(0, amp);
        if (part.size() > 6 && part.substr(0, 6) == "token=") {
            return part.substr(6);
        }
        if (amp == std::string_view::npos) break;
        query.remove_prefix(amp + 1);
    }
    return {};
}

bool percent_decode(std::string_view input, std::string& out) {
    out.clear();
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '+') {
            out.push_back(' ');
        } else if (input[i] == '%') {
            if (i + 2 >= input.size()) return false;
            const int hi = hex_value(input[i + 1]);
            const int lo = hex_value(input[i + 2]);
            if (hi < 0 || lo < 0) return false;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(input[i]);
        }
    }
    return true;
}

std::uint64_t GrantStore::hash_token(std::string_view token) {
    // FNV-1a 64-bit; the control interface is loopback-only and the store is in-memory.
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : token) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::int64_t GrantStore::now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

std::size_t GrantStore::close_connections_locked(Entry& entry, std::string_view reason) {
    const std::string close_reason(reason);
    auto close_task = [close_reason](ConnectionWriter& writer) {
        writer.close_now(close_reason);
    };
    std::size_t closed = 0;
    for (auto& [id, post_task] : entry.connections) {
        if (post_task && post_task(close_task)) ++closed;
    }
    entry.connections.clear();
    return closed;
}

bool GrantStore::register_grant(std::string_view token, std::string_view stream_key,
                                Purpose purpose, std::int64_t expires_at_ms, std::string_view scope) {
    if (token.empty() || token.size() > 256 || stream_key.empty() || stream_key.size() > 512 ||
        expires_at_ms <= now_ms() || (!scope.empty() && !valid_scope(scope))) {
        return false;
    }
    const std::uint64_t key = hash_token(token);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        // Repeated registration cannot extend the original lifetime or revive a revoked ticket.
        return !it->second.revoked && it->second.stream_key == stream_key &&
               it->second.purpose == purpose && it->second.scope == scope && it->second.expires_at_ms > now_ms();
    }
    Entry entry;
    entry.stream_key = std::string(stream_key);
    entry.scope = std::string(scope);
    entry.purpose = purpose;
    entry.expires_at_ms = expires_at_ms;
    entries_.emplace(key, std::move(entry));
    return true;
}

bool GrantStore::verify(std::string_view token, std::string_view stream_key, Purpose purpose) {
    if (token.empty()) return false;
    const std::uint64_t key = hash_token(token);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    const auto& entry = it->second;
    return !entry.revoked && entry.expires_at_ms > now_ms() && entry.purpose == purpose &&
           entry.stream_key == stream_key;
}

bool GrantStore::authorize(std::string_view token, std::string_view stream_key,
                           Purpose purpose, const SessionContext& ctx) {
    if (token.empty() || ctx.connection_id == 0 || !ctx.post_task) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(hash_token(token));
    if (it == entries_.end()) return false;
    auto& entry = it->second;
    if (entry.revoked || entry.expires_at_ms <= now_ms() || entry.purpose != purpose ||
        entry.stream_key != stream_key) return false;
    entry.connections.emplace_back(ctx.connection_id, ctx.post_task);
    return true;
}

void GrantStore::detach(std::string_view token, std::uint64_t connection_id) {
    if (token.empty() || connection_id == 0) return;
    const std::uint64_t key = hash_token(token);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    auto& conns = it->second.connections;
    conns.erase(std::remove_if(conns.begin(), conns.end(),
                               [connection_id](const auto& item) {
                                   return item.first == connection_id;
                               }),
                conns.end());
}

std::size_t GrantStore::revoke(std::string_view token) {
    if (token.empty()) return 0;
    const std::uint64_t key = hash_token(token);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return 0;
    it->second.revoked = true;
    return close_connections_locked(it->second, "access_revoked");
}

GrantStore::RevokeResult GrantStore::revoke_group(std::string_view scope) {
    RevokeResult result;
    if (!valid_scope(scope)) return result;
    // Serialize with authorize and retain tombstones just like a single revoke.
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : entries_) {
        auto& entry = item.second;
        if (entry.scope != scope || entry.revoked) continue;
        entry.revoked = true;
        ++result.revoked;
        result.closed += close_connections_locked(entry, "access_revoked");
    }
    return result;
}

GrantStore::Counts GrantStore::counts(std::string_view scope) const {
    Counts result;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = now_ms();
    for (const auto& item : entries_) {
        const auto& e = item.second;
        if (!scope.empty() && e.scope != scope) continue;
        if (e.purpose == Purpose::kRtcPublish || e.purpose == Purpose::kRtcListen)
            result.rtc_endpoints += e.connections.size();
        if (e.expires_at_ms <= now) { ++result.expired; continue; }
        if (e.revoked) { ++result.revoked; continue; }
        ++result.active;
        switch (e.purpose) {
        case Purpose::kPublish: ++result.publish; break;
        case Purpose::kWatch: ++result.watch; break;
        case Purpose::kRelay: ++result.relay; break;
        case Purpose::kRtcPublish: ++result.rtc_publish; break;
        case Purpose::kRtcListen: ++result.rtc_listen; break;
        }
    }
    return result;
}

bool GrantStore::can_release_media(std::string_view stream_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = now_ms();
    bool retired = false;
    for (const auto& item : entries_) {
        const auto& e = item.second;
        if (e.stream_key != stream_key) continue;
        if (e.purpose == Purpose::kPublish) {
            // A same-key legacy publisher has no opt-in, even after revocation.
            if (e.scope.empty()) return false;
            if (e.revoked) retired = true;
        }
        if (!e.revoked && e.expires_at_ms > now &&
            (e.purpose == Purpose::kPublish || e.purpose == Purpose::kWatch)) return false;
    }
    return retired;
}

std::size_t GrantStore::sweep_expired() {
    const std::int64_t now = now_ms();
    std::size_t closed = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        // Retain revoked entries until their original expiry to reject stale registrations.
        if (it->second.expires_at_ms > now) {
            ++it;
            continue;
        }
        closed += close_connections_locked(it->second, "access_expired");
        it = entries_.erase(it);
    }
    return closed;
}

std::size_t GrantStore::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

ControlServer::ControlServer(ControlConfig config, std::shared_ptr<GrantStore> grants,
                             StreamStateQuery query, RtcSessionStateQuery rtc_query)
    : config_(std::move(config)), grants_(std::move(grants)), query_(std::move(query)),
      rtc_query_(std::move(rtc_query)) {
    if (!bind_listener()) {
        return;
    }
    thread_ = std::thread([this] { loop(); });
}

ControlServer::~ControlServer() {
    stop();
}

void ControlServer::stop() {
    if (stop_.exchange(true)) return;
    if (thread_.joinable()) thread_.join();
    if (listener_fd_ >= 0) {
        close(listener_fd_);
        listener_fd_ = -1;
    }
}

bool ControlServer::bind_listener() {
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) {
        start_error_ = "control socket failed";
        return false;
    }
    const int reuse = 1;
    (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(config_.port);
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listener, 16) != 0) {
        start_error_ = "control port bind failed on 127.0.0.1:" + std::to_string(config_.port);
        close(listener);
        return false;
    }
    listener_fd_ = listener;
    started_.store(true, std::memory_order_release);
    return true;
}

void ControlServer::loop() {
    const int listener = listener_fd_;
    while (!stop_.load()) {
        pollfd pfd{listener, POLLIN, 0};
        if (poll(&pfd, 1, 50) <= 0) continue;
        const int fd = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
            break;
        }
        handle_client(fd);
        close(fd);
    }
    started_.store(false, std::memory_order_release);
}

void ControlServer::handle_client(int fd) {
    pollfd pfd{fd, POLLIN, 0};
    if (poll(&pfd, 1, kIoTimeoutMs) <= 0 || !(pfd.revents & POLLIN)) return;

    std::string header_buf;
    if (!read_headers(fd, header_buf)) {
        const auto response =
            http_response(400, "Bad Request", json_error("bad_request", "invalid headers"));
        (void)send(fd, response.data(), response.size(), MSG_NOSIGNAL);
        return;
    }
    const auto bad_request = [fd](const char* message) {
        send_all(fd, http_response(400, "Bad Request", json_error("bad_request", message)));
    };
    const auto header_end = header_buf.find("\r\n\r\n");
    const std::string_view headers(header_buf.data(), header_end);
    const auto first_end = headers.find("\r\n");
    const auto first_line = headers.substr(0, first_end);
    const auto first_space = first_line.find(' ');
    const auto second_space = first_line.find(' ', first_space + 1);
    if (first_space == 0 || first_space == std::string_view::npos ||
        second_space == std::string_view::npos || second_space == first_space + 1 ||
        (first_line.substr(second_space + 1) != "HTTP/1.1" &&
         first_line.substr(second_space + 1) != "HTTP/1.0")) {
        return bad_request("invalid request line");
    }
    const std::string method(first_line.substr(0, first_space));
    const std::string target(first_line.substr(first_space + 1, second_space - first_space - 1));
    std::unordered_map<std::string, std::string> header_values;
    for (auto pos = first_end; pos != std::string_view::npos;) {
        pos += 2;
        const auto eol = headers.find("\r\n", pos);
        const auto line = headers.substr(pos, eol - pos);
        pos = eol;
        const auto colon = line.find(':');
        if (colon == 0 || colon == std::string_view::npos) return bad_request("invalid header");
        std::string name(line.substr(0, colon));
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (name.find_first_of(" \t\r\n") != std::string::npos || name == "transfer-encoding" ||
            !header_values.emplace(name, trim(line.substr(colon + 1))).second) {
            return bad_request("invalid header");
        }
    }
    const std::size_t qpos = target.find('?');
    const std::string path = qpos == std::string::npos ? target : target.substr(0, qpos);
    const std::string query = qpos == std::string::npos ? "" : std::string(target.substr(qpos + 1));

    const auto token_it = header_values.find("x-control-token");
    const std::string_view supplied = token_it == header_values.end() ? std::string_view{} : token_it->second;
    if (!constant_time_equal(supplied, config_.token)) {
        const auto response =
            http_response(403, "Forbidden", json_error("forbidden", "invalid control token"));
        (void)send(fd, response.data(), response.size(), MSG_NOSIGNAL);
        return;
    }

    std::string body;
    if (method == "POST") {
        std::size_t content_length = 0;
        const auto len_it = header_values.find("content-length");
        bool valid_length = false;
        if (len_it != header_values.end()) {
            const char* end = len_it->second.data() + len_it->second.size();
            const auto parsed = std::from_chars(len_it->second.data(), end, content_length);
            valid_length = parsed.ec == std::errc{} && parsed.ptr == end;
        }
        if (!valid_length || !read_body(fd, header_buf, body, content_length)) {
            const auto response =
                http_response(400, "Bad Request", json_error("bad_request", "invalid body"));
            (void)send(fd, response.data(), response.size(), MSG_NOSIGNAL);
            return;
        }
    }

    std::unordered_map<std::string, std::string> params;
    const auto parse_pairs = [&](std::string_view text) {
        while (!text.empty()) {
            const std::size_t amp = text.find('&');
            const std::string_view part = amp == std::string_view::npos ? text : text.substr(0, amp);
            const std::size_t eq = part.find('=');
            std::string key, value;
            if (eq == 0 || eq == std::string_view::npos ||
                !percent_decode(part.substr(0, eq), key) ||
                !percent_decode(part.substr(eq + 1), value) ||
                !params.emplace(std::move(key), std::move(value)).second) {
                return false;
            }
            if (amp == std::string_view::npos) break;
            text.remove_prefix(amp + 1);
        }
        return true;
    };
    if (!parse_pairs(query) || !parse_pairs(body)) return bad_request("invalid form");

    std::string response;
    if (method == "GET" && path == "/control/v1/streams") {
        const auto key_it = params.find("stream_key");
        if (key_it == params.end() || key_it->second.empty() || !query_) {
            response = http_response(400, "Bad Request", json_error("bad_request", "missing stream_key"));
        } else {
            const auto state = query_(key_it->second);
            response = "{\"ok\":true,\"publishing\":" + std::string(state.publishing ? "true" : "false") +
                       ",\"generation\":" + std::to_string(state.generation) +
                       ",\"ready\":" + std::string(state.ready ? "true" : "false") +
                       ",\"subscribers\":" + std::to_string(state.subscribers) + "}";
            response = http_response(200, "OK", response);
        }
    } else if (method == "GET" && path == "/control/v1/rtc/sessions") {
        const auto key_it = params.find("stream_key");
        if (key_it == params.end() || key_it->second.empty() || !rtc_query_) {
            response = http_response(400, "Bad Request", json_error("bad_request", "missing stream_key"));
        } else {
            const auto state = rtc_query_(key_it->second);
            response = "{\"ok\":true,\"publishers\":" + std::to_string(state.publishers) +
                       ",\"subscribers\":" + std::to_string(state.subscribers) +
                       ",\"receiving\":" + std::string(state.receiving ? "true" : "false") +
                       ",\"generation\":" + std::to_string(state.generation) +
                       ",\"rtp_packets\":" + std::to_string(state.rtp_packets) +
                       ",\"dropped\":" + std::to_string(state.dropped) + "}";
            response = http_response(200, "OK", response);
        }
    } else if (method == "POST" && path == "/control/v1/grants") {
        const auto token_it2 = params.find("token");
        const auto key_it = params.find("stream_key");
        const auto purpose_it = params.find("purpose");
        const auto expires_it = params.find("expires_at_ms");
        std::int64_t expires_at = 0;
        bool valid = token_it2 != params.end() && key_it != params.end() &&
                     purpose_it != params.end() && expires_it != params.end();
        Purpose purpose = Purpose::kWatch;
        if (valid) {
            if (purpose_it->second == "publish") {
                purpose = Purpose::kPublish;
            } else if (purpose_it->second == "watch") {
                purpose = Purpose::kWatch;
            } else if (purpose_it->second == "relay") {
                purpose = Purpose::kRelay;
            } else if (purpose_it->second == "rtc_publish") {
                purpose = Purpose::kRtcPublish;
            } else if (purpose_it->second == "rtc_listen") {
                purpose = Purpose::kRtcListen;
            } else {
                valid = false;
            }
        }
        if (valid) {
            const char* end = expires_it->second.data() + expires_it->second.size();
            const auto parsed = std::from_chars(expires_it->second.data(), end, expires_at);
            valid = parsed.ec == std::errc{} && parsed.ptr == end;
        }
        const auto group = params.find("scope");
        std::string_view scope;
        if (group != params.end()) {
            scope = group->second;
            valid = valid && valid_scope(scope);
        }
        if (!valid || !grants_->register_grant(token_it2->second, key_it->second, purpose, expires_at, scope)) {
            response = http_response(400, "Bad Request", json_error("bad_request", "invalid grant"));
        } else {
            response = http_response(200, "OK", "{\"ok\":true}");
        }
    } else if (method == "POST" && path == "/control/v1/grants/revoke-group") {
        const auto group = params.find("scope");
        if (params.size() != 1 || group == params.end() || !valid_scope(group->second))
            return bad_request("invalid scope");
        const auto result = grants_->revoke_group(group->second);
        response = http_response(200, "OK", "{\"ok\":true,\"revoked\":" + std::to_string(result.revoked) +
                                 ",\"closed\":" + std::to_string(result.closed) + "}");
    } else if (method == "GET" && path == "/control/v1/grants/stats") {
        const auto group = params.find("scope");
        if (!params.empty() && (params.size() != 1 || group == params.end() || !valid_scope(group->second)))
            return bad_request("invalid scope");
        const auto counts = grants_->counts(group == params.end() ? std::string_view{} : group->second);
        response = http_response(200, "OK", "{\"ok\":true,\"active\":" + std::to_string(counts.active) +
            ",\"revoked\":" + std::to_string(counts.revoked) +
            ",\"expired\":" + std::to_string(counts.expired) +
            ",\"publish\":" + std::to_string(counts.publish) +
            ",\"watch\":" + std::to_string(counts.watch) +
            ",\"relay\":" + std::to_string(counts.relay) +
            ",\"rtc_publish\":" + std::to_string(counts.rtc_publish) +
            ",\"rtc_listen\":" + std::to_string(counts.rtc_listen) +
            ",\"rtc_endpoints\":" + std::to_string(counts.rtc_endpoints) + "}");
    } else if (method == "POST" && path == "/control/v1/grants/revoke") {
        const auto token_it2 = params.find("token");
        if (token_it2 == params.end() || token_it2->second.empty()) {
            response = http_response(400, "Bad Request", json_error("bad_request", "missing token"));
        } else {
            const std::size_t closed = grants_->revoke(token_it2->second);
            response = http_response(200, "OK",
                                     "{\"ok\":true,\"closed\":" + std::to_string(closed) + "}");
        }
    } else if (path == "/control/v1/streams" || path == "/control/v1/rtc/sessions" ||
               path == "/control/v1/grants" || path == "/control/v1/grants/revoke" ||
               path == "/control/v1/grants/stats" || path == "/control/v1/grants/revoke-group" ||
               (method != "GET" && method != "POST")) {
        response = http_response(405, "Method Not Allowed", json_error("method_not_allowed", "method not allowed"));
    } else {
        response = http_response(404, "Not Found", json_error("not_found", "unknown endpoint"));
    }

    send_all(fd, response);
}

}  // namespace streamrelay::access
