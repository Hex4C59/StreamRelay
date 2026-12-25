#include "cluster/edge_relay.hpp"
#include "cluster/http_flv_upstream.hpp"
#include "media/stream_hub.hpp"
#include "protocol/flv/demuxer.hpp"
#include "protocol/flv/muxer.hpp"
#include "protocol/hls/hls_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <netinet/in.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace streamrelay::cluster {
namespace {

std::vector<std::uint8_t> make_avc_seq_header() {
    // Minimal valid AVC sequence header (SPS + PPS, nalu_length_size = 4).
    const std::vector<std::uint8_t> sps = {0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0x88};
    const std::vector<std::uint8_t> pps = {0x68, 0xCE, 0x38, 0x80};
    std::vector<std::uint8_t> out = {
        0x17, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x42, 0xC0, 0x1E, 0xFF,
        0xE1, 0x00, static_cast<std::uint8_t>(sps.size()),
    };
    out.insert(out.end(), sps.begin(), sps.end());
    out.push_back(0x01);
    out.push_back(0x00);
    out.push_back(static_cast<std::uint8_t>(pps.size()));
    out.insert(out.end(), pps.begin(), pps.end());
    return out;
}

std::vector<std::uint8_t> make_avc_idr(std::uint8_t marker = 0xAA) {
    const std::vector<std::uint8_t> nalu = {0x65, 0x88, 0x84, marker, 0x22, 0x33};
    std::vector<std::uint8_t> out = {
        0x17, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, static_cast<std::uint8_t>(nalu.size()),
    };
    out.insert(out.end(), nalu.begin(), nalu.end());
    return out;
}

std::vector<std::uint8_t> make_aac_seq_header() {
    // AAC-LC, 48kHz (idx=3), 2ch => 0x11 0x90
    return {0xAF, 0x00, 0x11, 0x90};
}

std::string build_flv_tag_bytes(std::uint8_t type, std::uint32_t ts32,
                                const std::vector<std::uint8_t>& payload) {
    const std::uint32_t sz = static_cast<std::uint32_t>(payload.size());
    std::string out;
    out.reserve(11 + sz + 4);
    out.push_back(static_cast<char>(type));
    out.push_back(static_cast<char>((sz >> 16) & 0xFF));
    out.push_back(static_cast<char>((sz >> 8) & 0xFF));
    out.push_back(static_cast<char>(sz & 0xFF));
    out.push_back(static_cast<char>((ts32 >> 16) & 0xFF));
    out.push_back(static_cast<char>((ts32 >> 8) & 0xFF));
    out.push_back(static_cast<char>(ts32 & 0xFF));
    out.push_back(static_cast<char>((ts32 >> 24) & 0xFF));
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.append(reinterpret_cast<const char*>(payload.data()), payload.size());
    const std::uint32_t prev = sz + 11;
    out.push_back(static_cast<char>((prev >> 24) & 0xFF));
    out.push_back(static_cast<char>((prev >> 16) & 0xFF));
    out.push_back(static_cast<char>((prev >> 8) & 0xFF));
    out.push_back(static_cast<char>(prev & 0xFF));
    return out;
}

class FakeHandle final : public UpstreamHandle {
public:
    void cancel() override { cancelled.store(true, std::memory_order_release); }
    std::atomic<bool> cancelled{false};
};

class FakeUpstreamTransport final : public UpstreamTransport {
public:
    struct PullRecord {
        std::string stream_key;
        std::uint64_t generation = 0;
        UpstreamCallbacks callbacks;
        std::shared_ptr<FakeHandle> handle;
    };

    std::shared_ptr<UpstreamHandle> start_pull(const std::string& stream_key,
                                               std::uint64_t generation,
                                               UpstreamCallbacks callbacks) override {
        auto h = std::make_shared<FakeHandle>();
        std::lock_guard<std::mutex> lock(mu_);
        records_.push_back(PullRecord{stream_key, generation, std::move(callbacks), h});
        return h;
    }

    std::size_t pull_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return records_.size();
    }

    PullRecord record_at(std::size_t idx) const {
        std::lock_guard<std::mutex> lock(mu_);
        return records_.at(idx);
    }

private:
    mutable std::mutex mu_;
    std::vector<PullRecord> records_;
};

