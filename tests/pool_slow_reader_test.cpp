#include "media/codec.hpp"
#include "media/packet.hpp"
#include "media/payload_pool.hpp"
#include "media/slow_reader.hpp"
#include "media/stream_hub.hpp"
#include "net/send_queue.hpp"
#include "net/server.hpp"
#include "net/worker.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/flv/muxer.hpp"

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace streamrelay {
namespace {

std::vector<std::uint8_t> make_avc_seq_header() {
    // FLV AVC sequence header with 1 SPS and 1 PPS, 4-byte NALU length.
    return {
        0x17, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x64, 0x00, 0x1F, 0xFF,
        0xE1, 0x00, 0x04, 0x67, 0x64, 0x00, 0x1F,
        0x01, 0x00, 0x04, 0x68, 0xEE, 0x3C, 0x80,
    };
}

std::vector<std::uint8_t> make_avc_frame(bool idr, std::size_t body_bytes, std::uint8_t fill) {
    std::vector<std::uint8_t> out;
    out.reserve(9 + body_bytes);
    out.push_back(idr ? 0x17 : 0x27);
    out.push_back(0x01);  // AVC NALU
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);  // CTS = 0
    const std::uint32_t nalu_len = static_cast<std::uint32_t>(1 + body_bytes);
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(nalu_len & 0xFFu));
    out.push_back(idr ? 0x65 : 0x41);
    out.insert(out.end(), body_bytes, fill);
    return out;
}

// Decodes an HTTP chunked body into raw FLV bytes and verifies every chunk boundary.
bool decode_http_chunks(const std::string& wire, std::string& out_body) {
    out_body.clear();
    std::size_t pos = 0;
    while (pos < wire.size()) {
        const std::size_t crlf = wire.find("\r\n", pos);
        if (crlf == std::string::npos) {
            return false;
        }
        const std::string size_hex = wire.substr(pos, crlf - pos);
        std::size_t chunk_len = 0;
        try {
            chunk_len = std::stoull(size_hex, nullptr, 16);
        } catch (...) {
            return false;
        }
        pos = crlf + 2;
        if (chunk_len == 0) {
            return pos + 2 <= wire.size() && wire.substr(pos, 2) == "\r\n";
        }
        if (pos + chunk_len + 2 > wire.size()) {
            return false;
        }
        out_body.append(wire.data() + pos, chunk_len);
        pos += chunk_len;
        if (wire[pos] != '\r' || wire[pos + 1] != '\n') {
            return false;
        }
        pos += 2;
    }
    return true;
}

struct ParsedFlvTag {
    std::uint8_t type = 0;
    std::uint32_t data_size = 0;
    std::uint32_t ts_ms = 0;
    std::string payload;
};

// Parses a sequence of raw FLV tags (starting immediately after FLV header or at tag boundary)
// and verifies PreviousTagSize matches 11 + data_size for every single tag.
bool parse_flv_tags(const std::string& raw, std::vector<ParsedFlvTag>& out_tags) {
    out_tags.clear();
    std::size_t pos = 0;
    while (pos < raw.size()) {
        if (raw.size() - pos < 15) {
            return false;
        }
        const auto* p = reinterpret_cast<const std::uint8_t*>(raw.data() + pos);
        ParsedFlvTag tag;
        tag.type = p[0];
        tag.data_size = (static_cast<std::uint32_t>(p[1]) << 16) |
                        (static_cast<std::uint32_t>(p[2]) << 8) |
                        static_cast<std::uint32_t>(p[3]);
        tag.ts_ms = (static_cast<std::uint32_t>(p[7]) << 24) |
                    (static_cast<std::uint32_t>(p[4]) << 16) |
                    (static_cast<std::uint32_t>(p[5]) << 8) |
                    static_cast<std::uint32_t>(p[6]);
        if (raw.size() - pos < 11u + tag.data_size + 4u) {
            return false;
        }
        tag.payload.assign(raw.data() + pos + 11u, tag.data_size);
        const auto* pts = p + 11u + tag.data_size;
        const std::uint32_t prev_tag_size = (static_cast<std::uint32_t>(pts[0]) << 24) |
                                            (static_cast<std::uint32_t>(pts[1]) << 16) |
                                            (static_cast<std::uint32_t>(pts[2]) << 8) |
                                            static_cast<std::uint32_t>(pts[3]);
        if (prev_tag_size != 11u + tag.data_size) {
            return false;
        }
        pos += 11u + tag.data_size + 4u;
        out_tags.push_back(std::move(tag));
    }
    return true;
}

