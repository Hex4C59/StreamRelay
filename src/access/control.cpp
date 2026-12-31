#include "access/control.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>

#include <openssl/evp.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace streamrelay::access {

namespace {

constexpr std::size_t kMaxHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxBodyBytes = 4 * 1024;
constexpr int kIoTimeoutMs = 2000;
constexpr std::size_t kMaxGrantStateBytes = 1024 * 1024;
constexpr std::size_t kMaxGrantEntries = 4096;
constexpr char kGrantStateHeader[] = "STREAMRELAY_GRANTS_V1\n";

int hex_value(char c);

std::string hex_encode(const unsigned char* bytes, std::size_t size) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        result.push_back(kHex[bytes[i] >> 4]);
        result.push_back(kHex[bytes[i] & 0x0F]);
    }
    return result;
}

bool hex_decode(std::string_view input, std::string& output, std::size_t max_bytes) {
    if (input.size() % 2 != 0 || input.size() / 2 > max_bytes) return false;
    output.clear();
    output.reserve(input.size() / 2);
    for (std::size_t i = 0; i < input.size(); i += 2) {
        const int hi = hex_value(input[i]);
        const int lo = hex_value(input[i + 1]);
        if (hi < 0 || lo < 0) return false;
        output.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

std::string sha256_hex(std::string_view input) {
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) throw std::runtime_error("unable to allocate SHA-256 context");
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                   EVP_DigestUpdate(context, input.data(), input.size()) == 1 &&
                   EVP_DigestFinal_ex(context, digest, &digest_size) == 1;
    EVP_MD_CTX_free(context);
    if (!ok) throw std::runtime_error("unable to calculate SHA-256 digest");
    return hex_encode(digest, digest_size);
}

bool write_all_fd(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t written = write(fd, data.data() + offset, data.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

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

GrantStore::GrantStore(std::string state_path) : state_path_(std::move(state_path)) {
    if (!state_path_.empty()) load_state();
}

std::string GrantStore::token_digest(std::string_view token) {
    return sha256_hex(token);
}

std::int64_t GrantStore::now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool GrantStore::persist_locked() const {
    if (state_path_.empty()) return true;

    std::string body = "COUNT " + std::to_string(entries_.size()) + "\n";
    for (const auto& [digest, entry] : entries_) {
        const std::string stream_key = hex_encode(
            reinterpret_cast<const unsigned char*>(entry.stream_key.data()), entry.stream_key.size());
        const std::string scope = hex_encode(
            reinterpret_cast<const unsigned char*>(entry.scope.data()), entry.scope.size());
        body.append(digest);
        body.push_back('\t');
        body.append(stream_key);
        body.push_back('\t');
        body.append(scope);
        body.push_back('\t');
        body.append(std::to_string(static_cast<unsigned int>(entry.purpose)));
        body.push_back('\t');
        body.append(std::to_string(entry.expires_at_ms));
        body.push_back('\t');
        body.append(entry.revoked ? "1\n" : "0\n");
    }
    const std::string output = std::string(kGrantStateHeader) + body +
                               "CHECKSUM " + sha256_hex(body) + "\n";
    const std::string temporary_path = state_path_ + ".tmp";
    const int fd = open(temporary_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write_all_fd(fd, output) && fchmod(fd, 0600) == 0 && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok || rename(temporary_path.c_str(), state_path_.c_str()) != 0) {
        (void)unlink(temporary_path.c_str());
        return false;
    }
    const std::filesystem::path parent = std::filesystem::path(state_path_).parent_path().empty()
                                             ? std::filesystem::path(".")
                                             : std::filesystem::path(state_path_).parent_path();
    const int parent_fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent_fd < 0) return false;
    ok = fsync(parent_fd) == 0;
    (void)close(parent_fd);
    return ok;
}

void GrantStore::load_state() {
    std::error_code error;
    const auto status = std::filesystem::status(state_path_, error);
    if (error && error.value() != ENOENT) {
        throw std::runtime_error("grant state path is not a regular file");
    }
    if (error || !std::filesystem::exists(status)) {
        throw std::runtime_error("grant state file does not exist");
    }
    struct stat state_stat {};
    if (stat(state_path_.c_str(), &state_stat) != 0 || (state_stat.st_mode & 0777) != 0600) {
        throw std::runtime_error("grant state file must have mode 0600");
    }
    std::ifstream input(state_path_, std::ios::binary);
    if (!input) throw std::runtime_error("unable to read grant state file");
    input.seekg(0, std::ios::end);
    const auto length = input.tellg();
    if (length < 0 || static_cast<std::uintmax_t>(length) > kMaxGrantStateBytes) {
        throw std::runtime_error("grant state file is too large");
    }
    input.seekg(0, std::ios::beg);
    std::string content(static_cast<std::size_t>(length), '\0');
    input.read(content.data(), content.size());
    if (!input && !content.empty()) throw std::runtime_error("grant state file is truncated");
    if (content.rfind(kGrantStateHeader, 0) != 0) {
        throw std::runtime_error("grant state header is invalid");
    }
    const std::size_t checksum_pos = content.rfind("CHECKSUM ");
    if (checksum_pos == std::string::npos || checksum_pos < sizeof(kGrantStateHeader) - 1 ||
        content.back() != '\n') {
        throw std::runtime_error("grant state checksum is missing");
    }
    const std::string body = content.substr(sizeof(kGrantStateHeader) - 1,
                                            checksum_pos - (sizeof(kGrantStateHeader) - 1));
    const std::string checksum_line = content.substr(checksum_pos);
    if (checksum_line.size() != std::string("CHECKSUM ").size() + 64 + 1 ||
        checksum_line.compare(0, 9, "CHECKSUM ") != 0 ||
        checksum_line.substr(9, 64) != sha256_hex(body)) {
        throw std::runtime_error("grant state checksum mismatch");
    }
    std::size_t cursor = 0;
    const auto next_line = [&body, &cursor]() -> std::string_view {
        if (cursor >= body.size()) return {};
        const std::size_t end = body.find('\n', cursor);
        if (end == std::string::npos) return {};
        const std::string_view line(body.data() + cursor, end - cursor);
        cursor = end + 1;
        return line;
    };
    const std::string_view count_line = next_line();
    if (count_line.substr(0, 6) != "COUNT ") throw std::runtime_error("grant state count missing");
    std::size_t expected = 0;
    const auto count_parse = std::from_chars(count_line.data() + 6,
                                             count_line.data() + count_line.size(), expected);
    if (count_parse.ec != std::errc{} || count_parse.ptr != count_line.data() + count_line.size() ||
        expected > kMaxGrantEntries) {
        throw std::runtime_error("grant state count is invalid");
    }
    std::unordered_map<std::string, Entry> loaded;
    for (std::size_t i = 0; i < expected; ++i) {
        const std::string_view line = next_line();
        std::array<std::string_view, 6> fields{};
        std::size_t field = 0;
        std::size_t start = 0;
        while (field < fields.size()) {
            const std::size_t tab = line.find('\t', start);
            fields[field++] = line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start);
            if (tab == std::string_view::npos) break;
            start = tab + 1;
        }
        if (field != fields.size() || line.find('\t', start) != std::string_view::npos ||
            fields[0].size() != 64 || fields[5].size() != 1) {
            throw std::runtime_error("grant state record is malformed");
        }
        for (char c : fields[0]) if (hex_value(c) < 0) throw std::runtime_error("grant state digest is invalid");
        std::string stream_key, scope;
        if (!hex_decode(fields[1], stream_key, 512) || !hex_decode(fields[2], scope, 128) ||
            stream_key.empty() || stream_key.size() > 512 || (!scope.empty() && !valid_scope(scope))) {
            throw std::runtime_error("grant state field is invalid");
        }
        unsigned int purpose_number = 0;
        const auto purpose_parse = std::from_chars(fields[3].data(), fields[3].data() + fields[3].size(), purpose_number);
        std::int64_t expires_at = 0;
        const auto expiry_parse = std::from_chars(fields[4].data(), fields[4].data() + fields[4].size(), expires_at);
        if (purpose_parse.ec != std::errc{} || purpose_parse.ptr != fields[3].data() + fields[3].size() ||
            purpose_number > static_cast<unsigned int>(Purpose::kRtcListen) ||
            expiry_parse.ec != std::errc{} || expiry_parse.ptr != fields[4].data() + fields[4].size() ||
            (fields[5][0] != '0' && fields[5][0] != '1') ||
            loaded.find(std::string(fields[0])) != loaded.end()) {
            throw std::runtime_error("grant state record value is invalid");
        }
        Entry entry;
        entry.stream_key = std::move(stream_key);
        entry.scope = std::move(scope);
        entry.purpose = static_cast<Purpose>(purpose_number);
        entry.expires_at_ms = expires_at;
        entry.revoked = fields[5][0] == '1';
        loaded.emplace(std::string(fields[0]), std::move(entry));
    }
    if (cursor != body.size()) throw std::runtime_error("grant state has trailing records");
    std::lock_guard<std::mutex> lock(mutex_);
    entries_ = std::move(loaded);
}

bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

std::vector<AsyncPostTaskFn> GrantStore::take_connections_locked(Entry& entry) {
    std::vector<AsyncPostTaskFn> tasks;
    tasks.reserve(entry.connections.size());
    for (auto& [id, post_task] : entry.connections) {
        if (post_task) tasks.push_back(std::move(post_task));
    }
    entry.connections.clear();
    return tasks;
}

std::size_t GrantStore::dispatch_close_tasks(const std::vector<AsyncPostTaskFn>& tasks,
                                             std::string_view reason) {
    const std::string close_reason(reason);
    auto close_task = [close_reason](ConnectionWriter& writer) {
        writer.close_now(close_reason);
    };
    std::size_t closed = 0;
    for (const auto& post_task : tasks) {
        if (post_task && post_task(close_task)) ++closed;
    }
    return closed;
}

bool GrantStore::register_grant(std::string_view token, std::string_view stream_key,
                                Purpose purpose, std::int64_t expires_at_ms, std::string_view scope) {
    if (token.empty() || token.size() > 256 || stream_key.empty() || stream_key.size() > 512 ||
        expires_at_ms <= now_ms() || (!scope.empty() && !valid_scope(scope))) {
        return false;
    }
    const std::string key = token_digest(token);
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
    if (!persist_locked()) {
        entries_.erase(key);
        return false;
    }
    return true;
}

bool GrantStore::renew_grant(std::string_view token, std::int64_t expires_at_ms) {
    if (token.empty() || token.size() > 256 || expires_at_ms <= now_ms()) return false;
    const std::string key = token_digest(token);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end() || it->second.revoked || it->second.expires_at_ms <= now_ms() ||
        expires_at_ms <= it->second.expires_at_ms) {
        return false;
    }
    const std::int64_t previous = it->second.expires_at_ms;
    it->second.expires_at_ms = expires_at_ms;
    if (!persist_locked()) {
        it->second.expires_at_ms = previous;
        return false;
    }
    return true;
}

