#include "cluster/edge_relay.hpp"

#include "protocol/flv/muxer.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

namespace streamrelay::cluster {

EdgeRelayManager::EdgeRelayManager(std::shared_ptr<media::StreamHub> hub,
                                   std::shared_ptr<hls::HlsManager> hls,
                                   std::shared_ptr<UpstreamTransport> transport,
                                   EdgeRelayConfig config)
    : hub_(std::move(hub)),
      hls_(std::move(hls)),
      transport_(std::move(transport)),
      config_(config),
      rng_state_(config.rng_seed == 0 ? 0x9E3779B97F4A7C15ULL : config.rng_seed) {}

EdgeRelayManager::~EdgeRelayManager() {
    shutdown();
}

bool EdgeRelayManager::has_demand_locked(const StreamEntry& entry, RelayTimePoint now) const {
    return entry.flv_viewers > 0 || (entry.hls_lease_until != RelayTimePoint{} && now < entry.hls_lease_until);
}

std::chrono::milliseconds EdgeRelayManager::compute_backoff_locked(std::uint32_t attempt) {
    const std::uint32_t shift = std::min<std::uint32_t>(attempt, 10U);
    const std::int64_t base = std::max<std::int64_t>(1, config_.base_backoff.count());
    const std::int64_t cap = std::max<std::int64_t>(base, config_.max_backoff.count());
    std::int64_t delay = base;
    for (std::uint32_t i = 0; i < shift; ++i) {
        if (delay >= cap) {
            delay = cap;
            break;
        }
        delay = std::min<std::int64_t>(cap, delay * 2);
    }

    std::int64_t jitter = 0;
    if (config_.jitter_max.count() > 0) {
        // xorshift64* for deterministic, lock-held micro-jitter.
        rng_state_ ^= rng_state_ >> 12;
        rng_state_ ^= rng_state_ << 25;
        rng_state_ ^= rng_state_ >> 27;
        const std::uint64_t r = rng_state_ * 0x2545F4914F6CDD1DULL;
        jitter = static_cast<std::int64_t>(r % static_cast<std::uint64_t>(config_.jitter_max.count() + 1));
    }
    return std::chrono::milliseconds(delay + jitter);
}

void EdgeRelayManager::launch_pull(const PendingStart& start) {
    std::fprintf(stderr, "EDGE_RELAY_START key=%s gen=%llu\n", start.stream_key.c_str(),
                 static_cast<unsigned long long>(start.relay_generation));
    std::fflush(stderr);
    if (start.start_hub_generation != 0) {
        if (hub_) {
            (void)hub_->on_publish_start(start.stream_key, start.start_hub_generation);
        }
        if (hls_) {
            hls_->on_publish_start(start.stream_key, start.start_hub_generation);
        }
    }
    if (!transport_) {
        return;
    }

    std::weak_ptr<EdgeRelayManager> weak_self = weak_from_this();
    UpstreamCallbacks cbs;
    cbs.on_connected = [weak_self, key = start.stream_key](std::uint64_t gen) {
        if (auto self = weak_self.lock()) {
            self->on_upstream_connected(key, gen);
        }
    };
    cbs.on_tag = [weak_self, key = start.stream_key](std::uint64_t gen, const flv::FlvTag& tag) {
        if (auto self = weak_self.lock()) {
            self->on_upstream_tag(key, gen, tag);
        }
    };
    cbs.on_closed = [weak_self, key = start.stream_key](std::uint64_t gen, bool eof, int status) {
        if (auto self = weak_self.lock()) {
            self->on_upstream_closed(key, gen, eof, status);
        }
    };

    auto handle = transport_->start_pull(start.stream_key, start.relay_generation, std::move(cbs));
    if (!handle) {
        on_upstream_closed(start.stream_key, start.relay_generation, /*graceful_eof=*/false, 0);
        return;
    }

    bool cancel_immediately = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = streams_.find(start.stream_key);
        if (shutdown_ || it == streams_.end() ||
            it->second.relay_generation != start.relay_generation ||
            it->second.state == RelayState::kIdle ||
            it->second.state == RelayState::kBackoff) {
            cancel_immediately = true;
        } else {
            it->second.handle = handle;
        }
    }
    if (cancel_immediately) {
        handle->cancel();
    }
}

