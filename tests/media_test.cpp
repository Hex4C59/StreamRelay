#include "media/codec.hpp"
#include "media/gop_cache.hpp"
#include "media/packet.hpp"
#include "media/stream_hub.hpp"
#include "net/session.hpp"
#include "protocol/rtmp/amf0.hpp"
#include "protocol/rtmp/chunk.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace streamrelay::media;

std::vector<std::uint8_t> make_avc_seq_header(const std::vector<std::uint8_t>& sps,
                                              const std::vector<std::uint8_t>& pps,
                                              std::uint8_t length_size = 4) {
    std::vector<std::uint8_t> out = {
        0x17, 0x00, 0x00, 0x00, 0x00,  // Keyframe + AVC, SeqHeader, CTS=0
        0x01,                          // configurationVersion = 1
        sps.size() > 1 ? sps[1] : static_cast<std::uint8_t>(0x64),
        sps.size() > 2 ? sps[2] : static_cast<std::uint8_t>(0x00),
        sps.size() > 3 ? sps[3] : static_cast<std::uint8_t>(0x1F),
        static_cast<std::uint8_t>(0xFC | ((length_size - 1) & 0x03)),
        static_cast<std::uint8_t>(0xE0 | 1),  // 1 SPS
        static_cast<std::uint8_t>((sps.size() >> 8) & 0xFF),
        static_cast<std::uint8_t>(sps.size() & 0xFF),
    };
    out.insert(out.end(), sps.begin(), sps.end());
    out.push_back(1);  // 1 PPS
    out.push_back(static_cast<std::uint8_t>((pps.size() >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(pps.size() & 0xFF));
    out.insert(out.end(), pps.begin(), pps.end());
    return out;
}

std::vector<std::uint8_t> make_avc_nalu_tag(bool outer_keyframe, std::int32_t cts_ms,
                                            const std::vector<std::vector<std::uint8_t>>& nalus,
                                            std::uint8_t length_size = 4) {
    const std::uint32_t raw_cts = static_cast<std::uint32_t>(cts_ms) & 0xFFFFFFu;
    std::vector<std::uint8_t> out = {
        static_cast<std::uint8_t>((outer_keyframe ? 0x10 : 0x20) | 0x07),
        0x01,  // AVC NALU
        static_cast<std::uint8_t>((raw_cts >> 16) & 0xFF),
        static_cast<std::uint8_t>((raw_cts >> 8) & 0xFF),
        static_cast<std::uint8_t>(raw_cts & 0xFF),
    };
    for (const auto& nalu : nalus) {
        const std::uint32_t len = static_cast<std::uint32_t>(nalu.size());
        for (int shift = (static_cast<int>(length_size) - 1) * 8; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>((len >> shift) & 0xFF));
        }
        out.insert(out.end(), nalu.begin(), nalu.end());
    }
    return out;
}

std::vector<std::uint8_t> make_aac_seq_header_48k_stereo() {
    // SoundFormat=10 (AAC), 44kHz/16-bit/stereo FLV flags -> 0xAF, AACPacketType=0
    // AudioSpecificConfig: objectType=2 (LC, 00010), freqIndex=3 (48kHz, 0011), channels=2 (0010)
    // Bits: 00010 001 | 1 0010 000 => 0x11, 0x90
    return {0xAF, 0x00, 0x11, 0x90};
}

std::vector<std::uint8_t> make_aac_raw_frame(std::size_t raw_bytes = 16, std::uint8_t fill = 0xAA) {
    std::vector<std::uint8_t> out = {0xAF, 0x01};
    out.insert(out.end(), raw_bytes, fill);
    return out;
}

class MemorySink final : public streamrelay::ConnectionSink {
public:
    bool send(std::string_view data) override {
        output.append(data.data(), data.size());
        return true;
    }
    std::string output;
};

}  // namespace

