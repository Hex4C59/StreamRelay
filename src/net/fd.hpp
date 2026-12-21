#pragma once

#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace streamrelay {

inline int checked(int result, const char* operation) {
    if (result < 0) {
        const int error = errno;
        // At descriptor exhaustion even formatting a system category may need a file.
        if (error == EMFILE || error == ENFILE) {
            throw std::runtime_error(std::string(operation) + ": descriptor limit reached");
        }
        throw std::system_error(error, std::generic_category(), operation);
    }
    return result;
}

class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    int get() const noexcept { return fd_; }

private:
    int fd_;
};

inline void watch(int poller, int op, int fd, std::uint32_t flags, std::uint64_t key) {
    epoll_event event{};
    event.events = flags | EPOLLET;
    event.data.u64 = key;
    checked(epoll_ctl(poller, op, fd, &event), "epoll_ctl");
}

}  // namespace streamrelay