void EdgeRelayManager::execute_stop(const PendingStop& stop) {
    if (stop.handle) {
        stop.handle->cancel();
    }
    if (stop.stop_hub_generation != 0) {
        if (hub_) {
            (void)hub_->on_publish_stop(stop.stream_key, stop.stop_hub_generation);
        }
        if (hls_) {
            hls_->on_publish_stop(stop.stream_key, stop.stop_hub_generation);
        }
    }
    if (stop.relay_generation != 0) {
        std::fprintf(stderr, "EDGE_RELAY_STOP key=%s gen=%llu reason=%s\n",
                     stop.stream_key.c_str(),
                     static_cast<unsigned long long>(stop.relay_generation),
                     stop.reason ? stop.reason : "stopped");
        if (stop.reason != nullptr && std::string_view(stop.reason) == "upstream_denied") {
            std::fprintf(stderr, "EDGE_RELAY_DENIED key=%s cooldown_ms=%lld\n",
                         stop.stream_key.c_str(),
                         static_cast<long long>(config_.deny_cooldown.count()));
        }
        std::fflush(stderr);
    }
}

AcquireStatus EdgeRelayManager::acquire_flv(const std::string& stream_key, RelayTimePoint now) {
    PendingStart pending_start;
    bool need_start = false;
    std::uint64_t ensure_hub_gen = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return AcquireStatus::kShutdown;
        }
        auto& entry = streams_[stream_key];
        if (entry.deny_until != RelayTimePoint{}) {
            if (entry.state == RelayState::kIdle && now >= entry.deny_until) {
                entry.deny_until = RelayTimePoint{};
            } else {
                return AcquireStatus::kUpstreamDenied;
            }
        }
        if (entry.state == RelayState::kIdle) {
            if (active_pulls_ >= config_.max_concurrent_pulls) {
                return AcquireStatus::kConcurrencyLimited;
            }
            ++active_pulls_;
            entry.has_slot = true;
            entry.flv_viewers += 1;
            entry.state = RelayState::kConnecting;
            entry.relay_generation = ++next_relay_gen_;
            entry.retry_attempt = 0;
            entry.pull_starts += 1;
            if (!entry.hub_active) {
                entry.hub_generation = ++next_hub_gen_;
                entry.hub_active = true;
                if (hub_) {
                    (void)hub_->on_publish_start(stream_key, entry.hub_generation);
                }
                if (hls_) {
                    hls_->on_publish_start(stream_key, entry.hub_generation);
                }
            }
            pending_start.stream_key = stream_key;
            pending_start.relay_generation = entry.relay_generation;
            need_start = true;
        } else if (entry.state == RelayState::kGrace) {
            entry.flv_viewers += 1;
            entry.state = RelayState::kLive;
            entry.grace_deadline = RelayTimePoint{};
        } else {
            // kConnecting, kLive, or kBackoff: coalesce into existing relay state.
            entry.flv_viewers += 1;
            if (!entry.hub_active) {
                entry.hub_generation = ++next_hub_gen_;
                entry.hub_active = true;
                if (hub_) {
                    (void)hub_->on_publish_start(stream_key, entry.hub_generation);
                }
                if (hls_) {
                    hls_->on_publish_start(stream_key, entry.hub_generation);
                }
            }
        }
        (void)now;
        (void)ensure_hub_gen;
    }

    if (need_start) {
        launch_pull(pending_start);
    }
    return AcquireStatus::kOk;
}

void EdgeRelayManager::release_flv(const std::string& stream_key, RelayTimePoint now) {
    PendingStop pending_stop;
    bool need_stop = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = streams_.find(stream_key);
        if (it == streams_.end()) {
            return;
        }
        auto& entry = it->second;
        if (entry.flv_viewers > 0) {
            entry.flv_viewers -= 1;
        }
        if (has_demand_locked(entry, now)) {
            return;
        }

        if (entry.state == RelayState::kLive) {
            entry.state = RelayState::kGrace;
            entry.grace_deadline = now + config_.grace_period;
        } else if (entry.state == RelayState::kConnecting || entry.state == RelayState::kBackoff) {
            entry.state = RelayState::kIdle;
            entry.next_retry_at = RelayTimePoint{};
            entry.retry_attempt = 0;
            if (entry.has_slot) {
                --active_pulls_;
                entry.has_slot = false;
            }
            pending_stop.stream_key = stream_key;
            pending_stop.relay_generation = entry.relay_generation;
            pending_stop.reason = "no_demand";
            pending_stop.handle = std::move(entry.handle);
            if (entry.hub_active) {
                entry.hub_active = false;
                pending_stop.stop_hub_generation = entry.hub_generation;
            }
            need_stop = true;
        }
    }

    if (need_stop) {
        execute_stop(pending_stop);
    }
}

