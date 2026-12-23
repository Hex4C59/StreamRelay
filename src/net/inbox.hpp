#pragma once

#include "connection.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace streamrelay {

constexpr std::size_t kMaxOutboundTasks = 2048;
constexpr std::size_t kMaxWorkerTasks = 4096;

struct OutboundTask {
    ConnectionId id = 0;
    std::string data;
    bool close_after = false;
};

struct WorkerTask {
    ConnectionId id = 0;
    AsyncTaskFn fn;
};

class Inbox {
public:
    struct Batch {
        std::deque<Connection> incoming;
        std::deque<OutboundTask> outbound;
        std::deque<WorkerTask> tasks;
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

    bool post_outbound(OutboundTask task) {
        std::lock_guard lock(mutex_);
        if (stopping_ || batch_.outbound.size() >= kMaxOutboundTasks) {
            return false;
        }
        batch_.outbound.emplace_back(std::move(task));
        return true;
    }

    bool post_task(WorkerTask task) {
        std::lock_guard lock(mutex_);
        if (stopping_ || batch_.tasks.size() >= kMaxWorkerTasks) {
            return false;
        }
        batch_.tasks.emplace_back(std::move(task));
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