TEST(EdgeRelayTest, AC01_HttpFlvDemuxerByteByByteAndMerged) {
    std::string wire = flv::build_http_flv_response_headers();
    std::string flv_hdr;
    flv::encode_flv_header(flv_hdr);
    flv::encode_http_chunk(flv_hdr, wire);

    const std::vector<std::uint8_t> vpayload = {0x17, 0x01, 0x00, 0x00, 0x00, 0xDE, 0xAD};
    const std::vector<std::uint8_t> apayload = {0xAF, 0x01, 0x11, 0x22, 0x33};
    const std::vector<std::uint8_t> spayload = {0x02, 0x00, 0x0A, 'o', 'n', 'M', 'e', 't', 'a', 'D', 'a', 't', 'a'};

    flv::encode_http_chunk(build_flv_tag_bytes(flv::kFlvTagScript, 0, spayload), wire);
    flv::encode_http_chunk(build_flv_tag_bytes(flv::kFlvTagVideo, 0x01020304u, vpayload), wire);
    flv::encode_http_chunk(build_flv_tag_bytes(flv::kFlvTagAudio, 0x01020320u, apayload), wire);
    wire.append(flv::http_chunk_terminator());

    // 1) Byte-by-byte feeding
    {
        flv::HttpFlvClientDemuxer demuxer;
        std::vector<flv::FlvTag> tags;
        flv::FlvDemuxStatus last = flv::FlvDemuxStatus::kOk;
        for (char c : wire) {
            last = demuxer.feed(std::string_view(&c, 1),
                                [&](const flv::FlvTag& t) { tags.push_back(t); });
        }
        EXPECT_EQ(last, flv::FlvDemuxStatus::kEof);
        EXPECT_EQ(demuxer.http_status(), 200);
        ASSERT_EQ(tags.size(), 3u);
        EXPECT_EQ(tags[0].type, flv::kFlvTagScript);
        EXPECT_EQ(tags[0].timestamp, 0u);
        EXPECT_EQ(tags[0].payload, spayload);
        EXPECT_EQ(tags[1].type, flv::kFlvTagVideo);
        EXPECT_EQ(tags[1].timestamp, 0x01020304u);
        EXPECT_EQ(tags[1].payload, vpayload);
        EXPECT_EQ(tags[2].type, flv::kFlvTagAudio);
        EXPECT_EQ(tags[2].timestamp, 0x01020320u);
        EXPECT_EQ(tags[2].payload, apayload);
    }

    // 2) Merged single-buffer feeding
    {
        flv::HttpFlvClientDemuxer demuxer;
        std::vector<flv::FlvTag> tags;
        const auto st = demuxer.feed(wire, [&](const flv::FlvTag& t) { tags.push_back(t); });
        EXPECT_EQ(st, flv::FlvDemuxStatus::kEof);
        ASSERT_EQ(tags.size(), 3u);
        EXPECT_EQ(tags[1].timestamp, 0x01020304u);
        EXPECT_EQ(tags[2].payload, apayload);
    }
}

TEST(EdgeRelayTest, AC02_HttpFlvDemuxerRejectsErrorsAndMalformed) {
    // Non-200 HTTP status
    {
        flv::HttpFlvClientDemuxer d;
        const auto st = d.feed("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", {});
        EXPECT_EQ(st, flv::FlvDemuxStatus::kHttpError);
        EXPECT_EQ(d.http_status(), 404);
    }
    {
        flv::HttpFlvClientDemuxer d;
        const auto st = d.feed("HTTP/1.1 504 Gateway Timeout\r\nContent-Length: 0\r\n\r\n", {});
        EXPECT_EQ(st, flv::FlvDemuxStatus::kHttpError);
        EXPECT_EQ(d.http_status(), 504);
    }
    // Bad FLV signature
    {
        flv::HttpFlvClientDemuxer d;
        std::string bad = flv::build_http_flv_response_headers();
        flv::encode_http_chunk(std::string_view("BAD\x01\x05\x00\x00\x00\x09\x00\x00\x00\x00", 13),
                               bad);
        EXPECT_EQ(d.feed(bad, {}), flv::FlvDemuxStatus::kFormatError);
    }
    // Malformed chunk length
    {
        flv::HttpFlvClientDemuxer d;
        std::string bad = flv::build_http_flv_response_headers();
        bad.append("ZZZZ\r\nabcd\r\n");
        EXPECT_EQ(d.feed(bad, {}), flv::FlvDemuxStatus::kFormatError);
    }
    // Oversize FLV tag (> 2 MiB)
    {
        flv::HttpFlvClientDemuxer d;
        std::string bad = flv::build_http_flv_response_headers();
        std::string flv_hdr;
        flv::encode_flv_header(flv_hdr);
        flv::encode_http_chunk(flv_hdr, bad);
        // Tag header claiming 0x300000 (3 MiB) payload
        const std::string tag_hdr = {
            static_cast<char>(flv::kFlvTagVideo),
            0x30, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00
        };
        flv::encode_http_chunk(tag_hdr, bad);
        EXPECT_EQ(d.feed(bad, {}), flv::FlvDemuxStatus::kFormatError);
    }
}

