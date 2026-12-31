#include "cluster/http_flv_upstream.hpp"

#include "net/fd.hpp"
#include "protocol/flv/demuxer.hpp"

#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace streamrelay::cluster {
namespace {

bool build_flv_request_path(std::string_view stream_key, std::string& out_path) {
    // stream_key format: "<vhost>/<app>/<stream>"
    const std::size_t s1 = stream_key.find('/');
    if (s1 == std::string_view::npos || s1 + 1 >= stream_key.size()) {
        return false;
    }
    const std::string_view rest = stream_key.substr(s1 + 1);
    const std::size_t s2 = rest.find('/');
    if (s2 == std::string_view::npos || s2 == 0 || s2 + 1 >= rest.size()) {
        return false;
    }
    out_path = "/";
    out_path.append(rest.data(), rest.size());
    out_path.append(".flv");
    return true;
}

bool resolve_address(const OriginEndpoint& origin, sockaddr_storage& out_addr, socklen_t& out_len) {
    std::memset(&out_addr, 0, sizeof(out_addr));
    const char* host = origin.host.c_str();
    in_addr v4{};
    in6_addr v6{};
    if (inet_pton(AF_INET, host, &v4) == 1) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&out_addr);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(origin.port);
        sin->sin_addr = v4;
        out_len = sizeof(sockaddr_in);
        return true;
    }
    if (inet_pton(AF_INET6, host, &v6) == 1) {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out_addr);
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(origin.port);
        sin6->sin6_addr = v6;
        out_len = sizeof(sockaddr_in6);
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(origin.port);
    if (getaddrinfo(origin.host.c_str(), port_str.c_str(), &hints, &res) != 0 || res == nullptr) {
        return false;
    }
    const std::size_t copy_len =
        std::min(sizeof(sockaddr_storage), static_cast<std::size_t>(res->ai_addrlen));
    std::memcpy(&out_addr, res->ai_addr, copy_len);
    out_len = static_cast<socklen_t>(res->ai_addrlen);
    freeaddrinfo(res);
    return true;
}

}  // namespace

bool parse_origin_endpoint(std::string_view spec, OriginEndpoint& out) {
    std::string_view host;
    std::string_view port_str;
    if (!spec.empty() && spec.front() == '[') {
        const std::size_t close = spec.find(']');
        if (close == std::string_view::npos || close + 2 >= spec.size() ||
            spec[close + 1] != ':') {
            return false;
        }
        host = spec.substr(1, close - 1);
        port_str = spec.substr(close + 2);
        in6_addr addr6{};
        if (inet_pton(AF_INET6, std::string(host).c_str(), &addr6) != 1) {
            return false;
        }
    } else {
        const std::size_t colon = spec.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= spec.size()) {
            return false;
        }
        host = spec.substr(0, colon);
        port_str = spec.substr(colon + 1);
        for (unsigned char c : host) {
            if (c <= 0x20 || c >= 0x7F || c == '/' || c == ':') {
                return false;
            }
        }
    }
    int port = 0;
    const auto parsed = std::from_chars(port_str.data(), port_str.data() + port_str.size(), port);
    if (parsed.ec != std::errc{} || parsed.ptr != port_str.data() + port_str.size() ||
        port < 1 || port > 65535) {
        return false;
    }
    out.host.assign(host.data(), host.size());
    out.port = static_cast<std::uint16_t>(port);
    return true;
}

struct TcpHttpFlvUpstream::PullSession {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    // SSL_set_fd borrows the socket (BIO_NOCLOSE). Destroy TLS before the fd.
    Fd fd;
    bool connecting = true;
    bool notified_connected = false;
    bool tls_handshake_complete = false;
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};
    std::string request;
    std::size_t request_sent = 0;
    flv::HttpFlvClientDemuxer demuxer;
    UpstreamCallbacks callbacks;

    void finish(bool notify, bool graceful_eof, int http_status) {
        ssl.reset();
        fd = Fd{};
        if (notify && callbacks.on_closed) {
            callbacks.on_closed(generation, graceful_eof, http_status);
        }
    }
};

