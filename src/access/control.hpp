#pragma once

#include "net/session.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace streamrelay::access {

enum class Purpose : std::uint8_t {
    kPublish = 0,
    kWatch = 1,
    kRelay = 2,
    kRtcPublish = 3,
    kRtcListen = 4,
};

struct StreamState {
    bool publishing = false;
    std::uint64_t generation = 0;
    bool ready = false;
    std::size_t subscribers = 0;
};

struct RtcSessionState {
    std::size_t publishers = 0;
    std::size_t subscribers = 0;
    bool receiving = false;
    std::uint64_t generation = 0;
    std::uint64_t rtp_packets = 0;
    std::uint64_t dropped = 0;
};

using StreamStateQuery = std::function<StreamState(const std::string& stream_key)>;
using RtcSessionStateQuery = std::function<RtcSessionState(const std::string& stream_key)>;

// Extracts the `token` query parameter from an HTTP/RTMP path or target.
// Returns an empty view when absent or malformed.
std::string_view token_from_query(std::string_view target);

// Decodes percent-escaped form/query values. Returns false on invalid escapes.
bool percent_decode(std::string_view input, std::string& out);

// Constant-time string equality for control tokens.
bool constant_time_equal(std::string_view a, std::string_view b);

// Thread-safe registry of short-lived opaque media tickets and the connections using them.
class GrantStore {
public:
    explicit GrantStore(std::string state_path = {});

    struct Entry {
        std::string stream_key;
        std::string scope;
        Purpose purpose = Purpose::kWatch;
        std::int64_t expires_at_ms = 0;
        bool revoked = false;
        std::vector<std::pair<std::uint64_t, AsyncPostTaskFn>> connections;
    };

    struct RevokeResult {
        std::size_t revoked = 0, closed = 0;
        bool committed = true;
    };
    struct Counts {
        std::size_t active = 0, revoked = 0, expired = 0;
        std::size_t publish = 0, watch = 0, relay = 0;
        std::size_t rtc_publish = 0, rtc_listen = 0, rtc_endpoints = 0;
    };

    bool register_grant(std::string_view token, std::string_view stream_key, Purpose purpose,
                        std::int64_t expires_at_ms, std::string_view scope = {});
    bool renew_grant(std::string_view token, std::int64_t expires_at_ms);
    bool verify(std::string_view token, std::string_view stream_key, Purpose purpose);
    // Validate and register under the same lock as revoke/expiry, before admitting media.
    [[nodiscard]] bool authorize(std::string_view token, std::string_view stream_key,
                                 Purpose purpose, const SessionContext& ctx);
    void detach(std::string_view token, std::uint64_t connection_id);
    std::size_t revoke(std::string_view token);
    RevokeResult revoke_with_status(std::string_view token);
    // Empty scope never matches a revocation. An unfiltered count is read-only.
    RevokeResult revoke_group(std::string_view scope);
    Counts counts(std::string_view scope = {}) const;
    // A scoped publisher explicitly retired this key and no ordinary
    // publisher or viewer has a current grant. This does not revoke access.
    bool can_release_media(std::string_view stream_key) const;
    std::size_t sweep_expired();
    std::size_t size() const;

private:
    static std::string token_digest(std::string_view token);
    static std::int64_t now_ms();

    bool persist_locked() const;
    void load_state();

    // Move callbacks out while holding the authorization lock, then dispatch after unlocking.
    static std::vector<AsyncPostTaskFn> take_connections_locked(Entry& entry);
    static std::size_t dispatch_close_tasks(const std::vector<AsyncPostTaskFn>& tasks,
                                            std::string_view reason);

    mutable std::mutex mutex_;
    std::string state_path_;
    std::unordered_map<std::string, Entry> entries_;
};

struct ControlConfig {
    std::uint16_t port = 0;
    std::string token;
};

// Loopback-only HTTP control endpoint. Runs on its own thread until stop() or destruction.
class ControlServer {
public:
    ControlServer(ControlConfig config, std::shared_ptr<GrantStore> grants,
                  StreamStateQuery query, RtcSessionStateQuery rtc_query = {});
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    void stop();
    bool started() const { return started_.load(std::memory_order_acquire); }
    const std::string& start_error() const { return start_error_; }

private:
    bool bind_listener();
    void loop();
    void handle_client(int fd);

    ControlConfig config_;
    std::shared_ptr<GrantStore> grants_;
    StreamStateQuery query_;
    RtcSessionStateQuery rtc_query_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> started_{false};
    std::string start_error_;
    int listener_fd_ = -1;
    std::thread thread_;
};

}  // namespace streamrelay::access