TEST(EdgeRelayTest, AC03_ConcurrentFirstSubscribersCoalesceSinglePull) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport);

    const std::string key = "__defaultVhost__/live/coalesce";
    constexpr int kViewers = 8;
    std::atomic<int> ready_count{0};
    std::atomic<int> idr_count{0};
    std::vector<std::uint64_t> sub_ids(kViewers, 0);

    std::vector<std::thread> threads;
    for (int i = 0; i < kViewers; ++i) {
        threads.emplace_back([&, i]() {
            ASSERT_EQ(relay->acquire_flv(key), AcquireStatus::kOk);
            const auto res = hub->subscribe_async(
                key,
                [&](std::uint64_t) { ready_count.fetch_add(1); },
                [&](const media::MediaPacket& pkt) {
                    if (pkt.kind == media::PacketKind::kMediaFrame && pkt.is_idr) {
                        idr_count.fetch_add(1);
                    }
                },
                {}, {}, std::chrono::milliseconds(2000));
            ASSERT_NE(res.status, media::AsyncSubscribeStatus::kNotFound);
            sub_ids[static_cast<std::size_t>(i)] = res.subscriber_id;
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    EXPECT_EQ(transport->pull_count(), 1u);
    EXPECT_EQ(relay->total_pull_starts(key), 1u);
    EXPECT_EQ(relay->active_pull_count(), 1u);
    EXPECT_EQ(relay->stream_state(key), RelayState::kConnecting);

    const auto rec = transport->record_at(0);
    rec.callbacks.on_connected(rec.generation);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);

    rec.callbacks.on_tag(rec.generation, flv::FlvTag{flv::kFlvTagVideo, 0, make_avc_seq_header()});
    rec.callbacks.on_tag(rec.generation, flv::FlvTag{flv::kFlvTagAudio, 0, make_aac_seq_header()});
    rec.callbacks.on_tag(rec.generation, flv::FlvTag{flv::kFlvTagVideo, 33, make_avc_idr()});

    EXPECT_EQ(ready_count.load(), kViewers);
    EXPECT_EQ(idr_count.load(), kViewers);

    for (std::uint64_t id : sub_ids) {
        hub->unsubscribe(key, id);
        relay->release_flv(key);
    }
    relay->shutdown();
}

TEST(EdgeRelayTest, AC04_FailureExponentialBackoffJitterAndDemandCancel) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    EdgeRelayConfig cfg;
    cfg.base_backoff = std::chrono::milliseconds(200);
    cfg.max_backoff = std::chrono::milliseconds(1000);
    cfg.jitter_max = std::chrono::milliseconds(50);
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);

    const std::string key = "__defaultVhost__/live/backoff";
    const RelayTimePoint t0 = RelayClock::now();

    ASSERT_EQ(relay->acquire_flv(key, t0), AcquireStatus::kOk);
    ASSERT_EQ(transport->pull_count(), 1u);
    const std::uint64_t gen1 = relay->stream_generation(key);

    // Fail attempt 1 -> enters Backoff (delay in [200, 250] ms).
    relay->on_upstream_closed(key, gen1, false, 503, t0);
    EXPECT_EQ(relay->stream_state(key), RelayState::kBackoff);
    EXPECT_EQ(relay->active_pull_count(), 0u);

    // Second viewer joins during Backoff: must NOT trigger duplicate pull.
    ASSERT_EQ(relay->acquire_flv(key, t0 + std::chrono::milliseconds(50)), AcquireStatus::kOk);
    EXPECT_EQ(transport->pull_count(), 1u);

    // Before 200 ms: still in Backoff.
    relay->tick(t0 + std::chrono::milliseconds(150));
    EXPECT_EQ(transport->pull_count(), 1u);

    // After 260 ms: exactly 1 retry fires.
    relay->tick(t0 + std::chrono::milliseconds(260));
    ASSERT_EQ(transport->pull_count(), 2u);
    EXPECT_EQ(relay->stream_state(key), RelayState::kConnecting);
    const std::uint64_t gen2 = relay->stream_generation(key);
    EXPECT_GT(gen2, gen1);

    // Fail attempt 2 -> next backoff in [400, 450] ms.
    const RelayTimePoint t1 = t0 + std::chrono::milliseconds(260);
    relay->on_upstream_closed(key, gen2, false, 503, t1);
    EXPECT_EQ(relay->stream_state(key), RelayState::kBackoff);

    // Before 400 ms after t1: no retry yet.
    relay->tick(t1 + std::chrono::milliseconds(350));
    EXPECT_EQ(transport->pull_count(), 2u);

    // Release both viewers while in Backoff -> immediately returns to Idle, cancels retry.
    relay->release_flv(key, t1 + std::chrono::milliseconds(360));
    EXPECT_EQ(relay->stream_state(key), RelayState::kBackoff);
    relay->release_flv(key, t1 + std::chrono::milliseconds(365));
    EXPECT_EQ(relay->stream_state(key), RelayState::kIdle);
    EXPECT_EQ(relay->active_pull_count(), 0u);

    // Advancing far past backoff must NOT start any retry.
    relay->tick(t1 + std::chrono::milliseconds(5000));
    EXPECT_EQ(transport->pull_count(), 2u);
    relay->shutdown();
}