TEST(PoolSlowReaderTest, AC01_ZeroCopyFanoutSixteenViewers) {
    auto pool = std::make_shared<media::PayloadPool>();
    media::StreamHubConfig cfg;
    cfg.payload_pool = pool;
    media::StreamHub hub(cfg);

    ASSERT_TRUE(hub.on_publish_start("live/zero", 1));
    const auto avc_cfg = make_avc_seq_header();
    ASSERT_EQ(hub.on_video_tag("live/zero", 1, 0, avc_cfg.data(), avc_cfg.size()),
              media::DemuxStatus::kOk);
    const auto idr = make_avc_frame(true, 4096, 0x5A);
    ASSERT_EQ(hub.on_video_tag("live/zero", 1, 40, idr.data(), idr.size()),
              media::DemuxStatus::kOk);

    constexpr int kViewers = 16;
    std::vector<std::vector<SendUnit>> viewer_units(kViewers);
    std::vector<std::uint64_t> sub_ids(kViewers, 0);
    for (int i = 0; i < kViewers; ++i) {
        const auto res = hub.subscribe(
            "live/zero",
            [&viewer_units, i](const media::MediaPacket& pkt) {
                SendUnit unit;
                ASSERT_TRUE(flv::encode_flv_tag_unit(pkt, unit, true));
                viewer_units[static_cast<std::size_t>(i)].push_back(std::move(unit));
            },
            [](std::uint64_t) {});
        ASSERT_EQ(res.status, media::SubscribeStatus::kSubscribed);
        sub_ids[static_cast<std::size_t>(i)] = res.subscriber_id;
    }

    const auto pframe = make_avc_frame(false, 8192, 0x33);
    ASSERT_EQ(hub.on_video_tag("live/zero", 1, 80, pframe.data(), pframe.size()),
              media::DemuxStatus::kOk);

    // Verify all 16 viewers share the exact same underlying payload pointer (zero copy).
    const char* expected_ptr = viewer_units[0].back().payload_data;
    const std::size_t expected_size = viewer_units[0].back().payload_size;
    ASSERT_NE(expected_ptr, nullptr);
    ASSERT_EQ(expected_size, pframe.size());
    for (int i = 1; i < kViewers; ++i) {
        EXPECT_EQ(viewer_units[static_cast<std::size_t>(i)].back().payload_data, expected_ptr);
        EXPECT_EQ(viewer_units[static_cast<std::size_t>(i)].back().payload_size, expected_size);
    }

    const auto stats_before_release = pool->stats();
    EXPECT_EQ(stats_before_release.fanout_payload_copy_count, 0u);
    EXPECT_GT(stats_before_release.in_flight_blocks, 0u);

    for (int i = 0; i < kViewers; ++i) {
        hub.unsubscribe("live/zero", sub_ids[static_cast<std::size_t>(i)]);
    }
    viewer_units.clear();
    hub.on_publish_stop("live/zero", 1);

    const auto stats_after = pool->stats();
    EXPECT_EQ(stats_after.in_flight_blocks, 0u);
    EXPECT_EQ(stats_after.in_flight_bytes, 0u);
}