bool GrantStore::verify(std::string_view token, std::string_view stream_key, Purpose purpose) {
    if (token.empty()) return false;
    const std::string key = token_digest(token);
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
    auto it = entries_.find(token_digest(token));
    if (it == entries_.end()) return false;
    auto& entry = it->second;
    if (entry.revoked || entry.expires_at_ms <= now_ms() || entry.purpose != purpose ||
        entry.stream_key != stream_key) return false;
    entry.connections.emplace_back(ctx.connection_id, ctx.post_task);
    return true;
}

void GrantStore::detach(std::string_view token, std::uint64_t connection_id) {
    if (token.empty() || connection_id == 0) return;
    const std::string key = token_digest(token);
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
    return revoke_with_status(token).closed;
}

GrantStore::RevokeResult GrantStore::revoke_with_status(std::string_view token) {
    RevokeResult result;
    if (token.empty()) return result;
    const std::string key = token_digest(token);
    std::vector<AsyncPostTaskFn> close_tasks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.revoked) return result;
        it->second.revoked = true;
        if (!persist_locked()) {
            it->second.revoked = false;
            result.committed = false;
            return result;
        }
        close_tasks = take_connections_locked(it->second);
    }
    result.revoked = 1;
    result.closed = dispatch_close_tasks(close_tasks, "access_revoked");
    return result;
}

