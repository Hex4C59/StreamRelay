#include "server.hpp"

#include "fd.hpp"
#include "worker.hpp"

#include <cstdio>
#include <memory>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>

namespace streamrelay {

namespace {

void prepare_diagnostics() {
    // Reopen a pipe with its own file description. F_SETFL on inherited stderr
    // would also change the parent process's flags.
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

}  // namespace

void serve(const Options& options, SessionFactory factory) {
    prepare_diagnostics();
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    checked(sigprocmask(SIG_BLOCK, &mask, nullptr), "block signals");
    Fd signals(checked(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK), "signalfd"));
    Fd listener(checked(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), "socket"));
    const int reuse = 1;
    checked(setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)), "reuse");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(options.port);
    auto* address = reinterpret_cast<sockaddr*>(&addr);
    checked(bind(listener.get(), address, sizeof(addr)), "bind");
    checked(listen(listener.get(), SOMAXCONN), "listen");
    socklen_t length = sizeof(addr);
    checked(getsockname(listener.get(), address, &length), "getsockname");

    Fd poller(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1"));
    watch(poller.get(), EPOLL_CTL_ADD, listener.get(), EPOLLIN, 1);
    watch(poller.get(), EPOLL_CTL_ADD, signals.get(), EPOLLIN, 2);
    Slots slots;
    Shutdown shutdown;
    std::vector<std::unique_ptr<Worker>> workers;
    for (int i = 0; i < options.workers; ++i) {
        try {
            workers.push_back(std::make_unique<Worker>(options, slots, shutdown, factory));
        } catch (const std::exception& error) {
            // Release descriptors before formatting the failure (including EMFILE).
            listener = Fd{};
            workers.clear();
            throw std::runtime_error("worker " + std::to_string(i) + ": " + error.what());
        }
    }
    std::printf("READY %s://127.0.0.1:%d\n", options.ready_scheme.c_str(), ntohs(addr.sin_port));
    std::fflush(stdout);

    std::size_t next = 0;
    bool more = false;
    for (;;) {
        epoll_event event{};
        const int n = epoll_wait(poller.get(), &event, 1, more ? 0 : -1);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        checked(n, "listener wait");
        if (n && event.data.u64 == 2) {
            shutdown.request();
            listener = Fd{};
            for (auto& worker : workers) {
                worker->wake_for_stop();
            }
            std::fputs("DRAINING\n", stderr);
            return;
        }
        more = true;
        for (int i = 0; i < 32; ++i) {
            Fd client(accept4(listener.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (client.get() < 0) {
                if (errno == EAGAIN) {
                    more = false;
                    break;
                }
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                checked(-1, "accept4");
            }
            // Bound kernel buffering too, so a stopped reader cannot hide a user-space backlog.
            const int send_buffer = 32768;
            if (setsockopt(client.get(), SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)) < 0) {
                std::perror("SO_SNDBUF");
                continue;
            }
            workers[next]->submit(std::move(client));
            next = (next + 1) % workers.size();
        }
    }
}

}  // namespace streamrelay