TEST(PoolSlowReaderTest, AC02_PoolBlockNonReuseUntilLastRefDropped) {
    media::PayloadPoolConfig cfg;
    cfg.max_total_bytes = 256u * 1024u;
    auto pool = std::make_shared<media::PayloadPool>(cfg);

    std::vector<std::uint8_t> data(1024, 0xAB);
    auto ref1 = pool->allocate_copy(data.data(), data.size());
    ASSERT_NE(ref1, nullptr);
    const std::uint8_t* addr1 = ref1->data();
    auto ref2 = ref1;  // shared reference

    // Allocate a second block while ref1/ref2 are still alive: must get a distinct address.
    auto other = pool->allocate_copy(data.data(), data.size());
    ASSERT_NE(other, nullptr);
    EXPECT_NE(other->data(), addr1);
    EXPECT_EQ(pool->stats().in_flight_blocks, 2u);

    // Drop ref1, ref2 still holds the block: must still NOT be reused.
    ref1.reset();
    auto third = pool->allocate_copy(data.data(), data.size());
    ASSERT_NE(third, nullptr);
    EXPECT_NE(third->data(), addr1);
    EXPECT_EQ(pool->stats().in_flight_blocks, 3u);

    // Drop last ref (ref2): block returns to free list and should be reused on next alloc.
    ref2.reset();
    auto reused = pool->allocate_copy(data.data(), data.size());
    ASSERT_NE(reused, nullptr);
    EXPECT_EQ(reused->data(), addr1);
    EXPECT_GE(pool->stats().pool_hit_count, 1u);

    other.reset();
    third.reset();
    reused.reset();
    EXPECT_EQ(pool->stats().in_flight_blocks, 0u);
    EXPECT_EQ(pool->stats().in_flight_bytes, 0u);
    EXPECT_EQ(pool->stats().reclaim_count, pool->stats().alloc_count);
}

TEST(PoolSlowReaderTest, AC03_PoolHardLimitAndOversizeAccounting) {
    media::PayloadPoolConfig cfg;
    cfg.max_total_bytes = 64u * 1024u;
    auto pool = std::make_shared<media::PayloadPool>(cfg);

    // 4 blocks of 16 KiB fill the 64 KiB budget exactly.
    std::vector<std::uint8_t> chunk(10000, 0x11);
    std::vector<media::PayloadPtr> held;
    for (int i = 0; i < 4; ++i) {
        auto p = pool->allocate_copy(chunk.data(), chunk.size());
        ASSERT_NE(p, nullptr);
        held.push_back(std::move(p));
    }
    EXPECT_EQ(pool->stats().in_flight_bytes, 64u * 1024u);

    // Exceeding hard limit must return nullptr and increment reject_count.
    auto rejected = pool->allocate_copy(chunk.data(), chunk.size());
    EXPECT_EQ(rejected, nullptr);
    EXPECT_EQ(pool->stats().reject_count, 1u);

    held.clear();
    EXPECT_EQ(pool->stats().in_flight_bytes, 0u);

    // Oversize allocation (> 256 KiB) within a larger pool budget.
    media::PayloadPoolConfig big_cfg;
    big_cfg.max_total_bytes = 2u * 1024u * 1024u;
    auto big_pool = std::make_shared<media::PayloadPool>(big_cfg);
    std::vector<std::uint8_t> jumbo(300u * 1024u, 0x77);
    auto jumbo_ref = big_pool->allocate_copy(jumbo.data(), jumbo.size());
    ASSERT_NE(jumbo_ref, nullptr);
    EXPECT_EQ(big_pool->stats().oversize_alloc_count, 1u);
    EXPECT_EQ(big_pool->stats().in_flight_bytes, jumbo.size());
    jumbo_ref.reset();
    EXPECT_EQ(big_pool->stats().in_flight_bytes, 0u);
    EXPECT_EQ(big_pool->stats().in_flight_blocks, 0u);
}

