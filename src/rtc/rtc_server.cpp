#include "rtc/rtc_server.hpp"

#include "net/session.hpp"
#include "rtc/rtcp_packet.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace streamrelay::rtc {

namespace {

constexpr std::size_t kMaxHelloBytes = 1024;
constexpr std::size_t kMaxStreamKeyBytes = 512;
constexpr std::size_t kMaxTokenBytes = 256;

sockaddr_in to_sockaddr(const EndpointKey& key) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(key.address);
    addr.sin_port = htons(key.port);
    return addr;
}

EndpointKey from_sockaddr(const sockaddr_in& addr) {
    return EndpointKey{ntohl(addr.sin_addr.s_addr), ntohs(addr.sin_port)};
}

bool split_hello(std::string_view line, std::string& stream_key, std::string& token,
                 access::Purpose& purpose) {
    if (line.size() > kMaxHelloBytes || line.empty() || line.back() != '\n') return false;
    line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.size() < 6 || line.substr(0, 6) != "HELLO ") return false;
    line.remove_prefix(6);
    const auto second = line.find(' ');
    if (second == std::string_view::npos) return false;
    stream_key = std::string(line.substr(0, second));
    line.remove_prefix(second + 1);
    const auto third = line.find(' ');
    if (third == std::string_view::npos) return false;
    token = std::string(line.substr(0, third));
    const std::string_view role = line.substr(third + 1);
    if (stream_key.empty() || stream_key.size() > kMaxStreamKeyBytes ||
        token.empty() || token.size() > kMaxTokenBytes) {
        return false;
    }
    if (role == "publish") {
        purpose = access::Purpose::kRtcPublish;
        return true;
    }
    if (role == "listen") {
        purpose = access::Purpose::kRtcListen;
        return true;
    }
    return false;
}

bool is_ping_line(const std::uint8_t* data, std::size_t size) {
    const std::string_view line(reinterpret_cast<const char*>(data), size);
    return line == "PING\n" || line == "PING\r\n";
}

}  // namespace

struct RtcServer::Endpoint {
    std::uint64_t id = 0;
    EndpointKey key;
    std::string stream_key;
    std::string token;
    access::Purpose purpose = access::Purpose::kRtcListen;
    bool authorized = false;
    std::chrono::steady_clock::time_point last_seen;
    // Bound to this publisher's lifetime, not to the stream key across takeovers.
    std::optional<std::uint32_t> video_ssrc;
    std::optional<std::uint32_t> audio_ssrc;
    std::uint64_t feedback_generation = 0;
    std::chrono::seconds feedback_second{};
    unsigned feedback_count = 0;
};

struct RtcServer::StreamState {
    std::chrono::seconds feedback_second{};
    unsigned feedback_count = 0;
    std::uint64_t limited = 0;
    std::optional<std::chrono::steady_clock::time_point> last_pli;
    std::uint64_t generation = 0;
    std::uint64_t rtp_packets = 0;
    std::uint64_t dropped = 0;
    std::shared_ptr<Endpoint> publisher;
    std::unordered_map<std::uint64_t, std::shared_ptr<Endpoint>> listeners;

    void reset_feedback() {
        feedback_count = 0;
        last_pli.reset();
        limited = 0;
    }
};

RtcServer::RtcServer(RtcConfig config, std::shared_ptr<access::GrantStore> grants)
    : config_(std::move(config)), grants_(std::move(grants)),
      last_keepalive_(std::chrono::steady_clock::now()) {
    if (!grants_) {
        start_error_ = "missing grant store";
        return;
    }
    if (!bind_socket()) return;
    thread_ = std::thread([this] { loop(); });
}

RtcServer::~RtcServer() {
    stop();
}

void RtcServer::stop() {
    if (stop_.exchange(true)) return;
    if (thread_.joinable()) thread_.join();
    socket_ = Fd{};
    started_.store(false, std::memory_order_release);
}