AcquireStatus EdgeRelayManager::touch_hls(const std::string& stream_key, RelayTimePoint now) {
    PendingStart pending_start;
    bool need_start = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return AcquireStatus::kShutdown;
        }
        auto& entry = streams_[stream_key];
        if (entry.deny_until != RelayTimePoint{}) {
            if (entry.state == RelayState::kIdle && now >= entry.deny_until) {
                entry.deny_until = RelayTimePoint{};
            } else {
                return AcquireStatus::kUpstreamDenied;
            }
        }
        const RelayTimePoint new_lease = now + config_.hls_lease;
        if (entry.state == RelayState::kIdle) {
            if (active_pulls_ >= config_.max_concurrent_pulls) {
                return AcquireStatus::kConcurrencyLimited;
            }
            ++active_pulls_;
            entry.has_slot = true;
            entry.hls_lease_until = new_lease;
            entry.state = RelayState::kConnecting;
            entry.relay_generation = ++next_relay_gen_;
            entry.retry_attempt = 0;
            entry.pull_starts += 1;
            if (!entry.hub_active) {
                entry.hub_generation = ++next_hub_gen_;
                entry.hub_active = true;
                if (hub_) {
                    (void)hub_->on_publish_start(stream_key, entry.hub_generation);
                }
                if (hls_) {
                    hls_->on_publish_start(stream_key, entry.hub_generation);
                }
            }
            pending_start.stream_key = stream_key;
            pending_start.relay_generation = entry.relay_generation;
            need_start = true;
        } else {
            if (entry.hls_lease_until == RelayTimePoint{} || new_lease > entry.hls_lease_until) {
                entry.hls_lease_until = new_lease;
            }
            if (entry.state == RelayState::kGrace) {
                entry.state = RelayState::kLive;
                entry.grace_deadline = RelayTimePoint{};
            }
        }
    }

    if (need_start) {
        launch_pull(pending_start);
    }
    return AcquireStatus::kOk;
}

void EdgeRelayManager::on_upstream_connected(const std::string& stream_key,
                                             std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdown_) {
        return;
    }
    auto it = streams_.find(stream_key);
    if (it == streams_.end() || it->second.relay_generation != generation) {
        return;
    }
    if (it->second.state == RelayState::kConnecting) {
        it->second.state = RelayState::kLive;
        it->second.retry_attempt = 0;
    }
}

void EdgeRelayManager::on_upstream_tag(const std::string& stream_key, std::uint64_t generation,
                                       const flv::FlvTag& tag) {
    std::uint64_t hub_gen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        auto it = streams_.find(stream_key);
        if (it == streams_.end() || it->second.relay_generation != generation) {
            return;
        }
        auto& entry = it->second;
        if (entry.state == RelayState::kConnecting) {
            entry.state = RelayState::kLive;
            entry.retry_attempt = 0;
        }
        if (entry.state != RelayState::kLive && entry.state != RelayState::kGrace) {
            return;
        }
        if (!entry.hub_active) {
            return;
        }
        hub_gen = entry.hub_generation;
    }

    const auto* data = tag.payload.data();
    const std::size_t size = tag.payload.size();
    if (tag.type == flv::kFlvTagVideo) {
        if (hub_) {
            (void)hub_->on_video_tag(stream_key, hub_gen, tag.timestamp, data, size);
        }
        if (hls_) {
            (void)hls_->on_video_tag(stream_key, hub_gen, tag.timestamp, data, size);
        }
    } else if (tag.type == flv::kFlvTagAudio) {
        if (hub_) {
            (void)hub_->on_audio_tag(stream_key, hub_gen, tag.timestamp, data, size);
        }
        if (hls_) {
            (void)hls_->on_audio_tag(stream_key, hub_gen, tag.timestamp, data, size);
        }
    } else if (tag.type == flv::kFlvTagScript) {
        if (hub_) {
            (void)hub_->on_metadata_tag(stream_key, hub_gen, tag.timestamp, data, size);
        }
    }
}

