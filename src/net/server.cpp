#include "server.hpp"

#include "access/control.hpp"
#include "fd.hpp"
#include "worker.hpp"

#include <arpa/inet.h>
#include <system_error>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>

namespace streamrelay {

namespace {

void prepare_diagnostics() {
    struct stat info{};
    if (fstat(STDERR_FILENO, &info) == 0 && S_ISFIFO(info.st_mode)) {
        Fd pipe(checked(open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_CLOEXEC),
                        "open diagnostics"));
        checked(dup2(pipe.get(), STDERR_FILENO), "redirect diagnostics");
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        checked(-1, "ignore SIGPIPE");
    }
}

Fd bind_listener_address(const std::string& ipv4, std::uint16_t port, std::uint16_t& bound_port,
                         const char* label) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ipv4.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error(std::string(label) + " listen invalid IPv4 address: " + ipv4);
    }
    const std::string context = std::string(label) + " listen " + ipv4 + ":" +
                                std::to_string(port);
    try {
        Fd listener(checked(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0),
                            context.c_str()));
        const int reuse = 1;
        checked(setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)),
                "reuse");
        auto* address = reinterpret_cast<sockaddr*>(&addr);
        if (::bind(listener.get(), address, sizeof(addr)) != 0) {
            const int err = errno;
            throw std::system_error(err, std::generic_category(), context + " bind");
        }
        checked(listen(listener.get(), SOMAXCONN), context.c_str());
        socklen_t length = sizeof(addr);
        checked(getsockname(listener.get(), address, &length), "getsockname");
        bound_port = ntohs(addr.sin_port);
        return listener;
    } catch (const std::exception& error) {
        throw std::runtime_error(context + " failed: " + error.what());
    }
}

}  // namespace

sigset_t block_shutdown_signals() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    const int err = pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    if (err != 0) throw std::system_error(err, std::generic_category(), "block signals");
    return mask;
}

void serve(const Options& options, SessionFactory factory, SessionFactory http_factory,
           TickCallback on_tick, std::shared_ptr<access::GrantStore> grants,
           access::StreamStateQuery stream_state, access::RtcSessionStateQuery rtc_state) {
    prepare_diagnostics();
    const auto mask = block_shutdown_signals();
    Fd signals(checked(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK), "signalfd"));

    std::uint16_t rtmp_port = 0;
    Fd listener;
    if (options.enable_primary) {
        listener = bind_listener_address(options.listen_address, options.port, rtmp_port, "rtmp");
    }

    std::uint16_t http_port = 0;
    Fd http_listener;
    if (options.enable_http) {
        http_listener =
            bind_listener_address(options.listen_address, options.http_port, http_port, "http");
    }

    Fd poller(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1"));
    if (options.enable_primary) {
        watch(poller.get(), EPOLL_CTL_ADD, listener.get(), EPOLLIN, 1);
    }
    watch(poller.get(), EPOLL_CTL_ADD, signals.get(), EPOLLIN, 2);
    if (options.enable_http) {
        watch(poller.get(), EPOLL_CTL_ADD, http_listener.get(), EPOLLIN, 3);
    }

    std::shared_ptr<access::ControlServer> control_server;
    if (options.control_port != 0) {
        control_server = std::make_shared<access::ControlServer>(
            access::ControlConfig{options.control_port, options.control_token},
            grants, std::move(stream_state), std::move(rtc_state));
        if (!control_server->started()) {
            const std::string error = control_server->start_error();
            control_server.reset();
            throw std::runtime_error(error);
        }
    }

    Slots slots;
    Shutdown shutdown;
    std::vector<std::unique_ptr<Worker>> workers;
    auto sweep_tick = [grants]() {
        if (grants) {
            (void)grants->sweep_expired();
        }
    };
    for (int i = 0; i < options.workers; ++i) {
        try {
            TickCallback tick = i == 0 ? [on_tick, sweep_tick]() {
                sweep_tick();
                if (on_tick) on_tick();
            } : TickCallback{};
            workers.push_back(std::make_unique<Worker>(
                options, slots, shutdown, factory, http_factory, std::move(tick)));
        } catch (const std::exception& error) {
            listener = Fd{};
            http_listener = Fd{};
            workers.clear();
            control_server.reset();
            throw std::runtime_error("worker " + std::to_string(i) + ": " + error.what());
        }
    }

    const char* const bind_host = options.listen_address.c_str();
    constexpr const char* kSchemeSep = "://";
    if (options.enable_primary && options.enable_http && options.rtc_port != 0) {
        std::printf("READY %s%s%s:%d %s%s%s:%d rtc.udp://%s:%d\n", options.ready_scheme.c_str(),
                    kSchemeSep, bind_host, rtmp_port, "http", kSchemeSep, bind_host, http_port,
                    bind_host, static_cast<int>(options.rtc_port));
    } else if (options.enable_primary && options.enable_http) {
        std::printf("READY %s%s%s:%d %s%s%s:%d\n", options.ready_scheme.c_str(), kSchemeSep,
                    bind_host, rtmp_port, "http", kSchemeSep, bind_host, http_port);
    } else if (options.enable_http) {
        std::printf("READY %s%s%s:%d\n", "http", kSchemeSep, bind_host, http_port);
    } else {
        std::printf("READY %s%s%s:%d\n", options.ready_scheme.c_str(), kSchemeSep, bind_host,
                    rtmp_port);
    }
    std::fflush(stdout);

    std::size_t next = 0;
    bool more = false;
    const auto accept_from = [&](Fd& lfd, std::uint8_t kind) {
        for (int i = 0; i < 32; ++i) {
            Fd client(accept4(lfd.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (client.get() < 0) {
                if (errno == EAGAIN) {
                    return false;
                }
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                checked(-1, "accept4");
            }
            const int send_buffer = 32768;
            if (setsockopt(client.get(), SOL_SOCKET, SO_SNDBUF, &send_buffer,
                           sizeof(send_buffer)) < 0) {
                std::perror("SO_SNDBUF");
                continue;
            }
            const int nodelay = 1;
            (void)setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            workers[next]->submit(std::move(client), kind);
            next = (next + 1) % workers.size();
        }
        return true;
    };

    for (;;) {
        std::array<epoll_event, 4> events{};
        const int n = epoll_wait(poller.get(), events.data(), events.size(), more ? 0 : -1);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        checked(n, "listener wait");
        bool has_more = false;
        for (int i = 0; i < n; ++i) {
            const auto tag = events[i].data.u64;
            if (tag == 2) {
                shutdown.request();
                listener = Fd{};
                http_listener = Fd{};
                std::fputs("DRAINING\n", stderr);
                return;
            }
            if (tag == 1 && options.enable_primary) {
                if (accept_from(listener, 0)) {
                    has_more = true;
                }
            } else if (tag == 3 && options.enable_http) {
                if (accept_from(http_listener, 1)) {
                    has_more = true;
                }
            }
        }
        if (n == 0 && more) {
            if (options.enable_primary && accept_from(listener, 0)) {
                has_more = true;
            }
            if (options.enable_http && accept_from(http_listener, 1)) {
                has_more = true;
            }
        }
        more = has_more;
    }
}

}  // namespace streamrelay