bool RtcServer::bind_socket() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        start_error_ = "rtc socket failed";
        return false;
    }
    in_addr addr{};
    if (::inet_pton(AF_INET, config_.listen_address.c_str(), &addr) != 1) {
        start_error_ = "invalid rtc listen address";
        ::close(fd);
        return false;
    }
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr = addr;
    bind_addr.sin_port = htons(config_.port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        start_error_ = "rtc port bind failed on " + config_.listen_address + ":" +
                       std::to_string(config_.port);
        ::close(fd);
        return false;
    }
    socklen_t len = sizeof(bind_addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bind_addr), &len) != 0) {
        start_error_ = "rtc port query failed";
        ::close(fd);
        return false;
    }
    socket_ = Fd{fd};
    port_ = ntohs(bind_addr.sin_port);
    started_.store(true, std::memory_order_release);
    return true;
}

RtcState RtcServer::state(const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = state_snapshots_.find(stream_key);
    return it == state_snapshots_.end() ? RtcState{} : it->second;
}

std::size_t RtcServer::endpoint_count() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return endpoints_.size();
}

std::size_t RtcServer::stream_count() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return streams_.size();
}

void RtcServer::loop() {
    const int fd = socket_.get();
    std::array<std::uint8_t, 4096> buf{};
    auto last_sweep = std::chrono::steady_clock::now();
    while (!stop_.load(std::memory_order_acquire)) {
        pollfd pfd{fd, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, 50);
        const auto now = std::chrono::steady_clock::now();
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            for (int i = 0; i < 16; ++i) {
                sockaddr_in from{};
                socklen_t from_len = sizeof(from);
                const ssize_t n = ::recvfrom(fd, buf.data(), buf.size(), 0,
                                             reinterpret_cast<sockaddr*>(&from), &from_len);
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) break;
                    break;
                }
                if (from_len != sizeof(from) ||
                    static_cast<std::size_t>(n) > config_.max_datagram_bytes) {
                    continue;
                }
                handle_datagram(buf.data(), static_cast<std::size_t>(n), from_sockaddr(from));
            }
        }
        if (now - last_sweep >= std::chrono::milliseconds(100)) {
            last_sweep = now;
            grants_->sweep_expired();
        }
        expire(now);
        flush_keepalives(now);
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    endpoints_.clear();
    streams_.clear();
    state_snapshots_.clear();
}

void RtcServer::handle_datagram(const std::uint8_t* data, std::size_t size,
                                const EndpointKey& from) {
    const bool is_hello = size >= 5 && std::memcmp(data, "HELLO", 5) == 0;
    const bool is_ping = is_ping_line(data, size);
    std::shared_ptr<Endpoint> ep;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto it = endpoints_.find(from);
        if (it != endpoints_.end()) {
            ep = it->second;
            ep->last_seen = std::chrono::steady_clock::now();
        }
    }
    if (is_hello) {
        handle_hello(data, size, from);
        return;
    }
    if (!ep || !ep->authorized) return;
    if (is_ping) {
        send_status(from, "PONG\n");
        return;
    }
    // Check the entire type byte before masking the RTP marker bit.
    if (size >= 2 && data[1] >= 192 && data[1] <= 223) {
        handle_rtcp(data, size, ep);
        return;
    }
    handle_rtp(data, size, ep);
}