void EdgeRelayManager::on_upstream_closed(const std::string& stream_key, std::uint64_t generation,
                                          bool graceful_eof, int http_status, RelayTimePoint now) {
    (void)graceful_eof;
    PendingStop pending_stop;
    bool need_stop = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        auto it = streams_.find(stream_key);
        if (it == streams_.end() || it->second.relay_generation != generation) {
            // Stale generation callback: strictly ignore.
            return;
        }
        auto& entry = it->second;
        const RelayState prev_state = entry.state;
        if (prev_state == RelayState::kIdle) {
            // Connection is already torn down: duplicate late close events must be idempotent
            // (never slide deny_until or re-stop the stream).
            return;
        }
        if (entry.has_slot) {
            --active_pulls_;
            entry.has_slot = false;
        }
        pending_stop.stream_key = stream_key;
        pending_stop.relay_generation = generation;
        pending_stop.reason = "upstream_closed";
        pending_stop.handle = std::move(entry.handle);

        if (http_status == 401 || http_status == 403) {
            // Origin explicitly denied relay credentials: stop retrying for a fixed cooldown
            // window. Rejected requests during cooldown do not extend deny_until.
            entry.state = RelayState::kIdle;
            entry.retry_attempt = 0;
            entry.next_retry_at = RelayTimePoint{};
            entry.hls_lease_until = RelayTimePoint{};
            entry.grace_deadline = RelayTimePoint{};
            entry.deny_until = now + config_.deny_cooldown;
            if (entry.hub_active) {
                entry.hub_active = false;
                pending_stop.stop_hub_generation = entry.hub_generation;
            }
            pending_stop.reason = "upstream_denied";
            need_stop = true;
        } else {
            const bool demand = has_demand_locked(entry, now);
            if (prev_state == RelayState::kLive || prev_state == RelayState::kGrace) {
                if (entry.hub_active) {
                    entry.hub_active = false;
                    pending_stop.stop_hub_generation = entry.hub_generation;
                }
                need_stop = true;
                if (demand && prev_state == RelayState::kLive) {
                    entry.state = RelayState::kBackoff;
                    const auto delay = compute_backoff_locked(entry.retry_attempt);
                    entry.retry_attempt += 1;
                    entry.next_retry_at = now + delay;
                } else {
                    entry.state = RelayState::kIdle;
                    entry.grace_deadline = RelayTimePoint{};
                    entry.retry_attempt = 0;
                }
            } else if (prev_state == RelayState::kConnecting) {
                if (demand) {
                    // Keep hub_active so waiting viewers in StreamHub stay queued up to wait_timeout.
                    entry.state = RelayState::kBackoff;
                    const auto delay = compute_backoff_locked(entry.retry_attempt);
                    entry.retry_attempt += 1;
                    entry.next_retry_at = now + delay;
                    need_stop = (pending_stop.handle != nullptr);
                } else {
                    entry.state = RelayState::kIdle;
                    entry.retry_attempt = 0;
                    if (entry.hub_active) {
                        entry.hub_active = false;
                        pending_stop.stop_hub_generation = entry.hub_generation;
                    }
                    need_stop = true;
                }
            }
        }
    }

    if (need_stop) {
        execute_stop(pending_stop);
    }
}

