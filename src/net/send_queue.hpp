#pragma once

#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

namespace streamrelay {

// One atomic protocol unit (e.g., an HTTP chunk wrapping a single FLV tag) composed of:
//   prefix (chunk size line + FLV tag header)
// + shared immutable payload slice (kept alive by `owner`, never copied per subscriber)
// + suffix (PreviousTagSize + CRLF)
struct SendUnit {
    std::string prefix;
    std::shared_ptr<const void> owner;
    const char* payload_data = nullptr;
    std::size_t payload_size = 0;
    std::string suffix;
    std::size_t offset = 0;
    bool droppable = false;

    std::size_t total_size() const noexcept {
        return prefix.size() + payload_size + suffix.size();
    }

    std::size_t remaining() const noexcept {
        const std::size_t total = total_size();
        return offset < total ? total - offset : 0;
    }

    bool empty() const noexcept { return remaining() == 0; }
};

struct DropResult {
    std::size_t dropped_units = 0;
    std::size_t dropped_bytes = 0;
};

// Scatter-gather send queue owned exclusively by one connection's Worker thread.
class SendQueue {
public:
    static constexpr std::size_t kMaxIovecs = 32;

    void push(SendUnit unit) {
        const std::size_t rem = unit.remaining();
        if (rem == 0) {
            return;
        }
        queued_bytes_ += rem;
        units_.push_back(std::move(unit));
    }

    void clear() {
        units_.clear();
        queued_bytes_ = 0;
    }

    bool empty() const noexcept { return units_.empty(); }
    std::size_t size() const noexcept { return queued_bytes_; }
    std::size_t unit_count() const noexcept { return units_.size(); }

    bool front_partially_sent() const noexcept {
        return !units_.empty() && units_.front().offset > 0;
    }

    // Removes queued droppable units that have NOT started transmission (offset == 0).
    // A partially sent front unit (offset > 0) is strictly preserved to keep wire framing intact.
    DropResult drop_pending_droppable() {
        DropResult result;
        if (units_.empty()) {
            return result;
        }
        std::deque<SendUnit> kept;
        for (std::size_t i = 0; i < units_.size(); ++i) {
            auto& u = units_[i];
            const bool keep = (i == 0 && u.offset > 0) || !u.droppable;
            if (keep) {
                kept.push_back(std::move(u));
            } else {
                const std::size_t rem = u.remaining();
                result.dropped_units += 1;
                result.dropped_bytes += rem;
                queued_bytes_ -= rem;
            }
        }
        units_ = std::move(kept);
        return result;
    }

    // Flushes up to `budget` bytes using scatter-gather `writev_fn(const iovec*, int)`.
    // Returns false on fatal write error (non-EAGAIN, non-EINTR); sets `blocked` on EAGAIN.
    template <class WritevFn>
    bool flush(WritevFn&& writev_fn, std::size_t budget, bool& blocked, std::size_t& bytes_sent) {
        bytes_sent = 0;
        while (!units_.empty() && bytes_sent < budget) {
            std::array<iovec, kMaxIovecs> iov{};
            int iov_count = 0;
            std::size_t remaining_budget = budget - bytes_sent;

            for (const auto& u : units_) {
                if (iov_count >= static_cast<int>(kMaxIovecs) || remaining_budget == 0) {
                    break;
                }
                std::size_t pos = u.offset;
                const std::size_t prefix_len = u.prefix.size();
                const std::size_t payload_end = prefix_len + u.payload_size;
                const std::size_t total_len = payload_end + u.suffix.size();

                if (pos < prefix_len && iov_count < static_cast<int>(kMaxIovecs) &&
                    remaining_budget > 0) {
                    const std::size_t take = std::min(prefix_len - pos, remaining_budget);
                    iov[static_cast<std::size_t>(iov_count)].iov_base =
                        const_cast<char*>(u.prefix.data() + pos);
                    iov[static_cast<std::size_t>(iov_count)].iov_len = take;
                    ++iov_count;
                    pos += take;
                    remaining_budget -= take;
                }
                if (pos >= prefix_len && pos < payload_end &&
                    iov_count < static_cast<int>(kMaxIovecs) && remaining_budget > 0) {
                    const std::size_t rel = pos - prefix_len;
                    const std::size_t take = std::min(u.payload_size - rel, remaining_budget);
                    iov[static_cast<std::size_t>(iov_count)].iov_base =
                        const_cast<char*>(u.payload_data + rel);
                    iov[static_cast<std::size_t>(iov_count)].iov_len = take;
                    ++iov_count;
                    pos += take;
                    remaining_budget -= take;
                }
                if (pos >= payload_end && pos < total_len &&
                    iov_count < static_cast<int>(kMaxIovecs) && remaining_budget > 0) {
                    const std::size_t rel = pos - payload_end;
                    const std::size_t take = std::min(u.suffix.size() - rel, remaining_budget);
                    iov[static_cast<std::size_t>(iov_count)].iov_base =
                        const_cast<char*>(u.suffix.data() + rel);
                    iov[static_cast<std::size_t>(iov_count)].iov_len = take;
                    ++iov_count;
                    remaining_budget -= take;
                }
            }

            if (iov_count == 0) {
                break;
            }

            const ssize_t n = writev_fn(iov.data(), iov_count);
            if (n > 0) {
                std::size_t written = static_cast<std::size_t>(n);
                bytes_sent += written;
                queued_bytes_ -= written;
                while (written > 0 && !units_.empty()) {
                    auto& front = units_.front();
                    const std::size_t rem = front.remaining();
                    if (written >= rem) {
                        written -= rem;
                        units_.pop_front();
                    } else {
                        front.offset += written;
                        written = 0;
                    }
                }
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                blocked = true;
                return true;
            }
            return false;
        }
        return true;
    }

private:
    std::deque<SendUnit> units_;
    std::size_t queued_bytes_ = 0;
};

}  // namespace streamrelay