TEST(EdgeRelayTest, AC05_NodeWideMaxConcurrentPullLimit) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    EdgeRelayConfig cfg;
    cfg.max_concurrent_pulls = 2;
    cfg.grace_period = std::chrono::milliseconds(100);
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);

    const RelayTimePoint t0 = RelayClock::now();
    EXPECT_EQ(relay->acquire_flv("__defaultVhost__/live/s1", t0), AcquireStatus::kOk);
    EXPECT_EQ(relay->acquire_flv("__defaultVhost__/live/s2", t0), AcquireStatus::kOk);
    EXPECT_EQ(relay->active_pull_count(), 2u);

    // Third distinct stream rejected cleanly without leaking slot.
    EXPECT_EQ(relay->acquire_flv("__defaultVhost__/live/s3", t0), AcquireStatus::kConcurrencyLimited);
    EXPECT_EQ(relay->active_pull_count(), 2u);
    EXPECT_EQ(transport->pull_count(), 2u);

    // Releasing s1 while Connecting immediately frees slot.
    relay->release_flv("__defaultVhost__/live/s1", t0 + std::chrono::milliseconds(10));
    EXPECT_EQ(relay->active_pull_count(), 1u);
    EXPECT_EQ(relay->acquire_flv("__defaultVhost__/live/s3", t0 + std::chrono::milliseconds(20)),
              AcquireStatus::kOk);
    EXPECT_EQ(relay->active_pull_count(), 2u);
    EXPECT_EQ(transport->pull_count(), 3u);
    relay->shutdown();
}