TEST(PoolSlowReaderTest, AC04_SendQueueShortWriteAndScriptTagZeroCopy) {
    auto pool = std::make_shared<media::PayloadPool>();

    // Script tag with 16-byte AMF0 "@setDataFrame" prefix.
    std::string raw_script;
    raw_script.append("\x02\x00\x0D@setDataFrame", 16);
    raw_script.append("\x02\x00\x0AonMetaData", 13);
    raw_script.append("\x08\x00\x00\x00\x00\x00\x00\x09", 8);

    media::MediaPacket script_pkt;
    script_pkt.track = media::Track::kData;
    script_pkt.codec = media::Codec::kMetadata;
    script_pkt.kind = media::PacketKind::kMetadata;
    script_pkt.dts_ms = 0;
    script_pkt.payload = pool->allocate_copy(
        reinterpret_cast<const std::uint8_t*>(raw_script.data()), raw_script.size());
    ASSERT_NE(script_pkt.payload, nullptr);

    SendUnit script_unit;
    ASSERT_TRUE(flv::encode_flv_tag_unit(script_pkt, script_unit, false));
    // Verify zero-copy pointer offset skipped the 16-byte "@setDataFrame" without mutating source.
    EXPECT_EQ(script_unit.payload_data,
              reinterpret_cast<const char*>(script_pkt.payload->data() + 16));
    EXPECT_EQ(script_unit.payload_size, raw_script.size() - 16);
    EXPECT_EQ(script_pkt.payload->size(), raw_script.size());

    auto video_bytes = make_avc_frame(true, 1500, 0xCC);
    media::MediaPacket video_pkt;
    video_pkt.track = media::Track::kVideo;
    video_pkt.codec = media::Codec::kH264;
    video_pkt.kind = media::PacketKind::kMediaFrame;
    video_pkt.is_idr = true;
    video_pkt.dts_ms = 123;
    video_pkt.payload = pool->allocate_copy(video_bytes.data(), video_bytes.size());
    ASSERT_NE(video_pkt.payload, nullptr);

    SendUnit video_unit;
    ASSERT_TRUE(flv::encode_flv_tag_unit(video_pkt, video_unit, true));

    // Build expected reference bytes using legacy encode_flv_tag + encode_http_chunk.
    std::string expected_wire;
    {
        std::string tag1;
        ASSERT_TRUE(flv::encode_flv_tag(script_pkt, tag1));
        flv::encode_http_chunk(tag1, expected_wire);
        std::string tag2;
        ASSERT_TRUE(flv::encode_flv_tag(video_pkt, tag2));
        flv::encode_http_chunk(tag2, expected_wire);
    }

    SendQueue queue;
    queue.push(std::move(script_unit));
    queue.push(std::move(video_unit));

    // Simulate adversarial short writes (1..17 bytes) interleaved with EINTR and EAGAIN.
    std::string actual_wire;
    int call_idx = 0;
    while (!queue.empty()) {
        bool blocked = false;
        std::size_t sent = 0;
        const bool ok = queue.flush(
            [&](const iovec* iov, int count) -> ssize_t {
                ++call_idx;
                if (call_idx % 7 == 0) {
                    errno = EINTR;
                    return -1;
                }
                if (call_idx % 5 == 0) {
                    errno = EAGAIN;
                    return -1;
                }
                const std::size_t limit = static_cast<std::size_t>((call_idx % 17) + 1);
                std::size_t copied = 0;
                for (int i = 0; i < count && copied < limit; ++i) {
                    const std::size_t take = std::min(iov[i].iov_len, limit - copied);
                    actual_wire.append(static_cast<const char*>(iov[i].iov_base), take);
                    copied += take;
                }
                return static_cast<ssize_t>(copied);
            },
            4096, blocked, sent);
        ASSERT_TRUE(ok);
    }

    EXPECT_EQ(actual_wire, expected_wire);
    script_pkt.payload.reset();
    video_pkt.payload.reset();
    EXPECT_EQ(pool->stats().in_flight_blocks, 0u);
}