void RtcServer::send_status(const EndpointKey& to, std::string_view status) {
    const sockaddr_in addr = to_sockaddr(to);
    (void)::sendto(socket_.get(), status.data(), status.size(), 0,
                   reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
}

void RtcServer::handle_hello(const std::uint8_t* data, std::size_t size,
                             const EndpointKey& from) {
    std::string stream_key, token;
    access::Purpose purpose = access::Purpose::kRtcListen;
    if (!split_hello(std::string_view(reinterpret_cast<const char*>(data), size),
                     stream_key, token, purpose)) {
        return;
    }
    const std::uint64_t id = next_endpoint_id_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto existing = endpoints_.find(from);
        if (existing != endpoints_.end()) {
            const auto& ep = existing->second;
            if (ep->authorized && ep->stream_key == stream_key && ep->token == token &&
                ep->purpose == purpose) {
                send_status(from, "HELLO_OK\n");
                return;
            }
            send_status(from, "HELLO_DENIED\n");
            return;
        }
        if (endpoints_.size() >= config_.max_endpoints) {
            send_status(from, "HELLO_DENIED\n");
            return;
        }
        auto ep = std::make_shared<Endpoint>();
        ep->id = id;
        ep->key = from;
        ep->stream_key = stream_key;
        ep->token = token;
        ep->purpose = purpose;
        ep->authorized = false;
        ep->last_seen = std::chrono::steady_clock::now();
        endpoints_.emplace(from, std::move(ep));
    }

    SessionContext ctx;
    ctx.connection_id = id;
    // Called by GrantStore::revoke/sweep_expired under the store lock; never call back into it.
    ctx.post_task = [this, id, from](AsyncTaskFn) {
        remove_endpoint(id, from);
        return true;
    };
    if (!grants_->authorize(token, stream_key, purpose, ctx)) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        (void)remove_endpoint_locked(from, id);
        send_status(from, "HELLO_DENIED\n");
        return;
    }
    if (config_.after_authorize) config_.after_authorize();

    std::vector<std::pair<std::string, std::uint64_t>> stale_connections;
    bool activated = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto it = endpoints_.find(from);
        if (it != endpoints_.end() && it->second->id == id) {
            const auto ep = it->second;
            ep->authorized = true;
            auto& stream = streams_[stream_key];
            if (purpose == access::Purpose::kRtcPublish) {
                if (stream.publisher && stream.publisher->id != ep->id) {
                    const auto old = stream.publisher;
                    const auto old_it = endpoints_.find(old->key);
                    if (old_it != endpoints_.end() && old_it->second->id == old->id) {
                        endpoints_.erase(old_it);
                    }
                    stale_connections.emplace_back(old->token, old->id);
                }
                stream.publisher = ep;
                stream.generation = next_generation_++;
                stream.reset_feedback();
                stream.rtp_packets = 0;
                stream.dropped = 0;
            } else {
                stream.listeners[ep->id] = ep;
            }
            publish_state_locked(stream_key, stream);
            activated = true;
        }
    }
    if (!activated) {
        // A concurrent revoke or ticket expiry removed the reservation while authorizing.
        grants_->detach(token, id);
        send_status(from, "HELLO_DENIED\n");
        return;
    }
    for (const auto& [stale_token, stale_id] : stale_connections) {
        grants_->detach(stale_token, stale_id);
    }
    send_status(from, "HELLO_OK\n");
}

void RtcServer::publish_state_locked(const std::string& stream_key, const StreamState& stream) {
    RtcState snapshot;
    snapshot.publishers = stream.publisher ? 1 : 0;
    snapshot.subscribers = stream.listeners.size();
    snapshot.receiving = stream.rtp_packets > 0;
    snapshot.generation = stream.generation;
    snapshot.rtp_packets = stream.rtp_packets;
    snapshot.dropped = stream.dropped;
    snapshot.rtcp_limited = stream.limited;
    state_snapshots_[stream_key] = snapshot;
}

void RtcServer::detach_endpoint_locked(const std::shared_ptr<Endpoint>& ep) {
    const auto stream_it = streams_.find(ep->stream_key);
    if (stream_it == streams_.end()) return;
    auto& stream = stream_it->second;
    if (stream.publisher && stream.publisher->id == ep->id) {
        stream.publisher.reset();
        stream.reset_feedback();
        stream.rtp_packets = 0;
    }
    stream.listeners.erase(ep->id);
    if (!stream.publisher && stream.listeners.empty()) {
        streams_.erase(stream_it);
        state_snapshots_.erase(ep->stream_key);
        return;
    }
    publish_state_locked(ep->stream_key, stream);
}

std::shared_ptr<RtcServer::Endpoint> RtcServer::remove_endpoint_locked(const EndpointKey& key,
                                                                       std::uint64_t id) {
    const auto it = endpoints_.find(key);
    if (it == endpoints_.end() || it->second->id != id) return nullptr;
    const auto ep = it->second;
    endpoints_.erase(it);
    detach_endpoint_locked(ep);
    return ep;
}

void RtcServer::remove_endpoint(std::uint64_t id, const EndpointKey& key) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    (void)remove_endpoint_locked(key, id);
}