struct TcpHttpFlvUpstream::Command {
    enum class Type : std::uint8_t { kStart = 0, kCancel = 1 };
    Type type = Type::kStart;
    std::uint64_t session_id = 0;
    std::string stream_key;
    std::uint64_t generation = 0;
    UpstreamCallbacks callbacks;
};

class TcpHttpFlvUpstream::Handle final : public UpstreamHandle {
public:
    Handle(std::weak_ptr<TcpHttpFlvUpstream> owner, std::uint64_t session_id)
        : owner_(std::move(owner)), session_id_(session_id) {}

    void cancel() override {
        if (cancelled_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (auto owner = owner_.lock()) {
            owner->cancel_session(session_id_);
        }
    }

private:
    std::weak_ptr<TcpHttpFlvUpstream> owner_;
    std::uint64_t session_id_ = 0;
    std::atomic<bool> cancelled_{false};
};

TcpHttpFlvUpstream::TcpHttpFlvUpstream(OriginEndpoint origin, std::string relay_token,
                                       OriginTlsConfig tls)
    : origin_(std::move(origin)), relay_token_(std::move(relay_token)),
      tls_config_(std::move(tls)) {
    if (tls_config_.enabled) {
        if (tls_config_.ca_file.empty()) {
            throw std::runtime_error("missing --origin-ca");
        }
        if (tls_config_.server_name.empty()) {
            tls_config_.server_name = origin_.host;
        }
        tls_ctx_ = SSL_CTX_new(TLS_client_method());
        if (tls_ctx_ == nullptr) {
            throw std::runtime_error("TLS context initialization failed");
        }
        SSL_CTX_set_verify(tls_ctx_, SSL_VERIFY_PEER, nullptr);
        if (SSL_CTX_load_verify_locations(tls_ctx_, tls_config_.ca_file.c_str(), nullptr) != 1) {
            SSL_CTX_free(tls_ctx_);
            tls_ctx_ = nullptr;
            throw std::runtime_error("cannot read --origin-ca");
        }
    }
    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        throw std::runtime_error("upstream epoll_create1 failed");
    }
    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        throw std::runtime_error("upstream eventfd failed");
    }
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = 0;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev) < 0) {
        ::close(wake_fd_);
        ::close(epoll_fd_);
        wake_fd_ = -1;
        epoll_fd_ = -1;
        throw std::runtime_error("upstream epoll_ctl wake failed");
    }
    // Ensure the background I/O thread inherits SIGTERM/SIGINT blocked so serve()'s signalfd
    // handles graceful shutdown reliably.
    sigset_t mask;
    sigset_t old_mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    const bool masked = (pthread_sigmask(SIG_BLOCK, &mask, &old_mask) == 0);
    io_thread_ = std::thread([this]() { run_loop(); });
    if (masked) {
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    }
}

TcpHttpFlvUpstream::~TcpHttpFlvUpstream() {
    shutdown();
}

void TcpHttpFlvUpstream::wake_loop() {
    if (wake_fd_ >= 0) {
        const std::uint64_t one = 1;
        const ssize_t n = ::write(wake_fd_, &one, sizeof(one));
        (void)n;
    }
}

std::shared_ptr<UpstreamHandle> TcpHttpFlvUpstream::start_pull(const std::string& stream_key,
                                                               std::uint64_t generation,
                                                               UpstreamCallbacks callbacks) {
    if (stop_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const std::uint64_t sid = next_session_id_.fetch_add(1, std::memory_order_relaxed);
    Command cmd;
    cmd.type = Command::Type::kStart;
    cmd.session_id = sid;
    cmd.stream_key = stream_key;
    cmd.generation = generation;
    cmd.callbacks = std::move(callbacks);
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        pending_cmds_.push_back(std::move(cmd));
    }
    wake_loop();
    return std::make_shared<Handle>(weak_from_this(), sid);
}