TEST(EdgeRelayTest, AC06_GracePeriodReentryReusesUpstreamAndExpiryReleases) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    EdgeRelayConfig cfg;
    cfg.grace_period = std::chrono::milliseconds(500);
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);

    const std::string key = "__defaultVhost__/live/grace";
    const RelayTimePoint t0 = RelayClock::now();

    ASSERT_EQ(relay->acquire_flv(key, t0), AcquireStatus::kOk);
    const auto rec = transport->record_at(0);
    rec.callbacks.on_connected(rec.generation);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);

    // Last viewer leaves -> enters Grace.
    relay->release_flv(key, t0 + std::chrono::milliseconds(100));
    EXPECT_EQ(relay->stream_state(key), RelayState::kGrace);
    EXPECT_FALSE(rec.handle->cancelled.load());

    // New viewer re-enters before 500 ms grace expires -> returns to Live reusing SAME generation.
    relay->tick(t0 + std::chrono::milliseconds(300));
    EXPECT_EQ(relay->stream_state(key), RelayState::kGrace);
    ASSERT_EQ(relay->acquire_flv(key, t0 + std::chrono::milliseconds(350)), AcquireStatus::kOk);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);
    EXPECT_EQ(relay->stream_generation(key), rec.generation);
    EXPECT_EQ(transport->pull_count(), 1u);

    // Leave again and let grace expire.
    relay->release_flv(key, t0 + std::chrono::milliseconds(400));
    EXPECT_EQ(relay->stream_state(key), RelayState::kGrace);
    relay->tick(t0 + std::chrono::milliseconds(900));
    EXPECT_EQ(relay->stream_state(key), RelayState::kIdle);
    EXPECT_EQ(relay->active_pull_count(), 0u);
    EXPECT_TRUE(rec.handle->cancelled.load());
    EXPECT_FALSE(hub->is_stream_active(key));
    relay->shutdown();
}

TEST(EdgeRelayTest, AC07_HlsLeaseRenewalSurvivesPollingGapsAndExpires) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    EdgeRelayConfig cfg;
    cfg.hls_lease = std::chrono::milliseconds(1000);
    cfg.grace_period = std::chrono::milliseconds(400);
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);

    const std::string key = "__defaultVhost__/live/hls_only";
    RelayTimePoint now = RelayClock::now();

    ASSERT_EQ(relay->touch_hls(key, now), AcquireStatus::kOk);
    const auto rec = transport->record_at(0);
    rec.callbacks.on_connected(rec.generation);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);

    // Poll every 600 ms (< 1000 ms lease) across 3 seconds: must stay Live with 1 pull.
    for (int i = 0; i < 5; ++i) {
        now += std::chrono::milliseconds(600);
        relay->tick(now);
        EXPECT_EQ(relay->stream_state(key), RelayState::kLive);
        ASSERT_EQ(relay->touch_hls(key, now), AcquireStatus::kOk);
    }
    EXPECT_EQ(transport->pull_count(), 1u);

    // Stop polling: after 1000 ms lease -> Grace; after another 400 ms -> Idle.
    now += std::chrono::milliseconds(1050);
    relay->tick(now);
    EXPECT_EQ(relay->stream_state(key), RelayState::kGrace);
    EXPECT_FALSE(rec.handle->cancelled.load());

    now += std::chrono::milliseconds(450);
    relay->tick(now);
    EXPECT_EQ(relay->stream_state(key), RelayState::kIdle);
    EXPECT_EQ(relay->active_pull_count(), 0u);
    EXPECT_TRUE(rec.handle->cancelled.load());
    relay->shutdown();
}