void RtcServer::handle_rtcp(const std::uint8_t* data, std::size_t size,
                            const std::shared_ptr<Endpoint>& sender) {
    const auto packet = parse_rtcp_packet(data, size);
    if (!packet) return;
    const bool report = packet->type == RtcpType::kSenderReport;
    if (report != (sender->purpose == access::Purpose::kRtcPublish)) return;

    // Revocation may have removed the endpoint while the datagram was being parsed.
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = streams_.find(sender->stream_key);
    if (it == streams_.end()) return;
    auto& stream = it->second;
    const auto& pub = stream.publisher;
    if (!pub || (report ? pub->id != sender->id : !stream.listeners.count(sender->id))) return;
    if (pub->video_ssrc != packet->media_ssrc &&
        (packet->type == RtcpType::kPli || pub->audio_ssrc != packet->media_ssrc)) return;

    const auto now = config_.feedback_clock();
    const auto second = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch());
    if (sender->feedback_second != second || sender->feedback_generation != stream.generation) {
        sender->feedback_second = second;
        sender->feedback_generation = stream.generation;
        sender->feedback_count = 0;
    }
    if (stream.feedback_second != second) {
        stream.feedback_second = second;
        stream.feedback_count = 0;
    }
    const bool pli = packet->type == RtcpType::kPli;
    if (sender->feedback_count >= 64 || stream.feedback_count >= 128 ||
        (pli && stream.last_pli && now - *stream.last_pli < std::chrono::milliseconds(500))) {
        ++stream.limited;
        publish_state_locked(sender->stream_key, stream);
        return;
    }
    ++sender->feedback_count;
    ++stream.feedback_count;
    if (pli) stream.last_pli = now;

    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    if (report) {
        for (const auto& entry : stream.listeners) send_status(entry.second->key, bytes);
    } else {
        send_status(pub->key, bytes);
    }
}

void RtcServer::handle_rtp(const std::uint8_t* data, std::size_t size,
                           const std::shared_ptr<Endpoint>& sender) {
    const auto ep = sender;
    if (!ep || !ep->authorized || ep->purpose != access::Purpose::kRtcPublish) return;
    const auto packet = parse_rtp_packet(data, size);
    if (!packet) return;
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = streams_.find(ep->stream_key);
    if (it == streams_.end() || !it->second.publisher ||
        it->second.publisher->id != ep->id) {
        return;
    }
    auto& stream = it->second;
    auto& source = packet->payload_type == kPayloadTypeH264 ? ep->video_ssrc : ep->audio_ssrc;
    source = packet->ssrc;
    ++stream.rtp_packets;
    for (const auto& [id, listener] : stream.listeners) {
        const sockaddr_in addr = to_sockaddr(listener->key);
        const ssize_t n = ::sendto(socket_.get(), data, size, 0,
                                   reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            ++stream.dropped;
        }
    }
    publish_state_locked(ep->stream_key, stream);
}

void RtcServer::expire(std::chrono::steady_clock::time_point now) {
    struct ExpiredEndpoint {
        EndpointKey key;
        std::string token;
        std::uint64_t id = 0;
    };
    std::vector<ExpiredEndpoint> expired;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto it = endpoints_.begin(); it != endpoints_.end();) {
            if (now - it->second->last_seen > config_.idle_timeout) {
                expired.push_back(ExpiredEndpoint{it->first, it->second->token, it->second->id});
                const auto ep = it->second;
                it = endpoints_.erase(it);
                detach_endpoint_locked(ep);
            } else {
                ++it;
            }
        }
    }
    for (const auto& item : expired) {
        send_status(item.key, "TIMEOUT\n");
        grants_->detach(item.token, item.id);
    }
}

void RtcServer::flush_keepalives(std::chrono::steady_clock::time_point now) {
    if (now - last_keepalive_ < config_.keepalive_interval) return;
    last_keepalive_ = now;
    std::vector<EndpointKey> targets;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (const auto& [key, ep] : endpoints_) {
            if (ep->authorized) targets.push_back(key);
        }
    }
    for (const auto& target : targets) send_status(target, "KEEPALIVE\n");
}

}  // namespace streamrelay::rtc
