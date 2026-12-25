#pragma once

#include "media/stream_hub.hpp"
#include "protocol/flv/demuxer.hpp"
#include "protocol/hls/hls_manager.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace streamrelay::cluster {

using RelayClock = std::chrono::steady_clock;
using RelayTimePoint = RelayClock::time_point;

enum class RelayState : std::uint8_t {
    kIdle = 0,
    kConnecting = 1,
    kLive = 2,
    kGrace = 3,
    kBackoff = 4,
};

enum class AcquireStatus : std::uint8_t {
    kOk = 0,
    kConcurrencyLimited = 1,
    kShutdown = 2,
    kUpstreamDenied = 3,
};

struct EdgeRelayConfig {
    std::chrono::milliseconds grace_period{5000};
    std::chrono::milliseconds hls_lease{10000};
    std::chrono::milliseconds base_backoff{200};
    std::chrono::milliseconds max_backoff{5000};
    std::chrono::milliseconds jitter_max{100};
    std::chrono::milliseconds deny_cooldown{3000};
    std::size_t max_concurrent_pulls = 64;
    std::uint64_t rng_seed = 0x5A17C0DEULL;
};

class UpstreamHandle {
public:
    virtual ~UpstreamHandle() = default;
    virtual void cancel() = 0;
};

struct UpstreamCallbacks {
    std::function<void(std::uint64_t generation)> on_connected;
    std::function<void(std::uint64_t generation, const flv::FlvTag& tag)> on_tag;
    std::function<void(std::uint64_t generation, bool graceful_eof, int http_status)> on_closed;
};

class UpstreamTransport {
public:
    virtual ~UpstreamTransport() = default;
    virtual std::shared_ptr<UpstreamHandle> start_pull(const std::string& stream_key,
                                                       std::uint64_t generation,
                                                       UpstreamCallbacks callbacks) = 0;
    virtual void shutdown() {}
};

class EdgeRelayManager : public std::enable_shared_from_this<EdgeRelayManager> {
public:
    EdgeRelayManager(std::shared_ptr<media::StreamHub> hub,
                     std::shared_ptr<hls::HlsManager> hls,
                     std::shared_ptr<UpstreamTransport> transport,
                     EdgeRelayConfig config = {});
    ~EdgeRelayManager();

    AcquireStatus acquire_flv(const std::string& stream_key,
                              RelayTimePoint now = RelayClock::now());
    void release_flv(const std::string& stream_key,
                     RelayTimePoint now = RelayClock::now());
    AcquireStatus touch_hls(const std::string& stream_key,
                            RelayTimePoint now = RelayClock::now());

    void tick(RelayTimePoint now = RelayClock::now());
    void shutdown();

    // Upstream callback entrypoints (fenced by relay_generation).
    void on_upstream_connected(const std::string& stream_key, std::uint64_t generation);
    void on_upstream_tag(const std::string& stream_key, std::uint64_t generation,
                         const flv::FlvTag& tag);
    void on_upstream_closed(const std::string& stream_key, std::uint64_t generation,
                            bool graceful_eof, int http_status,
                            RelayTimePoint now = RelayClock::now());

    RelayState stream_state(const std::string& stream_key) const;
    std::uint64_t stream_generation(const std::string& stream_key) const;
    std::size_t active_pull_count() const;
    std::uint64_t total_pull_starts(const std::string& stream_key) const;
    bool is_stream_pulling(const std::string& stream_key) const;

private:
    struct StreamEntry {
        RelayState state = RelayState::kIdle;
        std::uint64_t relay_generation = 0;
        std::uint64_t hub_generation = 0;
        bool hub_active = false;
        bool has_slot = false;
        std::size_t flv_viewers = 0;
        RelayTimePoint hls_lease_until{};
        RelayTimePoint grace_deadline{};
        RelayTimePoint next_retry_at{};
        RelayTimePoint deny_until{};
        std::uint32_t retry_attempt = 0;
        std::uint64_t pull_starts = 0;
        std::shared_ptr<UpstreamHandle> handle;
    };

    struct PendingStart {
        std::string stream_key;
        std::uint64_t relay_generation = 0;
        std::uint64_t start_hub_generation = 0;
    };

    struct PendingStop {
        std::string stream_key;
        std::uint64_t relay_generation = 0;
        std::uint64_t stop_hub_generation = 0;
        const char* reason = "stopped";
        std::shared_ptr<UpstreamHandle> handle;
    };

    bool has_demand_locked(const StreamEntry& entry, RelayTimePoint now) const;
    std::chrono::milliseconds compute_backoff_locked(std::uint32_t attempt);
    void launch_pull(const PendingStart& start);
    void execute_stop(const PendingStop& stop);

    std::shared_ptr<media::StreamHub> hub_;
    std::shared_ptr<hls::HlsManager> hls_;
    std::shared_ptr<UpstreamTransport> transport_;
    EdgeRelayConfig config_;

    mutable std::mutex mutex_;
    bool shutdown_ = false;
    std::uint64_t next_relay_gen_ = 0;
    std::uint64_t next_hub_gen_ = 0;
    std::size_t active_pulls_ = 0;
    std::uint64_t rng_state_ = 0;
    std::unordered_map<std::string, StreamEntry> streams_;
};

}  // namespace streamrelay::cluster
