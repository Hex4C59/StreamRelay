#pragma once

#include "access/control.hpp"
#include "net/fd.hpp"
#include "rtc/rtp_packet.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace streamrelay::rtc {

struct EndpointKey {
    std::uint32_t address = 0;
    std::uint16_t port = 0;

    bool operator==(const EndpointKey& other) const {
        return address == other.address && port == other.port;
    }
};

struct EndpointKeyHash {
    std::size_t operator()(const EndpointKey& key) const noexcept {
        const std::uint64_t combined =
            (static_cast<std::uint64_t>(key.address) << 16) | static_cast<std::uint64_t>(key.port);
        return std::hash<std::uint64_t>{}(combined);
    }
};

struct RtcConfig {
    std::uint16_t port = 0;
    std::string listen_address = "127.0.0.1";
    std::chrono::milliseconds idle_timeout{30000};
    std::chrono::milliseconds keepalive_interval{1000};
    std::size_t max_datagram_bytes = 1500;
    std::size_t max_endpoints = 4096;
    // Test-only seam invoked on the RTC thread between GrantStore::authorize and
    // endpoint activation. Production leaves it empty.
    std::function<void()> after_authorize;
    std::function<std::chrono::steady_clock::time_point()> feedback_clock = std::chrono::steady_clock::now;
};

struct RtcState {
    std::size_t publishers = 0;
    std::size_t subscribers = 0;
    bool receiving = false;
    std::uint64_t generation = 0;
    std::uint64_t rtp_packets = 0;
    std::uint64_t dropped = 0;
    std::uint64_t rtcp_limited = 0;  // Internal diagnostics; not a media loss.
};

using RtcStateQuery = std::function<RtcState(const std::string& stream_key)>;

class RtcServer {
public:
    RtcServer(RtcConfig config, std::shared_ptr<access::GrantStore> grants);
    ~RtcServer();

    RtcServer(const RtcServer&) = delete;
    RtcServer& operator=(const RtcServer&) = delete;

    bool started() const { return started_.load(std::memory_order_acquire); }
    const std::string& start_error() const { return start_error_; }
    std::uint16_t port() const { return port_; }
    RtcState state(const std::string& stream_key) const;
    std::size_t endpoint_count() const;
    std::size_t stream_count() const;
    void stop();

private:
    struct Endpoint;
    struct StreamState;

    bool bind_socket();
    void loop();
    void handle_datagram(const std::uint8_t* data, std::size_t size,
                         const EndpointKey& from);
    void send_status(const EndpointKey& to, std::string_view status);
    void handle_hello(const std::uint8_t* data, std::size_t size,
                      const EndpointKey& from);
    void handle_rtcp(const std::uint8_t* data, std::size_t size,
                     const std::shared_ptr<Endpoint>& sender);
    void handle_rtp(const std::uint8_t* data, std::size_t size,
                    const std::shared_ptr<Endpoint>& sender);
    std::shared_ptr<Endpoint> remove_endpoint_locked(const EndpointKey& key, std::uint64_t id);
    void remove_endpoint(std::uint64_t id, const EndpointKey& key);
    void detach_endpoint_locked(const std::shared_ptr<Endpoint>& ep);
    void expire(std::chrono::steady_clock::time_point now);
    void flush_keepalives(std::chrono::steady_clock::time_point now);
    void publish_state_locked(const std::string& stream_key, const StreamState& stream);

    RtcConfig config_;
    std::shared_ptr<access::GrantStore> grants_;
    streamrelay::Fd socket_;
    std::uint16_t port_ = 0;
    std::atomic<bool> started_{false};
    std::atomic<bool> stop_{false};
    std::string start_error_;
    std::thread thread_;

    mutable std::mutex state_mutex_;
    std::unordered_map<std::string, RtcState> state_snapshots_;
    std::unordered_map<EndpointKey, std::shared_ptr<Endpoint>, EndpointKeyHash> endpoints_;
    std::unordered_map<std::string, StreamState> streams_;
    std::atomic<std::uint64_t> next_endpoint_id_{1};
    std::uint64_t next_generation_ = 1;
    std::chrono::steady_clock::time_point last_keepalive_;
};

}  // namespace streamrelay::rtc