void EdgeRelayManager::tick(RelayTimePoint now) {
    std::vector<PendingStart> starts;
    std::vector<PendingStop> stops;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        for (auto& kv : streams_) {
            const std::string& key = kv.first;
            auto& entry = kv.second;
            const bool demand = has_demand_locked(entry, now);

            if (entry.state == RelayState::kLive && !demand) {
                entry.state = RelayState::kGrace;
                entry.grace_deadline = now + config_.grace_period;
                continue;
            }

            if (entry.state == RelayState::kGrace) {
                if (demand) {
                    entry.state = RelayState::kLive;
                    entry.grace_deadline = RelayTimePoint{};
                } else if (now >= entry.grace_deadline) {
                    entry.state = RelayState::kIdle;
                    entry.grace_deadline = RelayTimePoint{};
                    entry.retry_attempt = 0;
                    if (entry.has_slot) {
                        --active_pulls_;
                        entry.has_slot = false;
                    }
                    PendingStop stop;
                    stop.stream_key = key;
                    stop.relay_generation = entry.relay_generation;
                    stop.reason = "grace_expired";
                    stop.handle = std::move(entry.handle);
                    if (entry.hub_active) {
                        entry.hub_active = false;
                        stop.stop_hub_generation = entry.hub_generation;
                    }
                    stops.push_back(std::move(stop));
                }
                continue;
            }

            if (entry.state == RelayState::kConnecting && !demand) {
                entry.state = RelayState::kIdle;
                entry.retry_attempt = 0;
                if (entry.has_slot) {
                    --active_pulls_;
                    entry.has_slot = false;
                }
                PendingStop stop;
                stop.stream_key = key;
                stop.relay_generation = entry.relay_generation;
                stop.reason = "no_demand";
                stop.handle = std::move(entry.handle);
                if (entry.hub_active) {
                    entry.hub_active = false;
                    stop.stop_hub_generation = entry.hub_generation;
                }
                stops.push_back(std::move(stop));
                continue;
            }

            if (entry.state == RelayState::kBackoff) {
                if (!demand) {
                    entry.state = RelayState::kIdle;
                    entry.next_retry_at = RelayTimePoint{};
                    entry.retry_attempt = 0;
                    if (entry.hub_active) {
                        entry.hub_active = false;
                        PendingStop stop;
                        stop.stream_key = key;
                        stop.stop_hub_generation = entry.hub_generation;
                        stops.push_back(std::move(stop));
                    }
                } else if (now >= entry.next_retry_at &&
                           active_pulls_ < config_.max_concurrent_pulls) {
                    ++active_pulls_;
                    entry.has_slot = true;
                    entry.state = RelayState::kConnecting;
                    entry.relay_generation = ++next_relay_gen_;
                    entry.next_retry_at = RelayTimePoint{};
                    entry.pull_starts += 1;
                    PendingStart start;
                    start.stream_key = key;
                    start.relay_generation = entry.relay_generation;
                    if (!entry.hub_active) {
                        entry.hub_generation = ++next_hub_gen_;
                        entry.hub_active = true;
                        start.start_hub_generation = entry.hub_generation;
                    }
                    starts.push_back(std::move(start));
                }
            }
        }
    }

    for (const auto& stop : stops) {
        execute_stop(stop);
    }
    for (const auto& start : starts) {
        launch_pull(start);
    }
}

void EdgeRelayManager::shutdown() {
    std::vector<PendingStop> stops;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        shutdown_ = true;
        for (auto& kv : streams_) {
            auto& entry = kv.second;
            entry.state = RelayState::kIdle;
            if (entry.has_slot) {
                --active_pulls_;
                entry.has_slot = false;
            }
            PendingStop stop;
            stop.stream_key = kv.first;
            stop.relay_generation = entry.relay_generation;
            stop.reason = "shutdown";
            stop.handle = std::move(entry.handle);
            if (entry.hub_active) {
                entry.hub_active = false;
                stop.stop_hub_generation = entry.hub_generation;
            }
            if (stop.handle || stop.stop_hub_generation != 0) {
                stops.push_back(std::move(stop));
            }
        }
        streams_.clear();
    }

    for (const auto& stop : stops) {
        execute_stop(stop);
    }
    if (transport_) {
        transport_->shutdown();
    }
}

RelayState EdgeRelayManager::stream_state(const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    return it == streams_.end() ? RelayState::kIdle : it->second.state;
}

std::uint64_t EdgeRelayManager::stream_generation(const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    return it == streams_.end() ? 0 : it->second.relay_generation;
}

std::size_t EdgeRelayManager::active_pull_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_pulls_;
}

std::uint64_t EdgeRelayManager::total_pull_starts(const std::string& stream_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = streams_.find(stream_key);
    return it == streams_.end() ? 0 : it->second.pull_starts;
}

bool EdgeRelayManager::is_stream_pulling(const std::string& stream_key) const {
    const RelayState st = stream_state(stream_key);
    return st != RelayState::kIdle;
}

}  // namespace streamrelay::cluster