TEST(EdgeRelayTest, AC08_StaleGenerationCallbacksNeverPolluteRebuiltStream) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<hls::HlsManager>();
    auto transport = std::make_shared<FakeUpstreamTransport>();
    EdgeRelayConfig cfg;
    cfg.base_backoff = std::chrono::milliseconds(100);
    cfg.jitter_max = std::chrono::milliseconds(0);
    auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);

    const std::string key = "__defaultVhost__/live/stale";
    const RelayTimePoint t0 = RelayClock::now();

    ASSERT_EQ(relay->acquire_flv(key, t0), AcquireStatus::kOk);
    const auto rec1 = transport->record_at(0);
    rec1.callbacks.on_connected(rec1.generation);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);

    // Upstream G1 drops -> enters Backoff, then rebuilds as G2.
    relay->on_upstream_closed(key, rec1.generation, false, 0, t0 + std::chrono::milliseconds(10));
    EXPECT_EQ(relay->stream_state(key), RelayState::kBackoff);
    relay->tick(t0 + std::chrono::milliseconds(120));
    ASSERT_EQ(transport->pull_count(), 2u);
    const auto rec2 = transport->record_at(1);
    EXPECT_GT(rec2.generation, rec1.generation);
    rec2.callbacks.on_connected(rec2.generation);
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);

    // Subscribe to G2 and inject G2 config + IDR.
    rec2.callbacks.on_tag(rec2.generation, flv::FlvTag{flv::kFlvTagVideo, 0, make_avc_seq_header()});
    rec2.callbacks.on_tag(rec2.generation, flv::FlvTag{flv::kFlvTagVideo, 33, make_avc_idr(0x22)});

    std::atomic<int> received_marker_11{0};
    std::atomic<int> received_marker_22{0};
    std::atomic<bool> stream_ended{false};
    const auto sub = hub->subscribe(
        key,
        [&](const media::MediaPacket& pkt) {
            if (pkt.kind == media::PacketKind::kMediaFrame && pkt.payload &&
                pkt.payload->size() >= 13) {
                if ((*pkt.payload)[12] == 0x11) {
                    received_marker_11.fetch_add(1);
                } else if ((*pkt.payload)[12] == 0x22) {
                    received_marker_22.fetch_add(1);
                }
            }
        },
        [&](std::uint64_t) { stream_ended.store(true); },
        std::chrono::milliseconds(1000));
    ASSERT_EQ(sub.status, media::SubscribeStatus::kSubscribed);

    // Inject late stale G1 callbacks (connected, tag with marker 0x11, closed)!
    relay->on_upstream_connected(key, rec1.generation);
    relay->on_upstream_tag(key, rec1.generation, flv::FlvTag{flv::kFlvTagVideo, 66, make_avc_idr(0x11)});
    relay->on_upstream_closed(key, rec1.generation, false, 500, t0 + std::chrono::milliseconds(200));

    // G2 must remain completely intact!
    EXPECT_EQ(relay->stream_state(key), RelayState::kLive);
    EXPECT_EQ(relay->stream_generation(key), rec2.generation);
    EXPECT_EQ(relay->active_pull_count(), 1u);
    EXPECT_FALSE(stream_ended.load());
    EXPECT_EQ(received_marker_11.load(), 0);
    EXPECT_GE(received_marker_22.load(), 1);

    hub->unsubscribe(key, sub.subscriber_id);
    relay->release_flv(key, t0 + std::chrono::milliseconds(250));
    relay->shutdown();
}