TEST(PoolSlowReaderTest, AC05_CrossThreadGenerationIsolationReleasesStalePayload) {
    auto pool = std::make_shared<media::PayloadPool>();
    Slots slots;
    Shutdown shutdown;

    std::mutex mu;
    SessionContext saved_ctx;
    std::atomic<int> open_count{0};

    class CaptureSession final : public Session {
    public:
        CaptureSession(std::mutex& mu, SessionContext& out_ctx, std::atomic<int>& opens)
            : mu_(mu), out_ctx_(out_ctx), opens_(opens) {}
        void on_open(const SessionContext& ctx) override {
            std::lock_guard lock(mu_);
            out_ctx_ = ctx;
            opens_.fetch_add(1, std::memory_order_release);
        }
        SessionAction on_data(std::string_view, ConnectionSink&) override {
            return SessionAction::kContinue;
        }

    private:
        std::mutex& mu_;
        SessionContext& out_ctx_;
        std::atomic<int>& opens_;
    };

    Options opts;
    Worker worker(opts, slots, shutdown,
                  [&] { return std::make_unique<CaptureSession>(mu, saved_ctx, open_count); });

    int sv[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    Fd peer(sv[0]);
    const ConnectionId id1 = worker.submit(Fd(sv[1]), 0);
    ASSERT_NE(id1, 0u);

    for (int i = 0; i < 100 && open_count.load(std::memory_order_acquire) < 1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(open_count.load(std::memory_order_acquire), 1);

    SessionContext stale_ctx;
    {
        std::lock_guard lock(mu);
        stale_ctx = saved_ctx;
    }

    // Close connection 1 so its slot/generation expires.
    worker.request_close(id1);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Post a task to the stale ConnectionId capturing a pooled payload.
    std::vector<std::uint8_t> bytes(2048, 0x42);
    auto payload = pool->allocate_copy(bytes.data(), bytes.size());
    ASSERT_NE(payload, nullptr);
    std::atomic<bool> task_ran{false};
    ASSERT_TRUE(stale_ctx.post_task([payload, &task_ran](ConnectionWriter&) {
        task_ran.store(true, std::memory_order_release);
    }));
    payload.reset();  // Only the queued WorkerTask holds a ref now.

    // Wait for Worker to drain and discard the stale task.
    for (int i = 0; i < 100 && pool->stats().in_flight_blocks > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_FALSE(task_ran.load(std::memory_order_acquire));
    EXPECT_EQ(pool->stats().in_flight_blocks, 0u);
    EXPECT_EQ(pool->stats().in_flight_bytes, 0u);
}

TEST(PoolSlowReaderTest, AC06_PartialFrontUnitPreservedOnGopSkip) {
    auto pool = std::make_shared<media::PayloadPool>();

    auto frame1_bytes = make_avc_frame(false, 4096, 0x11);
    auto frame2_bytes = make_avc_frame(false, 4096, 0x22);
    auto frame3_bytes = make_avc_frame(false, 4096, 0x33);
    auto cfg_bytes = make_avc_seq_header();
    auto idr_bytes = make_avc_frame(true, 2048, 0x44);

    auto make_pkt = [&](const std::vector<std::uint8_t>& buf, std::int64_t dts,
                        media::PacketKind kind, bool idr) {
        media::MediaPacket p;
        p.track = media::Track::kVideo;
        p.codec = media::Codec::kH264;
        p.kind = kind;
        p.is_idr = idr;
        p.dts_ms = dts;
        p.payload = pool->allocate_copy(buf.data(), buf.size());
        return p;
    };

    SendQueue queue;
    SendUnit u1, u2, u3;
    ASSERT_TRUE(flv::encode_flv_tag_unit(
        make_pkt(frame1_bytes, 100, media::PacketKind::kMediaFrame, false), u1, true));
    ASSERT_TRUE(flv::encode_flv_tag_unit(
        make_pkt(frame2_bytes, 140, media::PacketKind::kMediaFrame, false), u2, true));
    ASSERT_TRUE(flv::encode_flv_tag_unit(
        make_pkt(frame3_bytes, 180, media::PacketKind::kMediaFrame, false), u3, true));
    queue.push(std::move(u1));
    queue.push(std::move(u2));
    queue.push(std::move(u3));

    // Flush ONLY 37 bytes of the front unit (partial HTTP chunk + FLV tag).
    std::string wire;
    bool blocked = false;
    std::size_t sent = 0;
    ASSERT_TRUE(queue.flush(
        [&](const iovec* iov, int count) -> ssize_t {
            std::size_t remain = 37;
            std::size_t copied = 0;
            for (int i = 0; i < count && remain > 0; ++i) {
                const std::size_t take = std::min(iov[i].iov_len, remain);
                wire.append(static_cast<const char*>(iov[i].iov_base), take);
                remain -= take;
                copied += take;
            }
            return static_cast<ssize_t>(copied);
        },
        37, blocked, sent));
    ASSERT_EQ(sent, 37u);
    ASSERT_TRUE(queue.front_partially_sent());

    // Trigger GOP-skip drop: must preserve partially sent u1 and drop u2 & u3!
    const DropResult dropped = queue.drop_pending_droppable();
    EXPECT_EQ(dropped.dropped_units, 2u);
    EXPECT_EQ(queue.unit_count(), 1u);
    EXPECT_TRUE(queue.front_partially_sent());

    // Now append resynchronized Sequence Header + new IDR.
    SendUnit u_cfg, u_idr;
    ASSERT_TRUE(flv::encode_flv_tag_unit(
        make_pkt(cfg_bytes, 500, media::PacketKind::kSequenceHeader, false), u_cfg, false, 500));
    ASSERT_TRUE(flv::encode_flv_tag_unit(
        make_pkt(idr_bytes, 500, media::PacketKind::kMediaFrame, true), u_idr, true, 500));
    queue.push(std::move(u_cfg));
    queue.push(std::move(u_idr));

    // Drain everything to completion.
    while (!queue.empty()) {
        ASSERT_TRUE(queue.flush(
            [&](const iovec* iov, int count) -> ssize_t {
                std::size_t copied = 0;
                for (int i = 0; i < count; ++i) {
                    wire.append(static_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
                    copied += iov[i].iov_len;
                }
                return static_cast<ssize_t>(copied);
            },
            65536, blocked, sent));
    }

    // Verify chunk framing and every FLV tag + PreviousTagSize are 100% intact.
    std::string raw_flv;
    ASSERT_TRUE(decode_http_chunks(wire, raw_flv));
    std::vector<ParsedFlvTag> tags;
    ASSERT_TRUE(parse_flv_tags(raw_flv, tags));
    ASSERT_EQ(tags.size(), 3u);  // u1 (completed) + u_cfg + u_idr
    EXPECT_EQ(tags[0].ts_ms, 100u);
    EXPECT_EQ(tags[1].ts_ms, 500u);
    EXPECT_EQ(tags[2].ts_ms, 500u);
    EXPECT_EQ(static_cast<std::uint8_t>(tags[1].payload[1]), 0x00u);  // AVC Sequence Header
    EXPECT_EQ(static_cast<std::uint8_t>(tags[2].payload[0]), 0x17u);  // AVC Keyframe IDR
    EXPECT_EQ(pool->stats().in_flight_blocks, 0u);
}

TEST(PoolSlowReaderTest, AC07_RecoveryResendsConfigAndMonotonicDts) {
    media::SlowReaderConfig cfg;
    cfg.low_watermark_bytes = 128u * 1024u;
    cfg.high_watermark_bytes = 512u * 1024u;
    cfg.hard_limit_bytes = 2u * 1024u * 1024u;
    cfg.max_wait_idr = std::chrono::milliseconds(10000);
    media::SlowReaderPolicy policy(cfg);

    const auto t0 = media::SlowReaderPolicy::Clock::now();

    auto make_pkt = [](media::Track track, media::PacketKind kind, bool idr, std::int64_t dts) {
        media::MediaPacket p;
        p.track = track;
        p.codec = track == media::Track::kVideo ? media::Codec::kH264 : media::Codec::kAac;
        p.kind = kind;
        p.is_idr = idr;
        p.dts_ms = dts;
        p.payload = std::make_shared<media::PayloadBuffer>(std::vector<std::uint8_t>{0x01, 0x02});
        return p;
    };

    // Initial sequence headers + normal frame.
    auto d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kSequenceHeader, false, 0), 0, t0);
    EXPECT_TRUE(d.send_packet);
    d = policy.on_packet(
        make_pkt(media::Track::kAudio, media::PacketKind::kSequenceHeader, false, 0), 0, t0);
    EXPECT_TRUE(d.send_packet);
    d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kMediaFrame, true, 100), 1024, t0);
    EXPECT_TRUE(d.send_packet);
    EXPECT_EQ(d.output_dts_ms, 100);

    // Backlog crosses high_watermark -> enter kWaitingIdr & drop pending units.
    d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kMediaFrame, false, 140),
        600u * 1024u, t0 + std::chrono::milliseconds(40));
    EXPECT_FALSE(d.disconnect);
    EXPECT_TRUE(d.drop_pending_units);
    EXPECT_FALSE(d.send_packet);
    EXPECT_EQ(policy.state(), media::SlowReaderState::kWaitingIdr);
    EXPECT_EQ(policy.stats().skip_gop_count, 1u);

    // An IDR arrives while queue is STILL above low_watermark -> must NOT recover yet.
    d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kMediaFrame, true, 500),
        200u * 1024u, t0 + std::chrono::milliseconds(400));
    EXPECT_FALSE(d.send_packet);
    EXPECT_EQ(policy.state(), media::SlowReaderState::kWaitingIdr);

    // Queue drains <= low_watermark, non-IDR still dropped.
    d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kMediaFrame, false, 540),
        64u * 1024u, t0 + std::chrono::milliseconds(440));
    EXPECT_FALSE(d.send_packet);
    EXPECT_EQ(policy.state(), media::SlowReaderState::kWaitingIdr);

    // Real IDR arrives with queue <= low_watermark -> recover, resend configs, send IDR!
    d = policy.on_packet(
        make_pkt(media::Track::kVideo, media::PacketKind::kMediaFrame, true, 1000),
        64u * 1024u, t0 + std::chrono::milliseconds(900));
    EXPECT_FALSE(d.disconnect);
    EXPECT_TRUE(d.resend_video_config);
    EXPECT_TRUE(d.resend_audio_config);
    EXPECT_TRUE(d.send_packet);
    EXPECT_EQ(d.config_dts_ms, 1000);
    EXPECT_EQ(d.output_dts_ms, 1000);
    EXPECT_EQ(policy.state(), media::SlowReaderState::kNormal);
    EXPECT_EQ(policy.stats().recovered_count, 1u);

    // Stale audio with dts < idr.dts_ms must be dropped.
    d = policy.on_packet(
        make_pkt(media::Track::kAudio, media::PacketKind::kMediaFrame, false, 980),
        64u * 1024u, t0 + std::chrono::milliseconds(910));
    EXPECT_FALSE(d.send_packet);
    EXPECT_EQ(policy.stats().dropped_stale_audio, 1u);

    // Fresh audio >= idr.dts_ms passes with monotonic non-decreasing DTS.
    d = policy.on_packet(
        make_pkt(media::Track::kAudio, media::PacketKind::kMediaFrame, false, 1020),
        64u * 1024u, t0 + std::chrono::milliseconds(920));
    EXPECT_TRUE(d.send_packet);
    EXPECT_EQ(d.output_dts_ms, 1020);
}