void TcpHttpFlvUpstream::cancel_session(std::uint64_t session_id) {
    if (stop_.load(std::memory_order_acquire)) {
        return;
    }
    Command cmd;
    cmd.type = Command::Type::kCancel;
    cmd.session_id = session_id;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        pending_cmds_.push_back(std::move(cmd));
    }
    wake_loop();
}

void TcpHttpFlvUpstream::shutdown() {
    if (stop_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    wake_loop();
    if (io_thread_.joinable()) {
        io_thread_.join();
    }
    sessions_.clear();
    if (wake_fd_ >= 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
    if (tls_ctx_ != nullptr) {
        SSL_CTX_free(tls_ctx_);
        tls_ctx_ = nullptr;
    }
}

void TcpHttpFlvUpstream::close_session(std::uint64_t session_id, bool notify, bool graceful_eof,
                                       int http_status) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return;
    }
    auto session = std::move(it->second);
    sessions_.erase(it);
    (void)epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, session->fd.get(), nullptr);
    session->finish(notify, graceful_eof, http_status);
}

void TcpHttpFlvUpstream::handle_start(Command& cmd) {
    std::string req_path;
    if (!build_flv_request_path(cmd.stream_key, req_path)) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 400);
        }
        return;
    }

    sockaddr_storage addr{};
    socklen_t addr_len = 0;
    if (!resolve_address(origin_, addr, addr_len)) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    auto session = std::make_unique<PullSession>();
    session->fd = Fd(::socket(addr.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    const int fd = session->fd.get();
    if (fd < 0) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), addr_len);
    if (rc < 0 && errno != EINPROGRESS) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    session->id = cmd.session_id;
    session->generation = cmd.generation;
    session->connecting = (rc < 0);
    session->callbacks = std::move(cmd.callbacks);
    auto fail_session = [&]() {
        session->finish(/*notify=*/true, /*graceful_eof=*/false, 0);
    };
    if (tls_ctx_ != nullptr) {
        session->ssl.reset(SSL_new(tls_ctx_));
        SSL* ssl = session->ssl.get();
        if (ssl == nullptr || SSL_set_fd(ssl, fd) != 1) {
            fail_session();
            return;
        }
        const std::string& server_name = tls_config_.server_name;
        in_addr server_v4{};
        in6_addr server_v6{};
        X509_VERIFY_PARAM* verify = SSL_get0_param(ssl);
        if (inet_pton(AF_INET, server_name.c_str(), &server_v4) == 1) {
            if (X509_VERIFY_PARAM_set1_ip(
                    verify, reinterpret_cast<const unsigned char*>(&server_v4), sizeof(server_v4)) != 1) {
                fail_session();
                return;
            }
        } else if (inet_pton(AF_INET6, server_name.c_str(), &server_v6) == 1) {
            if (X509_VERIFY_PARAM_set1_ip(
                    verify, reinterpret_cast<const unsigned char*>(&server_v6), sizeof(server_v6)) != 1) {
                fail_session();
                return;
            }
        } else {
            if (SSL_set_tlsext_host_name(ssl, server_name.c_str()) != 1 ||
                SSL_set1_host(ssl, server_name.c_str()) != 1) {
                fail_session();
                return;
            }
        }
        SSL_set_connect_state(ssl);
    }
    // Host header must normalize back to the exact stream_key on Origin:
    // - default vhost uses 127.0.0.1 (not a DNS origin host which would become a domain vhost);
    // - explicit domain vhost in stream_key is echoed as Host so Origin derives the same vhost.
    std::string vhost;
    const std::size_t vhost_slash = cmd.stream_key.find('/');
    if (vhost_slash != std::string::npos) {
        vhost = cmd.stream_key.substr(0, vhost_slash);
    }
    std::string host_header = "127.0.0.1";
    if (!vhost.empty() && vhost != "__defaultVhost__") {
        host_header = vhost;
    }
    session->request = "GET " + req_path + " HTTP/1.1\r\nHost: " + host_header + ":" +
                       std::to_string(origin_.port) + "\r\n";
    if (!relay_token_.empty()) {
        session->request.append("X-Relay-Token: ");
        session->request.append(relay_token_);
        session->request.append("\r\n");
    }
    session->request.append("Connection: close\r\n\r\n");

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
    ev.data.u64 = session->id;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        fail_session();
        return;
    }
    sessions_.emplace(session->id, std::move(session));
}