TEST(EdgeRelayTest, AC14_UpstreamRequestHostAndRelayTokenWireFormat) {
    // Find a non-loopback local IPv4 (if present) to prove origin IP does not leak into Host for default vhost.
    std::string non_loopback;
    ::ifaddrs* ifa_head = nullptr;
    if (::getifaddrs(&ifa_head) == 0) {
        for (auto* ifa = ifa_head; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<sockaddr_in*>(ifa->ifa_addr);
            if (ntohl(sin->sin_addr.s_addr) >> 24 == 127) continue;
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) {
                non_loopback = buf;
                break;
            }
        }
        ::freeifaddrs(ifa_head);
    }

    struct ExpectedCase {
        std::string key;
        std::string origin_host;
        std::string token;
        std::string want_host;
        bool want_token_hdr;
    };
    std::vector<ExpectedCase> cases = {
        {"__defaultVhost__/live/demo", "127.0.0.1", "tok-secret-123", "127.0.0.1", true},
        {"__defaultVhost__/live/demo", "127.0.0.1", "", "127.0.0.1", false},
        {"live.example.com/live/demo", "127.0.0.1", "tok-secret-123", "live.example.com", true},
    };
    if (!non_loopback.empty()) {
        cases.push_back({"__defaultVhost__/live/demo", non_loopback, "tok-secret-123", "127.0.0.1", true});
    }

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.origin_host + " -> " + tc.key);
        int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GE(lfd, 0);
        int one = 1;
        (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = 0;
        ASSERT_EQ(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        ASSERT_EQ(::listen(lfd, 4), 0);
        socklen_t len = sizeof(addr);
        (void)getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len);
        const std::uint16_t port = ntohs(addr.sin_port);

        const std::string resp403 =
            "HTTP/1.1 403 Forbidden\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno";
        std::promise<std::string> req_promise;
        auto req_future = req_promise.get_future();
        std::thread th([lfd, resp403, p = std::move(req_promise)]() mutable {
            pollfd pfd{lfd, POLLIN, 0};
            std::string req;
            if (::poll(&pfd, 1, 3000) > 0) {
                int cfd = ::accept(lfd, nullptr, nullptr);
                if (cfd >= 0) {
                    timeval tv{2, 0};
                    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                    char buf[4096];
                    while (req.find("\r\n\r\n") == std::string::npos) {
                        ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                        if (n <= 0) break;
                        req.append(buf, static_cast<std::size_t>(n));
                    }
                    (void)::send(cfd, resp403.data(), resp403.size(), MSG_NOSIGNAL);
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                    ::close(cfd);
                }
            }
            p.set_value(req);
            ::close(lfd);
        });

        OriginEndpoint origin{tc.origin_host, port};
        TcpHttpFlvUpstream upstream(origin, tc.token);
        UpstreamCallbacks cbs;
        auto shared_promise = std::make_shared<std::promise<std::pair<bool, int>>>();
        auto shared_future = shared_promise->get_future();
        cbs.on_closed = [shared_promise](std::uint64_t, bool eof, int status) {
            try { shared_promise->set_value({eof, status}); } catch (...) {}
        };
        auto handle = upstream.start_pull(tc.key, 77, std::move(cbs));
        const bool closed_ok = handle != nullptr &&
            shared_future.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        bool eof = false;
        int status = -1;
        if (closed_ok) { std::tie(eof, status) = shared_future.get(); }
        if (handle) handle->cancel();
        upstream.shutdown();
        th.join();

        ASSERT_NE(handle, nullptr);
        ASSERT_TRUE(closed_ok);
        EXPECT_FALSE(eof);
        EXPECT_EQ(status, 403);
        const bool req_ok = req_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
        const std::string req = req_ok ? req_future.get() : std::string{};
        ASSERT_TRUE(req_ok);

        const std::string expected_host = tc.want_host + ":" + std::to_string(port);
        EXPECT_NE(req.find("GET /live/demo.flv HTTP/1.1\r\n"), std::string::npos) << req;
        EXPECT_NE(req.find("Host: " + expected_host + "\r\n"), std::string::npos) << req;
        if (tc.want_token_hdr) {
            const std::string hdr = "X-Relay-Token: " + tc.token + "\r\n";
            EXPECT_NE(req.find(hdr), std::string::npos) << req;
            const auto first = req.find("X-Relay-Token:");
            EXPECT_EQ(req.find("X-Relay-Token:", first + 1), std::string::npos);
        } else {
            EXPECT_EQ(req.find("X-Relay-Token"), std::string::npos);
        }
        EXPECT_EQ(req.find("?token="), std::string::npos);
    }
}