TEST(PoolSlowReaderTest, AC08_HardLimitAndIdrTimeoutDisconnect) {
    media::SlowReaderConfig cfg;
    cfg.low_watermark_bytes = 64u * 1024u;
    cfg.high_watermark_bytes = 256u * 1024u;
    cfg.hard_limit_bytes = 1024u * 1024u;
    cfg.max_wait_idr = std::chrono::milliseconds(500);

    media::MediaPacket pframe;
    pframe.track = media::Track::kVideo;
    pframe.codec = media::Codec::kH264;
    pframe.kind = media::PacketKind::kMediaFrame;
    pframe.is_idr = false;
    pframe.dts_ms = 100;
    pframe.payload = std::make_shared<media::PayloadBuffer>(std::vector<std::uint8_t>{0x27, 0x01});

    // Scenario A: hard limit triggers immediate disconnect.
    {
        media::SlowReaderPolicy policy(cfg);
        const auto d = policy.on_packet(pframe, 1024u * 1024u + 1u);
        EXPECT_TRUE(d.disconnect);
        EXPECT_EQ(d.disconnect_reason, media::SlowReaderDisconnectReason::kHardLimit);
        EXPECT_EQ(policy.state(), media::SlowReaderState::kDisconnect);
    }

    // Scenario B: waiting IDR past max_wait_idr triggers disconnect.
    {
        media::SlowReaderPolicy policy(cfg);
        const auto t0 = media::SlowReaderPolicy::Clock::now();
        auto d1 = policy.on_packet(pframe, 300u * 1024u, t0);
        EXPECT_FALSE(d1.disconnect);
        EXPECT_EQ(policy.state(), media::SlowReaderState::kWaitingIdr);

        auto d2 = policy.on_packet(pframe, 32u * 1024u, t0 + std::chrono::milliseconds(600));
        EXPECT_TRUE(d2.disconnect);
        EXPECT_EQ(d2.disconnect_reason, media::SlowReaderDisconnectReason::kIdrTimeout);
        EXPECT_EQ(policy.state(), media::SlowReaderState::kDisconnect);
    }
}

