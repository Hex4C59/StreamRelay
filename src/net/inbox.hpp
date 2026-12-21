#pragma once

#include "connection.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <mutex>
#include <utility>

namespace streamrelay {

class Inbox {
public:
    struct Batch {
        std::deque<Connection> incoming;
        std::array<ConnectionId, kCapacity> closing{};
    };

    bool post(Connection client) {
        std::lock_guard lock(mutex_);
        if (stopping_ || batch_.incoming.size() >= 64) {
            return false;
        }
        batch_.incoming.emplace_back(std::move(client));
        return true;
    }

    void request_close(ConnectionId id) {
        std::lock_guard lock(mutex_);
        auto& pending = batch_.closing[id % kCapacity];
        pending = std::max(pending, id);
    }

    void stop() {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }

    Batch take() {
        Batch result;
        std::lock_guard lock(mutex_);
        std::swap(result, batch_);
        return result;
    }

private:
    std::mutex mutex_;
    Batch batch_;
    bool stopping_ = false;
};

}  // namespace streamrelay