TEST(MediaCodec, AC01AvcConfigParseAndMalformedRejection) {
    const std::vector<std::uint8_t> sps = {0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9};
    const std::vector<std::uint8_t> pps = {0x68, 0xEB, 0xE3, 0xCB};
    const auto valid = make_avc_seq_header(sps, pps, 4);

    MediaDemuxer demuxer;
    MediaPacket pkt;
    EXPECT_EQ(demuxer.demux_video(0, 1, valid.data(), valid.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.track, Track::kVideo);
    EXPECT_EQ(pkt.codec, Codec::kH264);
    EXPECT_EQ(pkt.kind, PacketKind::kSequenceHeader);
    EXPECT_FALSE(pkt.is_idr);
    ASSERT_TRUE(demuxer.video_config().has_value());
    EXPECT_EQ(demuxer.video_config()->nalu_length_size, 4);
    ASSERT_EQ(demuxer.video_config()->sps.size(), 1u);
    ASSERT_EQ(demuxer.video_config()->pps.size(), 1u);
    EXPECT_EQ(demuxer.video_config()->sps[0], sps);
    EXPECT_EQ(demuxer.video_config()->pps[0], pps);

    // Malformed: wrong version (2 instead of 1)
    auto bad_version = valid;
    bad_version[5] = 0x02;
    MediaPacket bad_pkt;
    EXPECT_EQ(demuxer.demux_video(0, 1, bad_version.data(), bad_version.size(), bad_pkt),
              DemuxStatus::kError);
    // Existing valid config must remain intact
    EXPECT_EQ(demuxer.video_config()->sps[0], sps);

    // Malformed: length_size == 3 (reserved/illegal)
    auto bad_len_size = valid;
    bad_len_size[9] = 0xFE;  // (0xFE & 3) + 1 = 3
    EXPECT_EQ(demuxer.demux_video(0, 1, bad_len_size.data(), bad_len_size.size(), bad_pkt),
              DemuxStatus::kError);

    // Malformed: truncated
    EXPECT_EQ(demuxer.demux_video(0, 1, valid.data(), valid.size() - 2, bad_pkt),
              DemuxStatus::kError);

    // Malformed: non-AVC codec ID (e.g., 2 = H.263)
    auto non_avc = valid;
    non_avc[0] = 0x12;
    EXPECT_EQ(demuxer.demux_video(0, 1, non_avc.data(), non_avc.size(), bad_pkt),
              DemuxStatus::kError);
}

TEST(MediaCodec, AC02NaluValidationRealIdrAndSignedCts) {
    const std::vector<std::uint8_t> sps = {0x67, 0x64, 0x00, 0x1F};
    const std::vector<std::uint8_t> pps = {0x68, 0xEB, 0xE3};
    const auto cfg = make_avc_seq_header(sps, pps, 4);

    MediaDemuxer demuxer;
    MediaPacket pkt;
    ASSERT_EQ(demuxer.demux_video(0, 1, cfg.data(), cfg.size(), pkt), DemuxStatus::kOk);

    // 1. SEI (type 6) + IDR (type 5) -> is_idr = true
    const auto real_idr = make_avc_nalu_tag(true, 0, {{0x06, 0x05, 0x01}, {0x65, 0x88, 0x84, 0x00}});
    EXPECT_EQ(demuxer.demux_video(100, 1, real_idr.data(), real_idr.size(), pkt), DemuxStatus::kOk);
    EXPECT_TRUE(pkt.is_idr);
    EXPECT_EQ(pkt.dts_ms, 100);
    EXPECT_EQ(pkt.pts_ms, 100);

    // 2. Outer keyframe flag set, but inner NALU is non-IDR (type 1) -> is_idr = false
    const auto fake_idr = make_avc_nalu_tag(true, 0, {{0x67, 0x01}, {0x41, 0x9A, 0x02}});
    EXPECT_EQ(demuxer.demux_video(133, 1, fake_idr.data(), fake_idr.size(), pkt), DemuxStatus::kOk);
    EXPECT_FALSE(pkt.is_idr);

    // 3. Positive and negative signed 24-bit CTS
    const auto pos_cts = make_avc_nalu_tag(false, 66, {{0x41, 0x9A, 0x03}});
    EXPECT_EQ(demuxer.demux_video(166, 1, pos_cts.data(), pos_cts.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.cts_ms, 66);
    EXPECT_EQ(pkt.pts_ms, 232);

    const auto neg_cts = make_avc_nalu_tag(false, -33, {{0x41, 0x9A, 0x04}});
    EXPECT_EQ(demuxer.demux_video(200, 1, neg_cts.data(), neg_cts.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.cts_ms, -33);
    EXPECT_EQ(pkt.pts_ms, 167);

    // 4. Truncated NALU length -> error
    auto truncated = real_idr;
    truncated.pop_back();
    EXPECT_EQ(demuxer.demux_video(233, 1, truncated.data(), truncated.size(), pkt),
              DemuxStatus::kError);
}

TEST(MediaCodec, AC03AacConfigAndRawFrames) {
    MediaDemuxer demuxer;
    MediaPacket pkt;

    const auto aac_cfg = make_aac_seq_header_48k_stereo();
    EXPECT_EQ(demuxer.demux_audio(0, 1, aac_cfg.data(), aac_cfg.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.track, Track::kAudio);
    EXPECT_EQ(pkt.codec, Codec::kAac);
    EXPECT_EQ(pkt.kind, PacketKind::kSequenceHeader);
    ASSERT_TRUE(demuxer.audio_config().has_value());
    EXPECT_EQ(demuxer.audio_config()->audio_object_type, 2);
    EXPECT_EQ(demuxer.audio_config()->sample_rate, 48000u);
    EXPECT_EQ(demuxer.audio_config()->channels, 2);

    const auto aac_raw = make_aac_raw_frame(20);
    EXPECT_EQ(demuxer.demux_audio(21, 1, aac_raw.data(), aac_raw.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.kind, PacketKind::kMediaFrame);
    EXPECT_EQ(pkt.dts_ms, 21);

    // Truncated AudioSpecificConfig (< 2 bytes)
    const std::vector<std::uint8_t> short_cfg = {0xAF, 0x00, 0x11};
    EXPECT_EQ(demuxer.demux_audio(0, 1, short_cfg.data(), short_cfg.size(), pkt),
              DemuxStatus::kError);

    // Illegal freq_index=0x0F without 24-bit explicit rate
    const std::vector<std::uint8_t> bad_freq = {0xAF, 0x00, 0x17, 0x90};
    EXPECT_EQ(demuxer.demux_audio(0, 1, bad_freq.data(), bad_freq.size(), pkt),
              DemuxStatus::kError);

    // Non-AAC codec (SoundFormat=2 MP3 -> 0x2F)
    const std::vector<std::uint8_t> mp3 = {0x2F, 0x01, 0xAA, 0xBB};
    EXPECT_EQ(demuxer.demux_audio(42, 1, mp3.data(), mp3.size(), pkt), DemuxStatus::kError);
}

TEST(MediaCodec, AC04TimestampWraparoundAndMetadata) {
    MediaDemuxer demuxer;
    MediaPacket pkt;

    const auto cfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    ASSERT_EQ(demuxer.demux_video(0, 1, cfg.data(), cfg.size(), pkt), DemuxStatus::kOk);

    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    const auto pframe = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});

    ASSERT_EQ(demuxer.demux_video(0xFFFFFE00u, 1, idr.data(), idr.size(), pkt), DemuxStatus::kOk);
    const std::int64_t t0 = pkt.dts_ms;
    ASSERT_EQ(demuxer.demux_video(0xFFFFFFF0u, 1, pframe.data(), pframe.size(), pkt),
              DemuxStatus::kOk);
    EXPECT_EQ(pkt.dts_ms - t0, 496);
    ASSERT_EQ(demuxer.demux_video(0x00000010u, 1, pframe.data(), pframe.size(), pkt),
              DemuxStatus::kOk);
    EXPECT_EQ(pkt.dts_ms - t0, 528);
    ASSERT_EQ(demuxer.demux_video(0x00000038u, 1, pframe.data(), pframe.size(), pkt),
              DemuxStatus::kOk);
    EXPECT_EQ(pkt.dts_ms - t0, 568);

    const std::vector<std::uint8_t> meta = {0x02, 0x00, 0x0A, 'o', 'n', 'M', 'e',
                                            't',  'a',  'D',  'a', 't', 'a'};
    EXPECT_EQ(demuxer.demux_metadata(0, 1, meta.data(), meta.size(), pkt), DemuxStatus::kOk);
    EXPECT_EQ(pkt.track, Track::kData);
    EXPECT_EQ(pkt.codec, Codec::kMetadata);
    EXPECT_EQ(pkt.kind, PacketKind::kMetadata);
    ASSERT_TRUE(pkt.payload != nullptr);
    EXPECT_EQ(*pkt.payload, meta);
}

TEST(MediaGopCache, AC05AC06ZeroCopySharedPayloadAndGopBoundaries) {
    GopCache cache;
    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto idr_bytes = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    const auto p_bytes = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});

    MediaDemuxer demuxer;
    MediaPacket pkt;

    ASSERT_EQ(demuxer.demux_video(0, 1, vcfg.data(), vcfg.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_FALSE(cache.is_ready());

    // GOP 1: IDR_1 (0ms) + P (40ms)
    ASSERT_EQ(demuxer.demux_video(0, 1, idr_bytes.data(), idr_bytes.size(), pkt), DemuxStatus::kOk);
    const auto r1 = cache.push(pkt);
    EXPECT_TRUE(r1.became_ready);
    ASSERT_EQ(demuxer.demux_video(40, 1, p_bytes.data(), p_bytes.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_TRUE(cache.completed_gop().empty());
    EXPECT_EQ(cache.current_gop().packets.size(), 2u);

    // GOP 2: IDR_2 (80ms) + P (120ms) -> GOP 1 sealed as completed_gop
    ASSERT_EQ(demuxer.demux_video(80, 1, idr_bytes.data(), idr_bytes.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_EQ(demuxer.demux_video(120, 1, p_bytes.data(), p_bytes.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_EQ(cache.completed_gop().packets.size(), 2u);
    EXPECT_EQ(cache.completed_gop().start_dts_ms, 0);
    EXPECT_EQ(cache.current_gop().packets.size(), 2u);
    EXPECT_EQ(cache.current_gop().start_dts_ms, 80);

    // GOP 3: IDR_3 (160ms) -> completed_gop replaced with GOP 2
    ASSERT_EQ(demuxer.demux_video(160, 1, idr_bytes.data(), idr_bytes.size(), pkt),
              DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_EQ(cache.completed_gop().start_dts_ms, 80);
    EXPECT_EQ(cache.current_gop().start_dts_ms, 160);
    EXPECT_EQ(cache.current_gop().packets.size(), 1u);

    // Zero-copy check via StreamHub fan-out to 3 subscribers
    StreamHub hub;
    ASSERT_TRUE(hub.on_publish_start("__defaultVhost__/live/zero", 1));
    ASSERT_EQ(hub.on_video_tag("__defaultVhost__/live/zero", 1, 0, vcfg.data(), vcfg.size()),
              DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag("__defaultVhost__/live/zero", 1, 0, idr_bytes.data(),
                               idr_bytes.size()),
              DemuxStatus::kOk);

    std::vector<const PayloadBuffer*> addrs(3, nullptr);
    std::vector<std::uint64_t> sub_ids;
    for (int i = 0; i < 3; ++i) {
        auto res = hub.subscribe(
            "__defaultVhost__/live/zero",
            [&addrs, i](const MediaPacket& p) {
                if (p.kind == PacketKind::kMediaFrame && p.dts_ms == 40) {
                    addrs[i] = p.payload.get();
                }
            });
        ASSERT_EQ(res.status, SubscribeStatus::kSubscribed);
        sub_ids.push_back(res.subscriber_id);
    }

    ASSERT_EQ(hub.on_video_tag("__defaultVhost__/live/zero", 1, 40, p_bytes.data(), p_bytes.size()),
              DemuxStatus::kOk);
    ASSERT_NE(addrs[0], nullptr);
    EXPECT_EQ(addrs[0], addrs[1]);
    EXPECT_EQ(addrs[1], addrs[2]);

    for (auto id : sub_ids) {
        hub.unsubscribe("__defaultVhost__/live/zero", id);
    }
    EXPECT_EQ(hub.subscriber_count("__defaultVhost__/live/zero"), 0u);
}

TEST(MediaStreamHub, AC07MidStreamSnapshotToLiveSeamlessHandoff) {
    StreamHub hub;
    const std::string key = "__defaultVhost__/live/hot";
    ASSERT_TRUE(hub.on_publish_start(key, 1));

    const std::vector<std::uint8_t> meta = {0x02, 0x00, 0x04, 'm', 'e', 't', 'a'};
    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto acfg = make_aac_seq_header_48k_stereo();
    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    const auto pframe = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});
    const auto aframe = make_aac_raw_frame(16);

    ASSERT_EQ(hub.on_metadata_tag(key, 1, 0, meta.data(), meta.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_audio_tag(key, 1, 0, acfg.data(), acfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, idr.data(), idr.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_audio_tag(key, 1, 20, aframe.data(), aframe.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 40, pframe.data(), pframe.size()), DemuxStatus::kOk);

    std::vector<MediaPacket> received;
    auto res = hub.subscribe(key, [&](const MediaPacket& p) { received.push_back(p); });
    ASSERT_EQ(res.status, SubscribeStatus::kSubscribed);
    const std::uint64_t snap_last = res.snapshot_last_sequence;

    // Publish live packets N+1, N+2
    ASSERT_EQ(hub.on_audio_tag(key, 1, 60, aframe.data(), aframe.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 80, pframe.data(), pframe.size()), DemuxStatus::kOk);

    // Expected order: metadata, vcfg, acfg, IDR, audio(20), P(40), live audio(60), live P(80)
    ASSERT_EQ(received.size(), 8u);
    EXPECT_EQ(received[0].kind, PacketKind::kMetadata);
    EXPECT_EQ(received[1].kind, PacketKind::kSequenceHeader);
    EXPECT_EQ(received[1].track, Track::kVideo);
    EXPECT_EQ(received[2].kind, PacketKind::kSequenceHeader);
    EXPECT_EQ(received[2].track, Track::kAudio);
    EXPECT_TRUE(received[3].is_idr);
    EXPECT_EQ(received[5].sequence, snap_last);
    EXPECT_EQ(received[6].sequence, snap_last + 1);
    EXPECT_EQ(received[7].sequence, snap_last + 2);
}

TEST(MediaStreamHub, ACVLC06SnapshotDtsBoundariesAndSingleHandoff) {
    const std::vector<std::int64_t> deltas = {0, 299, 300, 301};
    for (const auto delta : deltas) {
        StreamHub hub;
        const std::string key = "__defaultVhost__/live/delta-" + std::to_string(delta);
        ASSERT_TRUE(hub.on_publish_start(key, 1));

        const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
        const auto acfg = make_aac_seq_header_48k_stereo();
        const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
        const auto pframe = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});
        ASSERT_EQ(hub.on_video_tag(key, 1, 1000, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
        ASSERT_EQ(hub.on_audio_tag(key, 1, 1000, acfg.data(), acfg.size()), DemuxStatus::kOk);
        ASSERT_EQ(hub.on_video_tag(key, 1, 1000, idr.data(), idr.size()), DemuxStatus::kOk);
        ASSERT_EQ(hub.on_video_tag(key, 1, 1000 + static_cast<std::uint32_t>(delta),
                                   pframe.data(), pframe.size()),
                  DemuxStatus::kOk);

        GopSnapshot snapshot;
        std::vector<MediaPacket> live;
        const auto result = hub.subscribe_async(
            key, [](std::uint64_t) {},
            [&](const MediaPacket& packet) { live.push_back(packet); }, {},
            []() {}, std::chrono::milliseconds(1000),
            [&](const GopSnapshot& value) { snapshot = value; });
        ASSERT_EQ(result.status, AsyncSubscribeStatus::kSubscribed);
        ASSERT_EQ(snapshot.packets.size(), 2u);
        EXPECT_EQ(snapshot.packets.back().dts_ms, 1000 + delta);
        EXPECT_TRUE(live.empty());

        ASSERT_EQ(hub.on_video_tag(key, 1, 1000 + static_cast<std::uint32_t>(delta) + 33,
                                   pframe.data(), pframe.size()),
                  DemuxStatus::kOk);
        ASSERT_EQ(live.size(), 1u);
        EXPECT_EQ(live.front().sequence, snapshot.last_sequence + 1);
        hub.unsubscribe(key, result.subscriber_id);
    }
}

TEST(MediaStreamHub, AC08ColdStreamTimedWaitWakeupAndTimeout) {
    StreamHub hub;
    const std::string key = "__defaultVhost__/live/cold";
    ASSERT_TRUE(hub.on_publish_start(key, 1));

    // 1. Timeout when no config / IDR arrives
    auto timed_out = hub.subscribe(
        key, [](const MediaPacket&) {}, {}, std::chrono::milliseconds(40));
    EXPECT_EQ(timed_out.status, SubscribeStatus::kTimeout);
    EXPECT_EQ(hub.subscriber_count(key), 0u);

    // 2. Wake up immediately once config + IDR arrive before timeout
    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    std::vector<MediaPacket> received;
    std::mutex rx_mutex;
    SubscribeResult sub_res;

    std::thread waiter([&]() {
        sub_res = hub.subscribe(
            key,
            [&](const MediaPacket& p) {
                std::lock_guard<std::mutex> lock(rx_mutex);
                received.push_back(p);
            },
            {}, std::chrono::milliseconds(2000));
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, idr.data(), idr.size()), DemuxStatus::kOk);

    waiter.join();
    EXPECT_EQ(sub_res.status, SubscribeStatus::kSubscribed);
    ASSERT_EQ(received.size(), 2u);
    EXPECT_EQ(received[0].kind, PacketKind::kSequenceHeader);
    EXPECT_TRUE(received[1].is_idr);
}

TEST(MediaGopCache, AC09CacheByteAndDurationLimits) {
    GopCacheConfig cfg;
    cfg.max_bytes = 200;
    cfg.max_duration_ms = 500;
    GopCache cache(cfg);

    MediaDemuxer demuxer;
    MediaPacket pkt;
    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    ASSERT_EQ(demuxer.demux_video(0, 1, vcfg.data(), vcfg.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);

    const std::vector<std::uint8_t> idr_nalu(60, 0x01);
    auto idr_nalu_mut = idr_nalu;
    idr_nalu_mut[0] = 0x65;
    const auto idr_tag = make_avc_nalu_tag(true, 0, {idr_nalu_mut});  // ~69 bytes

    std::vector<std::uint8_t> p_nalu(60, 0x02);
    p_nalu[0] = 0x41;
    const auto p_tag = make_avc_nalu_tag(false, 0, {p_nalu});  // ~69 bytes

    // GOP 1 (~138 bytes, 0..100ms)
    ASSERT_EQ(demuxer.demux_video(0, 1, idr_tag.data(), idr_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_EQ(demuxer.demux_video(100, 1, p_tag.data(), p_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);

    // GOP 2 starts -> total ~207 > 200 -> completed GOP 1 evicted first, GOP 2 remains valid!
    ASSERT_EQ(demuxer.demux_video(200, 1, idr_tag.data(), idr_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_TRUE(cache.completed_gop().empty());
    EXPECT_TRUE(cache.is_ready());
    EXPECT_EQ(cache.current_gop().packets.size(), 1u);

    // Push more P frames until current GOP itself exceeds 200 bytes -> whole current GOP dropped
    ASSERT_EQ(demuxer.demux_video(300, 1, p_tag.data(), p_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_TRUE(cache.is_ready());
    ASSERT_EQ(demuxer.demux_video(400, 1, p_tag.data(), p_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_FALSE(cache.is_ready());
    EXPECT_TRUE(cache.current_gop().empty());

    // Next IDR restores ready state; then exceed max_duration_ms (500ms) -> whole current GOP dropped
    ASSERT_EQ(demuxer.demux_video(500, 1, idr_tag.data(), idr_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_TRUE(cache.is_ready());
    ASSERT_EQ(demuxer.demux_video(1100, 1, p_tag.data(), p_tag.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    EXPECT_FALSE(cache.is_ready());
    EXPECT_TRUE(cache.current_gop().empty());
}

TEST(MediaStreamHub, AC10ConfigSwitchDiscontinuityRepublishAndOldGenIsolation) {
    GopCache cache;
    MediaDemuxer demuxer;
    MediaPacket pkt;

    const auto vcfg1 = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto vcfg2 = make_avc_seq_header({0x67, 0x64, 0x00, 0x28}, {0x68, 0xEB, 0xE3});
    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    const auto pframe = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});

    ASSERT_EQ(demuxer.demux_video(0, 1, vcfg1.data(), vcfg1.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_EQ(demuxer.demux_video(100, 1, idr.data(), idr.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_TRUE(cache.is_ready());

    // 1. Config change invalidates old GOP cache
    ASSERT_EQ(demuxer.demux_video(0, 1, vcfg2.data(), vcfg2.size(), pkt), DemuxStatus::kOk);
    const auto cfg_res = cache.push(pkt);
    EXPECT_TRUE(cfg_res.cache_invalidated);
    EXPECT_FALSE(cache.is_ready());

    // Restore with new IDR
    ASSERT_EQ(demuxer.demux_video(200, 1, idr.data(), idr.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_TRUE(cache.is_ready());

    // 1b. Audio running ahead of video must not invalidate the current video GOP.
    const auto a_cfg = make_aac_seq_header_48k_stereo();
    const auto a_raw = make_aac_raw_frame();
    ASSERT_EQ(demuxer.demux_audio(0, 1, a_cfg.data(), a_cfg.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    for (std::uint32_t ats = 100; ats <= 600; ats += 20) {
        ASSERT_EQ(demuxer.demux_audio(ats, 1, a_raw.data(), a_raw.size(), pkt), DemuxStatus::kOk);
        EXPECT_FALSE(cache.push(pkt).cache_invalidated);
    }
    EXPECT_TRUE(cache.is_ready());
    ASSERT_EQ(demuxer.demux_video(210, 1, pframe.data(), pframe.size(), pkt), DemuxStatus::kOk);
    EXPECT_FALSE(cache.push(pkt).cache_invalidated);
    EXPECT_TRUE(cache.is_ready());

    // 2. Timeline rollback invalidates GOP cache
    ASSERT_EQ(demuxer.demux_video(190, 1, pframe.data(), pframe.size(), pkt), DemuxStatus::kOk);
    const auto rb_res = cache.push(pkt);
    EXPECT_TRUE(rb_res.cache_invalidated);
    EXPECT_FALSE(cache.is_ready());

    // Restore then huge forward jump (> 10000 ms) invalidates GOP cache
    ASSERT_EQ(demuxer.demux_video(200, 1, idr.data(), idr.size(), pkt), DemuxStatus::kOk);
    cache.push(pkt);
    ASSERT_TRUE(cache.is_ready());
    ASSERT_EQ(demuxer.demux_video(20000, 1, pframe.data(), pframe.size(), pkt), DemuxStatus::kOk);
    const auto gap_res = cache.push(pkt);
    EXPECT_TRUE(gap_res.cache_invalidated);
    EXPECT_FALSE(cache.is_ready());

    // 3. Republish with G2 and stale G1 writes / stop ignored
    StreamHub hub;
    const std::string key = "__defaultVhost__/live/gen";
    ASSERT_TRUE(hub.on_publish_start(key, 1));
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, vcfg1.data(), vcfg1.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, idr.data(), idr.size()), DemuxStatus::kOk);
    EXPECT_TRUE(hub.is_stream_ready(key));

    ASSERT_TRUE(hub.on_publish_stop(key, 1));
    EXPECT_FALSE(hub.is_stream_ready(key));

    ASSERT_TRUE(hub.on_publish_start(key, 2));
    ASSERT_EQ(hub.on_video_tag(key, 2, 0, vcfg2.data(), vcfg2.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 2, 0, idr.data(), idr.size()), DemuxStatus::kOk);
    EXPECT_TRUE(hub.is_stream_ready(key));

    // Late G1 media write and G1 stop must be ignored
    EXPECT_EQ(hub.on_video_tag(key, 1, 500, pframe.data(), pframe.size()), DemuxStatus::kIgnored);
    EXPECT_FALSE(hub.on_publish_stop(key, 1));
    EXPECT_TRUE(hub.is_stream_ready(key));
}

TEST(MediaRtmpBridge, AC11RtmpSessionToStreamHubAndPublishStopNotification) {
    streamrelay::rtmp::PublishRegistry registry;
    StreamHub hub;

    auto media_obs = [&hub](const streamrelay::rtmp::StreamKey& key, std::uint64_t gen,
                            const streamrelay::rtmp::RtmpMessage& msg) {
        const auto* data = reinterpret_cast<const std::uint8_t*>(msg.payload.data());
        if (msg.type_id == streamrelay::rtmp::kMsgVideo) {
            (void)hub.on_video_tag(key.to_string(), gen, msg.timestamp, data, msg.payload.size());
        } else if (msg.type_id == streamrelay::rtmp::kMsgAudio) {
            (void)hub.on_audio_tag(key.to_string(), gen, msg.timestamp, data, msg.payload.size());
        } else if (msg.type_id == streamrelay::rtmp::kMsgDataAmf0) {
            (void)hub.on_metadata_tag(key.to_string(), gen, msg.timestamp, data,
                                      msg.payload.size());
        }
    };
    auto lifecycle_obs = [&hub](const streamrelay::rtmp::StreamKey& key, std::uint64_t gen,
                                bool started) {
        if (started) {
            (void)hub.on_publish_start(key.to_string(), gen);
        } else {
            (void)hub.on_publish_stop(key.to_string(), gen);
        }
    };

    streamrelay::rtmp::RtmpSession session(registry, media_obs, lifecycle_obs);
    MemorySink sink;

    // Simple handshake
    std::string c0c1(1 + 1536, 'A');
    c0c1[0] = 0x03;
    ASSERT_EQ(session.on_data(c0c1, sink), streamrelay::SessionAction::kContinue);
    ASSERT_EQ(sink.output.size(), 1u + 1536u + 1536u);
    const std::string c2 = sink.output.substr(1, 1536);
    ASSERT_EQ(session.on_data(c2, sink), streamrelay::SessionAction::kContinue);

    const auto send_cmd = [&](std::uint32_t csid, std::uint32_t stream_id,
                              const std::string& payload) {
        streamrelay::rtmp::RtmpMessage msg;
        msg.type_id = streamrelay::rtmp::kMsgCommandAmf0;
        msg.stream_id = stream_id;
        msg.payload = payload;
        std::string encoded;
        streamrelay::rtmp::encode_chunk(csid, msg, 128, encoded);
        return session.on_data(encoded, sink);
    };

    // connect
    std::string connect_body;
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_string("connect"),
                                   connect_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_number(1.0), connect_body);
    streamrelay::rtmp::Amf0Value::Properties connect_obj = {
        {"app", streamrelay::rtmp::Amf0Value::make_string("live")},
        {"tcUrl", streamrelay::rtmp::Amf0Value::make_string("rtmp://127.0.0.1:1935/live")},
    };
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_object(connect_obj),
                                   connect_body);
    ASSERT_EQ(send_cmd(3, 0, connect_body), streamrelay::SessionAction::kContinue);

    // createStream
    std::string cs_body;
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_string("createStream"),
                                   cs_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_number(2.0), cs_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_null(), cs_body);
    ASSERT_EQ(send_cmd(3, 0, cs_body), streamrelay::SessionAction::kContinue);

    // publish
    std::string pub_body;
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_string("publish"), pub_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_number(3.0), pub_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_null(), pub_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_string("bridge?token=hide"),
                                   pub_body);
    streamrelay::rtmp::encode_amf0(streamrelay::rtmp::Amf0Value::make_string("live"), pub_body);
    ASSERT_EQ(send_cmd(8, 1, pub_body), streamrelay::SessionAction::kContinue);

    // Send video config + AAC config + IDR via RTMP chunks
    const auto send_media = [&](std::uint32_t csid, std::uint8_t type_id, std::uint32_t ts,
                                const std::vector<std::uint8_t>& bytes) {
        streamrelay::rtmp::RtmpMessage msg;
        msg.type_id = type_id;
        msg.timestamp = ts;
        msg.stream_id = 1;
        msg.payload.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        std::string encoded;
        streamrelay::rtmp::encode_chunk(csid, msg, 128, encoded);
        ASSERT_EQ(session.on_data(encoded, sink), streamrelay::SessionAction::kContinue);
    };

    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto acfg = make_aac_seq_header_48k_stereo();
    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    send_media(6, streamrelay::rtmp::kMsgVideo, 0, vcfg);
    send_media(4, streamrelay::rtmp::kMsgAudio, 0, acfg);
    send_media(6, streamrelay::rtmp::kMsgVideo, 33, idr);

    const std::string key = "__defaultVhost__/live/bridge";
    EXPECT_TRUE(hub.is_stream_ready(key));

    std::vector<MediaPacket> received;
    std::atomic<std::uint64_t> ended_gen{0};
    auto res = hub.subscribe(
        key, [&](const MediaPacket& p) { received.push_back(p); },
        [&](std::uint64_t gen) { ended_gen.store(gen); });
    ASSERT_EQ(res.status, SubscribeStatus::kSubscribed);
    ASSERT_EQ(received.size(), 3u);
    EXPECT_TRUE(received[2].is_idr);

    // Publisher disconnects -> subscriber receives stream-end callback
    session.on_close();
    EXPECT_EQ(ended_gen.load(), 1u);
    EXPECT_FALSE(hub.is_stream_ready(key));
}

TEST(MediaStreamHub, AC12ConcurrentPublishSubscribeUnsubscribeStress) {
    StreamHub hub;
    const std::string key = "__defaultVhost__/live/stress";
    const auto vcfg = make_avc_seq_header({0x67, 0x64, 0x00, 0x1F}, {0x68, 0xEB, 0xE3});
    const auto idr = make_avc_nalu_tag(true, 0, {{0x65, 0x88, 0x01}});
    const auto pframe = make_avc_nalu_tag(false, 0, {{0x41, 0x9A, 0x02}});

    ASSERT_TRUE(hub.on_publish_start(key, 1));
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub.on_video_tag(key, 1, 0, idr.data(), idr.size()), DemuxStatus::kOk);

    std::atomic<bool> stop{false};
    std::atomic<int> order_violations{0};

    std::thread publisher([&]() {
        for (std::uint32_t i = 1; i <= 300; ++i) {
            const auto& frame = (i % 30 == 0) ? idr : pframe;
            (void)hub.on_video_tag(key, 1, i * 33u, frame.data(), frame.size());
        }
        stop.store(true);
    });

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load()) {
                auto last_media_seq = std::make_shared<std::atomic<std::uint64_t>>(0);
                auto res = hub.subscribe(
                    key,
                    [last_media_seq, &order_violations](const MediaPacket& p) {
                        if (p.kind == PacketKind::kMediaFrame) {
                            const std::uint64_t prev =
                                last_media_seq->exchange(p.sequence, std::memory_order_acq_rel);
                            if (prev != 0 && p.sequence != prev + 1) {
                                order_violations.fetch_add(1);
                            }
                        }
                    },
                    {}, std::chrono::milliseconds(200));
                if (res.status == SubscribeStatus::kSubscribed) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    hub.unsubscribe(key, res.subscriber_id);
                }
            }
        });
    }

    publisher.join();
    for (auto& r : readers) {
        r.join();
    }
    EXPECT_EQ(order_violations.load(), 0);
    EXPECT_TRUE(hub.on_publish_stop(key, 1));
}