TEST(PoolSlowReaderTest, AC09_MultiThreadPoolStressNoLeakNoRace) {
    media::PayloadPoolConfig cfg;
    cfg.max_total_bytes = 16u * 1024u * 1024u;
    auto pool = std::make_shared<media::PayloadPool>(cfg);

    constexpr int kThreads = 4;
    constexpr int kIters = 300;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([pool, t]() {
            std::vector<std::uint8_t> buf(4096 + static_cast<std::size_t>(t) * 1024u,
                                          static_cast<std::uint8_t>(t + 1));
            for (int i = 0; i < kIters; ++i) {
                auto p = pool->allocate_copy(buf.data(), buf.size());
                if (!p) {
                    continue;
                }
                // Fanout to 8 shared SendUnits and drain / drop in mixed patterns.
                SendQueue q;
                for (int j = 0; j < 8; ++j) {
                    SendUnit u;
                    u.prefix = "hdr";
                    u.owner = p;
                    u.payload_data = reinterpret_cast<const char*>(p->data());
                    u.payload_size = p->size();
                    u.suffix = "\r\n";
                    u.droppable = (j % 2 == 1);
                    q.push(std::move(u));
                }
                if (i % 3 == 0) {
                    (void)q.drop_pending_droppable();
                }
                q.clear();
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }

    const auto stats = pool->stats();
    EXPECT_GT(stats.alloc_count, 0u);
    EXPECT_EQ(stats.reclaim_count, stats.alloc_count);
    EXPECT_EQ(stats.in_flight_blocks, 0u);
    EXPECT_EQ(stats.in_flight_bytes, 0u);
}

}  // namespace
}  // namespace streamrelay
