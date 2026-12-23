#include "cluster/http_flv_upstream.hpp"

#include "protocol/flv/demuxer.hpp"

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

bool resolve_ipv4(const OriginEndpoint& origin, sockaddr_in& out_addr) {
    std::memset(&out_addr, 0, sizeof(out_addr));
    out_addr.sin_family = AF_INET;
    out_addr.sin_port = htons(origin.port);
    if (inet_pton(AF_INET, origin.host.c_str(), &out_addr.sin_addr) == 1) {
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(origin.host.c_str(), nullptr, &hints, &res) != 0 || res == nullptr) {
        return false;
    }
    const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
    out_addr.sin_addr = sin->sin_addr;
    freeaddrinfo(res);
    return true;
}

}  // namespace

bool parse_origin_endpoint(std::string_view spec, OriginEndpoint& out) {
    const std::size_t colon = spec.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= spec.size()) {
        return false;
    }
    const std::string_view host = spec.substr(0, colon);
    const std::string_view port_str = spec.substr(colon + 1);
    for (unsigned char c : host) {
        if (c <= 0x20 || c >= 0x7F || c == '/' || c == ':') {
            return false;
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
    int fd = -1;
    bool connecting = true;
    bool notified_connected = false;
    std::string request;
    std::size_t request_sent = 0;
    flv::HttpFlvClientDemuxer demuxer;
    UpstreamCallbacks callbacks;

    ~PullSession() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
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

TcpHttpFlvUpstream::TcpHttpFlvUpstream(OriginEndpoint origin) : origin_(std::move(origin)) {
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
}

void TcpHttpFlvUpstream::close_session(std::uint64_t session_id, bool notify, bool graceful_eof,
                                       int http_status) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return;
    }
    auto session = std::move(it->second);
    sessions_.erase(it);
    if (session->fd >= 0) {
        (void)epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, session->fd, nullptr);
        ::close(session->fd);
        session->fd = -1;
    }
    if (notify && session->callbacks.on_closed) {
        session->callbacks.on_closed(session->generation, graceful_eof, http_status);
    }
}

void TcpHttpFlvUpstream::handle_start(Command& cmd) {
    std::string req_path;
    if (!build_flv_request_path(cmd.stream_key, req_path)) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 400);
        }
        return;
    }

    sockaddr_in addr{};
    if (!resolve_ipv4(origin_, addr)) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        ::close(fd);
        if (cmd.callbacks.on_closed) {
            cmd.callbacks.on_closed(cmd.generation, false, 0);
        }
        return;
    }

    auto session = std::make_unique<PullSession>();
    session->id = cmd.session_id;
    session->generation = cmd.generation;
    session->fd = fd;
    session->connecting = (rc < 0);
    session->callbacks = std::move(cmd.callbacks);
    session->request = "GET " + req_path + " HTTP/1.1\r\nHost: " + origin_.host + ":" +
                       std::to_string(origin_.port) + "\r\nConnection: close\r\n\r\n";

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
    ev.data.u64 = session->id;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        ::close(fd);
        session->fd = -1;
        if (session->callbacks.on_closed) {
            session->callbacks.on_closed(session->generation, false, 0);
        }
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

            if ((ev & (EPOLLERR | EPOLLHUP)) != 0 && (ev & EPOLLIN) == 0) {
                close_session(sid, /*notify=*/true, /*graceful_eof=*/false,
                              session->demuxer.http_status());
                continue;
            }

            if ((ev & EPOLLOUT) != 0) {
                if (session->connecting) {
                    int so_err = 0;
                    socklen_t len = sizeof(so_err);
                    if (getsockopt(session->fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 ||
                        so_err != 0) {
                        close_session(sid, /*notify=*/true, /*graceful_eof=*/false, 0);
                        continue;
                    }
                    session->connecting = false;
                }
                bool write_failed = false;
                while (session->request_sent < session->request.size()) {
                    const ssize_t sent = ::send(
                        session->fd, session->request.data() + session->request_sent,
                        session->request.size() - session->request_sent, MSG_NOSIGNAL);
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
                    (void)epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, session->fd, &mod);
                }
            }

            if ((ev & (EPOLLIN | EPOLLRDHUP)) != 0) {
                bool closed = false;
                while (!stop_.load(std::memory_order_acquire)) {
                    const ssize_t got = ::recv(session->fd, read_buf.data(), read_buf.size(), 0);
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