TEST(EdgeRelayTest, AC15AC16UpstreamDeniedCooldownAndNonAuthBackoff) {
    // Placeholder value 3 for upcoming AcquireStatus::kUpstreamDenied.
    const AcquireStatus kDeniedExpected = static_cast<AcquireStatus>(3);
    for (int status_code : {401, 403}) {
        SCOPED_TRACE(status_code);
        auto hub = std::make_shared<media::StreamHub>();
        auto hls = std::make_shared<hls::HlsManager>();
        auto transport = std::make_shared<FakeUpstreamTransport>();
        EdgeRelayConfig cfg;
        cfg.base_backoff = std::chrono::milliseconds(100);
        cfg.jitter_max = std::chrono::milliseconds(0);
        auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);
        const std::string key = "__defaultVhost__/live/denied";
        const auto t0 = RelayClock::now();

        ASSERT_EQ(relay->acquire_flv(key, t0), AcquireStatus::kOk);
        ASSERT_EQ(transport->pull_count(), 1U);
        const auto gen = relay->stream_generation(key);

        // Upstream denies with 401/403 at t0+10ms.
        relay->on_upstream_closed(key, gen, false, status_code, t0 + std::chrono::milliseconds(10));
        EXPECT_EQ(relay->stream_state(key), RelayState::kIdle);
        EXPECT_EQ(relay->active_pull_count(), 0U);

        // Within cooldown: new FLV and HLS demands get kUpstreamDenied and never start a pull,
        // and must NOT extend the cooldown deadline.
        for (int i = 0; i < 20; ++i) {
            const auto t = t0 + std::chrono::milliseconds(50 + i * 100);  // up to t0+1950ms
            EXPECT_EQ(relay->acquire_flv(key, t), kDeniedExpected);
            EXPECT_EQ(relay->touch_hls(key, t), kDeniedExpected);
            relay->tick(t);
        }
        // Duplicate late on_closed for same generation while already Idle must be ignored (no deny_until slide).
        relay->on_upstream_closed(key, gen, false, status_code, t0 + std::chrono::milliseconds(2800));
        relay->tick(t0 + std::chrono::milliseconds(2950));
        EXPECT_EQ(transport->pull_count(), 1U) << "cooldown must not trigger retry or extend itself";

        // After original cooldown expires (t0 + 10 + 3000 = t0+3010), a new demand retries exactly once.
        EXPECT_EQ(relay->acquire_flv(key, t0 + std::chrono::milliseconds(3011)), AcquireStatus::kOk);
        EXPECT_EQ(transport->pull_count(), 2U);
        relay->shutdown();
    }

    // Non-auth failures (404, 504, network error 0) still enter exponential backoff.
    for (int status_code : {404, 504, 0}) {
        SCOPED_TRACE(status_code);
        auto hub = std::make_shared<media::StreamHub>();
        auto hls = std::make_shared<hls::HlsManager>();
        auto transport = std::make_shared<FakeUpstreamTransport>();
        EdgeRelayConfig cfg;
        cfg.base_backoff = std::chrono::milliseconds(200);
        cfg.jitter_max = std::chrono::milliseconds(0);
        auto relay = std::make_shared<EdgeRelayManager>(hub, hls, transport, cfg);
        const std::string key = "__defaultVhost__/live/backoff_after_err";
        const auto t0 = RelayClock::now();
        ASSERT_EQ(relay->acquire_flv(key, t0), AcquireStatus::kOk);
        relay->on_upstream_closed(key, relay->stream_generation(key), false, status_code, t0);
        EXPECT_EQ(relay->stream_state(key), RelayState::kBackoff);
        // Coalesced acquire while backoff returns kOk (still trying).
        EXPECT_EQ(relay->acquire_flv(key, t0 + std::chrono::milliseconds(50)), AcquireStatus::kOk);
        relay->tick(t0 + std::chrono::milliseconds(201));
        EXPECT_EQ(transport->pull_count(), 2U);
        relay->shutdown();
    }
}

TEST(EdgeRelayTest, AC09_OriginEndpointParser) {
    OriginEndpoint ep;
    EXPECT_TRUE(parse_origin_endpoint("127.0.0.1:8080", ep));
    EXPECT_EQ(ep.host, "127.0.0.1");
    EXPECT_EQ(ep.port, 8080);

    EXPECT_TRUE(parse_origin_endpoint("origin.local:1935", ep));
    EXPECT_EQ(ep.host, "origin.local");
    EXPECT_EQ(ep.port, 1935);

    EXPECT_FALSE(parse_origin_endpoint("127.0.0.1", ep));
    EXPECT_FALSE(parse_origin_endpoint(":8080", ep));
    EXPECT_FALSE(parse_origin_endpoint("127.0.0.1:0", ep));
    EXPECT_FALSE(parse_origin_endpoint("127.0.0.1:70000", ep));
    EXPECT_FALSE(parse_origin_endpoint("bad/host:8080", ep));
    EXPECT_FALSE(parse_origin_endpoint("127.0.0.1:abc", ep));

    // IPv6 bracket form supported; bare IPv6 without brackets rejected as ambiguous.
    EXPECT_TRUE(parse_origin_endpoint("[::1]:1935", ep));
    EXPECT_EQ(ep.host, "::1");
    EXPECT_EQ(ep.port, 1935);
    EXPECT_TRUE(parse_origin_endpoint("[2001:db8::2]:8080", ep));
    EXPECT_EQ(ep.host, "2001:db8::2");
    EXPECT_EQ(ep.port, 8080);
    EXPECT_FALSE(parse_origin_endpoint("::1:1935", ep));
    EXPECT_FALSE(parse_origin_endpoint("[2001:db8::2]", ep));
    EXPECT_FALSE(parse_origin_endpoint("[2001:db8::2]:0", ep));
}

}  // namespace
}  // namespace streamrelay::cluster