GrantStore::RevokeResult GrantStore::revoke_group(std::string_view scope) {
    RevokeResult result;
    if (!valid_scope(scope)) return result;
    // Serialize with authorize and retain tombstones just like a single revoke.
    std::vector<Entry*> changed;
    std::vector<AsyncPostTaskFn> close_tasks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& item : entries_) {
            auto& entry = item.second;
            if (entry.scope != scope || entry.revoked) continue;
            entry.revoked = true;
            ++result.revoked;
            changed.push_back(&entry);
        }
        if (result.revoked != 0 && !persist_locked()) {
            for (Entry* entry : changed) entry->revoked = false;
            result.revoked = 0;
            result.committed = false;
            return result;
        }
        for (Entry* entry : changed) {
            auto tasks = take_connections_locked(*entry);
            close_tasks.insert(close_tasks.end(),
                               std::make_move_iterator(tasks.begin()),
                               std::make_move_iterator(tasks.end()));
        }
    }
    result.closed = dispatch_close_tasks(close_tasks, "access_revoked");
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
    std::vector<std::pair<std::string, Entry>> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            // Retain revoked entries until their original expiry to reject stale registrations.
            if (it->second.expires_at_ms > now) {
                ++it;
                continue;
            }
            removed.emplace_back(it->first, std::move(it->second));
            it = entries_.erase(it);
        }
        if (removed.empty()) return 0;
        if (!persist_locked()) {
            for (auto& item : removed) {
                entries_.emplace(std::move(item.first), std::move(item.second));
            }
            return 0;
        }
    }
    std::size_t closed = 0;
    for (auto& item : removed) {
        const auto tasks = take_connections_locked(item.second);
        closed += dispatch_close_tasks(tasks, "access_expired");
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
        if (!result.committed) {
            response = http_response(500, "Internal Server Error",
                                     json_error("state_error", "unable to persist grant state"));
        } else {
            response = http_response(200, "OK", "{\"ok\":true,\"revoked\":" +
                                                     std::to_string(result.revoked) +
                                                     ",\"closed\":" +
                                                     std::to_string(result.closed) + "}");
        }
    } else if (method == "POST" && path == "/control/v1/grants/renew") {
        const auto token = params.find("token");
        const auto expires = params.find("expires_at_ms");
        std::int64_t expires_at = 0;
        bool valid = params.size() == 2 && token != params.end() && expires != params.end() &&
                     !token->second.empty();
        if (valid) {
            const char* end = expires->second.data() + expires->second.size();
            const auto parsed = std::from_chars(expires->second.data(), end, expires_at);
            valid = parsed.ec == std::errc{} && parsed.ptr == end;
        }
        if (!valid || !grants_->renew_grant(token == params.end() ? std::string_view{} : token->second,
                                           expires_at)) {
            response = http_response(403, "Forbidden", json_error("forbidden", "invalid or expired grant"));
        } else {
            response = http_response(200, "OK", "{\"ok\":true,\"expires_at_ms\":" +
                                                 std::to_string(expires_at) + "}");
        }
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
            const auto result = grants_->revoke_with_status(token_it2->second);
            if (!result.committed) {
                response = http_response(500, "Internal Server Error",
                                         json_error("state_error", "unable to persist grant state"));
            } else {
                response = http_response(200, "OK",
                                         "{\"ok\":true,\"closed\":" +
                                             std::to_string(result.closed) + "}");
            }
        }
    } else if (path == "/control/v1/streams" || path == "/control/v1/rtc/sessions" ||
               path == "/control/v1/grants" || path == "/control/v1/grants/revoke" ||
               path == "/control/v1/grants/renew" ||
               path == "/control/v1/grants/stats" || path == "/control/v1/grants/revoke-group" ||
               (method != "GET" && method != "POST")) {
        response = http_response(405, "Method Not Allowed", json_error("method_not_allowed", "method not allowed"));
    } else {
        response = http_response(404, "Not Found", json_error("not_found", "unknown endpoint"));
    }

    send_all(fd, response);
}

}  // namespace streamrelay::access
