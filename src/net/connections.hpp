#pragma once

#include "connection.hpp"

#include <unordered_map>

namespace streamrelay {

// Only the owning reactor touches these tables. All lookups use the full
// generation-tagged ID, including events already copied out of epoll.
class Connections {
public:
    void insert(Connection entry) {
        const auto id = entry.lease.id;
        alarms_.emplace(entry.deadlines.next(), id);
        clients_.emplace(id, std::move(entry));
    }

    Connection* find(ConnectionId id) {
        const auto it = clients_.find(id);
        return it == clients_.end() ? nullptr : &it->second;
    }

    void refresh(ConnectionId id, Time previous, Time next) {
        if (previous != next) {
            alarms_.erase({previous, id});
            alarms_.emplace(next, id);
        }
    }

    bool close(ConnectionId id) {
        const auto it = clients_.find(id);
        if (it == clients_.end()) {
            return false;
        }
        alarms_.erase({it->second.deadlines.next(), id});
        clients_.erase(it);
        return true;
    }

    Time earliest() const {
        return alarms_.empty() ? Time::max() : alarms_.begin()->first;
    }

    Connection* due(Time now) {
        if (alarms_.empty() || earliest() > now) {
            return nullptr;
        }
        return find(alarms_.begin()->second);
    }

    void clear() {
        clients_.clear();
        alarms_.clear();
    }

    void begin_drain() {
        for (auto it = clients_.begin(); it != clients_.end();) {
            auto& client = it->second;
            if (!client.output.size()) {
                it = clients_.erase(it);
            } else {
                client.eof = true;
                ++it;
            }
        }
        alarms_.clear();
    }

    std::size_t size() const { return clients_.size(); }
    std::size_t alarm_count() const { return alarms_.size(); }

private:
    std::unordered_map<ConnectionId, Connection> clients_;
    Alarms alarms_;
};

}  // namespace streamrelay