void TcpHttpFlvUpstream::handle_cancel(std::uint64_t session_id) {
    close_session(session_id, /*notify=*/false, /*graceful_eof=*/false, 0);
}

void TcpHttpFlvUpstream::run_loop() {
    std::array<epoll_event, 64> events{};
    std::array<char, 16384> read_buf{};

    while (!stop_.load(std::memory_order_acquire)) {
        const int n = epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), 100);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        for (int i = 0; i < n; ++i) {
            const std::uint64_t sid = events[i].data.u64;
            const std::uint32_t ev = events[i].events;

            if (sid == 0) {
                std::uint64_t drained = 0;
                while (::read(wake_fd_, &drained, sizeof(drained)) > 0) {
                }
                continue;
            }

            auto it = sessions_.find(sid);
            if (it == sessions_.end()) {
                continue;
            }
            PullSession* session = it->second.get();
            const int fd = session->fd.get();
            SSL* ssl = session->ssl.get();

            if ((ev & (EPOLLERR | EPOLLHUP)) != 0 && (ev & EPOLLIN) == 0) {
                close_session(sid, /*notify=*/true, /*graceful_eof=*/false,
                              session->demuxer.http_status());
                continue;
            }

            if ((ev & (EPOLLIN | EPOLLOUT)) != 0 && session->connecting) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 ||
                    so_err != 0) {
                    close_session(sid, /*notify=*/true, /*graceful_eof=*/false, 0);
                    continue;
                }
                session->connecting = false;
            }

            if (!session->connecting && ssl != nullptr &&
                !session->tls_handshake_complete && (ev & (EPOLLIN | EPOLLOUT)) != 0) {
                const int result = SSL_do_handshake(ssl);
                if (result == 1) {
                    session->tls_handshake_complete = true;
                } else {
                    const int ssl_error = SSL_get_error(ssl, result);
                    if (ssl_error == SSL_ERROR_WANT_READ) {
                        epoll_event mod{};
                        mod.events = EPOLLIN | EPOLLRDHUP;
                        mod.data.u64 = sid;
                        (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &mod);
                        continue;
                    }
                    if (ssl_error == SSL_ERROR_WANT_WRITE) {
                        epoll_event mod{};
                        mod.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                        mod.data.u64 = sid;
                        (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &mod);
                        continue;
                    }
                    close_session(sid, /*notify=*/true, /*graceful_eof=*/false, 0);
                    continue;
                }
            }

            const bool write_ready = (ev & EPOLLOUT) != 0 ||
                                     (ssl != nullptr && (ev & EPOLLIN) != 0);
            if (write_ready && !session->connecting &&
                (ssl == nullptr || session->tls_handshake_complete)) {
                bool write_failed = false;
                while (session->request_sent < session->request.size()) {
                    ssize_t sent = 0;
                    if (ssl != nullptr) {
                        const std::size_t remaining = session->request.size() - session->request_sent;
                        const int request_size = static_cast<int>(std::min<std::size_t>(remaining, 1 << 20));
                        sent = SSL_write(ssl, session->request.data() + session->request_sent,
                                         request_size);
                        if (sent <= 0) {
                            const int ssl_error = SSL_get_error(ssl, static_cast<int>(sent));
                            if (ssl_error == SSL_ERROR_WANT_READ) {
                                epoll_event mod{};
                                mod.events = EPOLLIN | EPOLLRDHUP;
                                mod.data.u64 = sid;
                                (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &mod);
                                break;
                            }
                            if (ssl_error == SSL_ERROR_WANT_WRITE) {
                                break;
                            }
                            write_failed = true;
                            break;
                        }
                    } else {
                        sent = ::send(fd, session->request.data() + session->request_sent,
                                      session->request.size() - session->request_sent, MSG_NOSIGNAL);
                    }
                    if (sent < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        write_failed = true;
                        break;
                    }
                    session->request_sent += static_cast<std::size_t>(sent);
                }
                if (write_failed) {
                    close_session(sid, /*notify=*/true, /*graceful_eof=*/false, 0);
                    continue;
                }
                if (session->request_sent >= session->request.size()) {
                    epoll_event mod{};
                    mod.events = EPOLLIN | EPOLLRDHUP;
                    mod.data.u64 = sid;
                    (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &mod);
                }
            }

            if ((ev & (EPOLLIN | EPOLLRDHUP)) != 0 && !session->connecting &&
                (ssl == nullptr || session->tls_handshake_complete) &&
                session->request_sent >= session->request.size()) {
                bool closed = false;
                bool read_blocked = false;
                while (!stop_.load(std::memory_order_acquire)) {
                    ssize_t got = 0;
                    if (ssl != nullptr) {
                        got = SSL_read(ssl, read_buf.data(),
                                       static_cast<int>(read_buf.size()));
                        if (got <= 0) {
                            const int ssl_error = SSL_get_error(ssl, static_cast<int>(got));
                            if (ssl_error == SSL_ERROR_WANT_READ) {
                                read_blocked = true;
                                break;
                            }
                            if (ssl_error == SSL_ERROR_WANT_WRITE) {
                                epoll_event mod{};
                                mod.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                                mod.data.u64 = sid;
                                (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &mod);
                                read_blocked = true;
                                break;
                            }
                            close_session(sid, /*notify=*/true, /*graceful_eof=*/false, 0);
                            closed = true;
                            break;
                        }
                    } else {
                        got = ::recv(fd, read_buf.data(), read_buf.size(), 0);
                    }
                    if (closed) {
                        break;
                    }
                    if (got < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        close_session(sid, /*notify=*/true, /*graceful_eof=*/false,
                                      session->demuxer.http_status());
                        closed = true;
                        break;
                    }
                    if (got == 0) {
                        close_session(sid, /*notify=*/true, /*graceful_eof=*/false,
                                      session->demuxer.http_status());
                        closed = true;
                        break;
                    }

                    const auto status = session->demuxer.feed(
                        std::string_view(read_buf.data(), static_cast<std::size_t>(got)),
                        [session](const flv::FlvTag& tag) {
                            if (!session->notified_connected) {
                                session->notified_connected = true;
                                if (session->callbacks.on_connected) {
                                    session->callbacks.on_connected(session->generation);
                                }
                            }
                            if (session->callbacks.on_tag) {
                                session->callbacks.on_tag(session->generation, tag);
                            }
                        });

                    if (status == flv::FlvDemuxStatus::kOk) {
                        if (session->demuxer.header_parsed() && !session->notified_connected) {
                            session->notified_connected = true;
                            if (session->callbacks.on_connected) {
                                session->callbacks.on_connected(session->generation);
                            }
                        }
                        continue;
                    }
                    if (status == flv::FlvDemuxStatus::kEof) {
                        close_session(sid, /*notify=*/true, /*graceful_eof=*/true,
                                      session->demuxer.http_status());
                        closed = true;
                        break;
                    }
                    close_session(sid, /*notify=*/true, /*graceful_eof=*/false,
                                  session->demuxer.http_status());
                    closed = true;
                    break;
                }
                if (read_blocked) {
                    continue;
                }
                (void)closed;
            }
        }

        // Drain queued start/cancel commands.
        std::vector<Command> cmds;
        {
            std::lock_guard<std::mutex> lock(cmd_mutex_);
            cmds.swap(pending_cmds_);
        }
        for (auto& cmd : cmds) {
            if (stop_.load(std::memory_order_acquire)) {
                break;
            }
            if (cmd.type == Command::Type::kStart) {
                handle_start(cmd);
            } else {
                handle_cancel(cmd.session_id);
            }
        }
    }

    // Close all active fds on thread exit without notifying callbacks.
    sessions_.clear();
}

}  // namespace streamrelay::cluster
