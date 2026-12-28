#include "media/codec.hpp"
#include "media/packet.hpp"
#include "media/stream_hub.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/hls/bitstream.hpp"
#include "protocol/hls/hls_manager.hpp"
#include "protocol/hls/ts_muxer.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace streamrelay::hls {
namespace {

std::vector<std::uint8_t> make_avc_seq_header() {
    return {
        0x17, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x64, 0x00, 0x1F, 0xFF,
        0xE1, 0x00, 0x04, 0x67, 0x64, 0x00, 0x1F,
        0x01, 0x00, 0x04, 0x68, 0xEE, 0x3C, 0x80,
    };
}

std::vector<std::uint8_t> make_aac_seq_header() {
    // AAC-LC (2), 48 kHz (idx=3), stereo (2) -> 0x11 0x90
    return {0xAF, 0x00, 0x11, 0x90};
}

std::vector<std::uint8_t> make_avc_frame(bool idr, std::size_t body_bytes, std::uint8_t fill,
                                         std::int32_t cts_ms = 0) {
    std::vector<std::uint8_t> out;
    out.reserve(9 + body_bytes);
    out.push_back(idr ? 0x17 : 0x27);
    out.push_back(0x01);  // AVC NALU
    const std::uint32_t cts_u = static_cast<std::uint32_t>(cts_ms) & 0xFFFFFFu;
    out.push_back(static_cast<std::uint8_t>((cts_u >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((cts_u >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(cts_u & 0xFFu));
    const std::uint32_t nalu_len = static_cast<std::uint32_t>(1 + body_bytes);
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((nalu_len >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(nalu_len & 0xFFu));
    out.push_back(idr ? 0x65 : 0x41);
    out.insert(out.end(), body_bytes, fill);
    return out;
}

std::vector<std::uint8_t> make_aac_frame(std::size_t body_bytes, std::uint8_t fill) {
    std::vector<std::uint8_t> out;
    out.reserve(2 + body_bytes);
    out.push_back(0xAF);
    out.push_back(0x01);
    out.insert(out.end(), body_bytes, fill);
    return out;
}

// Independent MPEG-2 CRC32 verifier (independent implementation for test oracle).
std::uint32_t oracle_crc32(const std::uint8_t* buf, std::size_t len) {
    std::uint32_t reg = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        for (int b = 7; b >= 0; --b) {
            const std::uint32_t in_bit = (buf[i] >> b) & 1u;
            const std::uint32_t top = (reg >> 31) & 1u;
            reg <<= 1;
            if ((top ^ in_bit) != 0u) {
                reg ^= 0x04C11DB7u;
            }
        }
    }
    return reg;
}

std::uint64_t decode_pes_ts(const std::uint8_t* p) {
    const std::uint64_t b0 = (p[0] >> 1) & 0x07u;
    const std::uint64_t b1 = p[1];
    const std::uint64_t b2 = (p[2] >> 1) & 0x7Fu;
    const std::uint64_t b3 = p[3];
    const std::uint64_t b4 = (p[4] >> 1) & 0x7Fu;
    return (b0 << 30) | (b1 << 22) | (b2 << 15) | (b3 << 7) | b4;
}

struct TsValidationResult {
    std::size_t packet_count = 0;
    std::size_t pat_count = 0;
    std::size_t pmt_count = 0;
    std::size_t pcr_count = 0;
    std::size_t rai_count = 0;
    std::vector<std::uint64_t> video_pts;
    std::vector<std::uint64_t> video_dts;
    std::vector<std::uint64_t> audio_pts;
    std::vector<std::uint64_t> pcr_bases;
};

// Strictly validates every 188-byte TS packet, continuity counter per PID, PAT/PMT CRC32,
// PCR, random_access_indicator, and PES PTS/DTS.
void validate_ts_stream(const std::vector<std::uint8_t>& ts, TsValidationResult& out) {
    ASSERT_FALSE(ts.empty());
    ASSERT_EQ(ts.size() % kTsPacketSize, 0u);
    out = TsValidationResult{};

    std::map<std::uint16_t, std::uint8_t> expected_cc;
    for (std::size_t off = 0; off < ts.size(); off += kTsPacketSize) {
        const std::uint8_t* pkt = ts.data() + off;
        ASSERT_EQ(pkt[0], kTsSyncByte);
        const bool pusi = (pkt[1] & 0x40u) != 0u;
        const std::uint16_t pid =
            static_cast<std::uint16_t>(((pkt[1] & 0x1Fu) << 8) | pkt[2]);
        const std::uint8_t afc = (pkt[3] >> 4) & 0x03u;
        const std::uint8_t cc = pkt[3] & 0x0Fu;

        if ((afc & 0x01u) != 0u) {
            auto it = expected_cc.find(pid);
            if (it != expected_cc.end()) {
                ASSERT_EQ(cc, it->second) << "CC mismatch on PID " << pid;
            }
            expected_cc[pid] = static_cast<std::uint8_t>((cc + 1u) & 0x0Fu);
        }

        std::size_t pos = 4;
        if ((afc & 0x02u) != 0u) {
            const std::uint8_t af_len = pkt[pos++];
            ASSERT_LE(pos + af_len, kTsPacketSize);
            if (af_len > 0) {
                const std::uint8_t flags = pkt[pos];
                if ((flags & 0x40u) != 0u) {
                    out.rai_count += 1;
                }
                if ((flags & 0x10u) != 0u) {
                    ASSERT_GE(af_len, 7u);
                    const std::uint8_t* p = pkt + pos + 1;
                    const std::uint64_t base =
                        (static_cast<std::uint64_t>(p[0]) << 25) |
                        (static_cast<std::uint64_t>(p[1]) << 17) |
                        (static_cast<std::uint64_t>(p[2]) << 9) |
                        (static_cast<std::uint64_t>(p[3]) << 1) |
                        ((p[4] >> 7) & 0x01u);
                    out.pcr_bases.push_back(base);
                    out.pcr_count += 1;
                }
            }
            pos += af_len;
        }

        if ((afc & 0x01u) != 0u && pusi) {
            if (pid == kPidPat || pid == kPidPmt) {
                const std::uint8_t pointer = pkt[pos++];
                pos += pointer;
                ASSERT_LT(pos + 3, kTsPacketSize);
                const std::uint16_t sec_len =
                    static_cast<std::uint16_t>(((pkt[pos + 1] & 0x0Fu) << 8) | pkt[pos + 2]);
                ASSERT_LE(pos + 3u + sec_len, kTsPacketSize);
                // MPEG-2 CRC over section including the 4-byte CRC must equal 0!
                EXPECT_EQ(oracle_crc32(pkt + pos, 3u + sec_len), 0u);
                if (pid == kPidPat) {
                    EXPECT_EQ(pkt[pos], 0x00u);
                    out.pat_count += 1;
                } else {
                    EXPECT_EQ(pkt[pos], 0x02u);
                    out.pmt_count += 1;
                }
            } else if (pid == kPidVideo || pid == kPidAudio) {
                ASSERT_LE(pos + 9u, kTsPacketSize);
                ASSERT_EQ(pkt[pos], 0x00u);
                ASSERT_EQ(pkt[pos + 1], 0x00u);
                ASSERT_EQ(pkt[pos + 2], 0x01u);
                const std::uint8_t pts_dts = (pkt[pos + 7] >> 6) & 0x03u;
                if (pid == kPidVideo) {
                    ASSERT_EQ(pkt[pos + 3], 0xE0u);
                    ASSERT_EQ(pts_dts, 0x03u);
                    out.video_pts.push_back(decode_pes_ts(pkt + pos + 9));
                    out.video_dts.push_back(decode_pes_ts(pkt + pos + 14));
                } else {
                    ASSERT_EQ(pkt[pos + 3], 0xC0u);
                    ASSERT_EQ(pts_dts, 0x02u);
                    out.audio_pts.push_back(decode_pes_ts(pkt + pos + 9));
                }
            }
        }
        out.packet_count += 1;
    }
}

class CaptureSink final : public ConnectionSink {
public:
    bool send(std::string_view data) override {
        out.append(data.data(), data.size());
        return true;
    }
    std::string out;
};

TEST(HlsTest, AC01_AvccToAnnexBWithSpsPpsAndSourceImmutable) {
    const auto cfg_raw = make_avc_seq_header();
    media::VideoConfig vcfg;
    ASSERT_TRUE(media::parse_avc_decoder_config(cfg_raw.data(), cfg_raw.size(), vcfg));

    const auto idr = make_avc_frame(true, 16, 0xAA);
    const auto idr_copy = idr;
    std::vector<std::uint8_t> annexb;
    ASSERT_TRUE(convert_avcc_to_annexb(idr.data(), idr.size(), vcfg, true, annexb));
    EXPECT_EQ(idr, idr_copy);  // original shared payload untouched

    // Expect: [00 00 00 01 + SPS(4)] + [00 00 00 01 + PPS(4)] + [00 00 00 01 + IDR(17)]
    ASSERT_EQ(annexb.size(), (4 + 4) + (4 + 4) + (4 + 17));
    EXPECT_EQ(annexb[4], 0x67u);
    EXPECT_EQ(annexb[12], 0x68u);
    EXPECT_EQ(annexb[20], 0x65u);

    // Non-IDR without SPS/PPS injection
    const auto pframe = make_avc_frame(false, 12, 0xBB);
    ASSERT_TRUE(convert_avcc_to_annexb(pframe.data(), pframe.size(), vcfg, false, annexb));
    ASSERT_EQ(annexb.size(), 4u + 13u);
    EXPECT_EQ(annexb[4], 0x41u);

    // Truncated NALU length rejected
    auto bad = pframe;
    bad.resize(bad.size() - 3);
    EXPECT_FALSE(convert_avcc_to_annexb(bad.data(), bad.size(), vcfg, false, annexb));
}

TEST(HlsTest, AC02_AacAdtsHeaderEncoding) {
    const auto acfg_raw = make_aac_seq_header();
    media::AudioConfig acfg;
    ASSERT_TRUE(media::parse_aac_audio_config(acfg_raw.data(), acfg_raw.size(), acfg));
    ASSERT_EQ(acfg.audio_object_type, 2u);
    ASSERT_EQ(acfg.sampling_frequency_index, 3u);  // 48 kHz
    ASSERT_EQ(acfg.channels, 2u);

    const auto aac_frame = make_aac_frame(200, 0x55);
    std::vector<std::uint8_t> adts;
    ASSERT_TRUE(wrap_aac_adts(aac_frame.data(), aac_frame.size(), acfg, adts));
    ASSERT_EQ(adts.size(), 7u + 200u);
    EXPECT_EQ(adts[0], 0xFFu);
    EXPECT_EQ(adts[1] & 0xF0u, 0xF0u);
    EXPECT_EQ((adts[2] >> 6) & 0x03u, 1u);  // profile = aot - 1 = 1 (AAC-LC)
    EXPECT_EQ((adts[2] >> 2) & 0x0Fu, 3u);  // 48 kHz
    const std::uint16_t decoded_len =
        static_cast<std::uint16_t>(((adts[3] & 0x03u) << 11) | (adts[4] << 3) |
                                   ((adts[5] >> 5) & 0x07u));
    EXPECT_EQ(decoded_len, 207u);
}

TEST(HlsTest, AC03_AC04_TsMuxerPatPmtCrc32PesPcrAndContinuity) {
    TsMuxer muxer;
    muxer.start_segment();
    muxer.write_pat_pmt();

    // Write large IDR spanning > 20 TS packets (forces continuity counter wrap 0..15 -> 0..).
    std::vector<std::uint8_t> idr_annexb(4000, 0x11);
    idr_annexb[0] = 0x00;
    idr_annexb[1] = 0x00;
    idr_annexb[2] = 0x00;
    idr_annexb[3] = 0x01;
    idr_annexb[4] = 0x65;
    muxer.write_video(idr_annexb.data(), idr_annexb.size(), /*pts_ms=*/1080, /*dts_ms=*/1000, true);

    std::vector<std::uint8_t> aac_adts(300, 0x22);
    muxer.write_audio(aac_adts.data(), aac_adts.size(), /*pts_ms=*/1020);

    const auto seg = muxer.take_segment();
    TsValidationResult vr;
    validate_ts_stream(seg, vr);
    EXPECT_GE(vr.packet_count, 24u);
    EXPECT_EQ(vr.pat_count, 1u);
    EXPECT_EQ(vr.pmt_count, 1u);
    EXPECT_EQ(vr.pcr_count, 1u);
    EXPECT_EQ(vr.rai_count, 1u);
    ASSERT_EQ(vr.video_pts.size(), 1u);
    ASSERT_EQ(vr.video_dts.size(), 1u);
    EXPECT_EQ(vr.video_pts[0], 1080ULL * 90ULL);
    EXPECT_EQ(vr.video_dts[0], 1000ULL * 90ULL);
    EXPECT_EQ(vr.pcr_bases[0], 1000ULL * 90ULL);
    ASSERT_EQ(vr.audio_pts.size(), 1u);
    EXPECT_EQ(vr.audio_pts[0], 1020ULL * 90ULL);
}

TEST(HlsTest, StoppedReleaseRechecksGenerationAndPreservesOutstandingReaderAC7) {
    HlsManager mgr;
    const std::string key = "v/live/isolated";
    const auto cfg = make_avc_seq_header();
    const auto idr = make_avc_frame(true, 1024, 0x12);
    auto publish = [&](unsigned generation) {
        mgr.on_publish_start(key, generation);
        ASSERT_EQ(mgr.on_video_tag(key, generation, 0, cfg.data(), cfg.size()), media::DemuxStatus::kOk);
        for (unsigned t : {0u, 2100u})
            ASSERT_EQ(mgr.on_video_tag(key, generation, t, idr.data(), idr.size()), media::DemuxStatus::kOk);
    };
    publish(1);
    auto in_flight = mgr.get_segment(key, 1);
    ASSERT_TRUE(in_flight);
    const auto original = *in_flight;
    const auto all = [](const std::string&) { return true; };
    EXPECT_EQ(mgr.release_stopped_if(all), 0u);
    mgr.on_publish_stop(key, 1);
    EXPECT_EQ(mgr.release_stopped_if([](const std::string&) { return false; }), 0u);
    // Republish while authorizations are being checked outside the HLS lock.
    EXPECT_EQ(mgr.release_stopped_if([&](const std::string&) {
        publish(2);
        mgr.on_publish_stop(key, 2);
        return true;
    }), 0u);
    EXPECT_TRUE(mgr.get_playlist(key));
    EXPECT_EQ(mgr.release_stopped_if(all), 1u);
    EXPECT_EQ(mgr.release_stopped_if(all), 0u);
    EXPECT_FALSE(mgr.get_segment(key, 1));
    EXPECT_FALSE(mgr.get_playlist(key));
    EXPECT_EQ(*in_flight, original);
    publish(3);
    ASSERT_TRUE(mgr.get_playlist(key));
    EXPECT_NE(mgr.get_playlist(key)->find("#EXT-X-DISCONTINUITY"), std::string::npos);
    EXPECT_GT(mgr.stream_stats(key)->current_media_sequence, 1u);
    EXPECT_FALSE(mgr.get_segment(key, 1));
}

TEST(HlsTest, AC05_AC06_IdrSegmentationSlidingWindowAndGraceRetention) {
    HlsConfig cfg;
    cfg.target_duration_ms = 2000;
    cfg.window_size = 3;
    cfg.grace_segments = 2;
    HlsManager mgr(cfg);

    const std::string key = "__defaultVhost__/live/demo";
    mgr.on_publish_start(key, 1);
    const auto vcfg = make_avc_seq_header();
    const auto acfg = make_aac_seq_header();
    ASSERT_EQ(mgr.on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), media::DemuxStatus::kOk);
    ASSERT_EQ(mgr.on_audio_tag(key, 1, 0, acfg.data(), acfg.size()), media::DemuxStatus::kOk);

    // Push 8 GOPs (each 2000 ms) -> seals 7 complete segments; window holds [5,6,7], grace holds [3,4],
    // while [1,2] are evicted from lookup map.
    std::shared_ptr<const std::vector<std::uint8_t>> in_flight_seg1;
    for (int g = 0; g < 8; ++g) {
        const std::uint32_t base_ts = static_cast<std::uint32_t>(g * 2000);
        const auto idr = make_avc_frame(true, 1024, static_cast<std::uint8_t>(g + 1));
        ASSERT_EQ(mgr.on_video_tag(key, 1, base_ts, idr.data(), idr.size()),
                  media::DemuxStatus::kOk);
        const auto aud = make_aac_frame(128, 0x33);
        ASSERT_EQ(mgr.on_audio_tag(key, 1, base_ts + 20, aud.data(), aud.size()),
                  media::DemuxStatus::kOk);
        const auto p = make_avc_frame(false, 512, 0x44);
        ASSERT_EQ(mgr.on_video_tag(key, 1, base_ts + 1000, p.data(), p.size()),
                  media::DemuxStatus::kOk);
        if (g == 1) {
            // Grab in-flight reference to segment #1 right after it is published.
            in_flight_seg1 = mgr.get_segment(key, 1);
            ASSERT_NE(in_flight_seg1, nullptr);
        }
    }

    const auto m3u8 = mgr.get_playlist(key, "demo/");
    ASSERT_TRUE(m3u8.has_value());
    EXPECT_NE(m3u8->find("#EXTM3U\n"), std::string::npos);
    EXPECT_NE(m3u8->find("#EXT-X-VERSION:3\n"), std::string::npos);
    EXPECT_NE(m3u8->find("#EXT-X-TARGETDURATION:2\n"), std::string::npos);
    EXPECT_NE(m3u8->find("#EXT-X-MEDIA-SEQUENCE:5\n"), std::string::npos);
    EXPECT_NE(m3u8->find("demo/5.ts\n"), std::string::npos);
    EXPECT_NE(m3u8->find("demo/7.ts\n"), std::string::npos);
    EXPECT_EQ(m3u8->find("demo/4.ts\n"), std::string::npos);

    // Grace segments 3 & 4 remain downloadable; 1 & 2 return nullptr.
    EXPECT_NE(mgr.get_segment(key, 3), nullptr);
    EXPECT_NE(mgr.get_segment(key, 4), nullptr);
    EXPECT_EQ(mgr.get_segment(key, 1), nullptr);
    EXPECT_EQ(mgr.get_segment(key, 2), nullptr);

    // Existing in-flight reference to segment #1 remains completely intact and valid TS!
    TsValidationResult vr;
    validate_ts_stream(*in_flight_seg1, vr);
    EXPECT_EQ(vr.pat_count, 1u);
    EXPECT_EQ(vr.pmt_count, 1u);
}

TEST(HlsTest, AC07_AC08_OversizeDiscardAndRepublishDiscontinuity) {
    HlsConfig cfg;
    cfg.target_duration_ms = 2000;
    cfg.max_segment_bytes = 8u * 1024u;  // small cap to trigger oversize discard
    HlsManager mgr(cfg);

    const std::string key = "__defaultVhost__/live/disc";
    mgr.on_publish_start(key, 1);
    const auto vcfg = make_avc_seq_header();
    ASSERT_EQ(mgr.on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), media::DemuxStatus::kOk);

    // Normal segment #1
    const auto small_idr = make_avc_frame(true, 512, 0x10);
    ASSERT_EQ(mgr.on_video_tag(key, 1, 0, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);
    ASSERT_EQ(mgr.on_video_tag(key, 1, 2000, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);
    ASSERT_NE(mgr.get_segment(key, 1), nullptr);

    // Oversize P-frame exceeds 8 KiB -> segment discarded, next valid IDR carries discontinuity.
    const auto huge_p = make_avc_frame(false, 12000, 0x99);
    ASSERT_EQ(mgr.on_video_tag(key, 1, 2040, huge_p.data(), huge_p.size()),
              media::DemuxStatus::kOk);
    const auto stats_after_drop = mgr.stream_stats(key);
    ASSERT_TRUE(stats_after_drop.has_value());
    EXPECT_EQ(stats_after_drop->discarded_oversize_segments, 1u);

    // Resync on IDR at 4000 and seal at 6000.
    ASSERT_EQ(mgr.on_video_tag(key, 1, 4000, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);
    ASSERT_EQ(mgr.on_video_tag(key, 1, 6000, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);

    const auto m3u8 = mgr.get_playlist(key);
    ASSERT_TRUE(m3u8.has_value());
    EXPECT_NE(m3u8->find("#EXT-X-DISCONTINUITY\n"), std::string::npos);

    // Republish with generation=2: must not mix gen=1 data and must mark discontinuity.
    mgr.on_publish_stop(key, 1);
    mgr.on_publish_start(key, 2);
    ASSERT_EQ(mgr.on_video_tag(key, 2, 0, vcfg.data(), vcfg.size()), media::DemuxStatus::kOk);
    ASSERT_EQ(mgr.on_video_tag(key, 2, 0, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);
    ASSERT_EQ(mgr.on_video_tag(key, 2, 2000, small_idr.data(), small_idr.size()),
              media::DemuxStatus::kOk);

    const auto m3u8_gen2 = mgr.get_playlist(key);
    ASSERT_TRUE(m3u8_gen2.has_value());
    // Count discontinuity markers (at least 2: one from oversize discard, one from gen=2 republish).
    std::size_t disc_count = 0;
    std::size_t pos = 0;
    while ((pos = m3u8_gen2->find("#EXT-X-DISCONTINUITY\n", pos)) != std::string::npos) {
        ++disc_count;
        pos += 20;
    }
    EXPECT_GE(disc_count, 2u);
}

TEST(HlsTest, AC09_UnifiedHttpRoutingPlaylistSegmentAndErrors) {
    auto hub = std::make_shared<media::StreamHub>();
    auto hls = std::make_shared<HlsManager>();

    const std::string key = "__defaultVhost__/live/room";
    hls->on_publish_start(key, 1);
    const auto vcfg = make_avc_seq_header();
    const auto idr = make_avc_frame(true, 512, 0x77);
    ASSERT_EQ(hls->on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), media::DemuxStatus::kOk);
    ASSERT_EQ(hls->on_video_tag(key, 1, 0, idr.data(), idr.size()), media::DemuxStatus::kOk);
    ASSERT_EQ(hls->on_video_tag(key, 1, 2000, idr.data(), idr.size()), media::DemuxStatus::kOk);

    // 1. GET /live/room.m3u8 -> 200 OK with relative "room/1.ts"
    {
        flv::HttpFlvSession session(hub, std::chrono::milliseconds(1000), {}, hls);
        CaptureSink sink;
        EXPECT_EQ(session.on_data("GET /live/room.m3u8 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
                  SessionAction::kClose);
        EXPECT_NE(sink.out.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(sink.out.find("Content-Type: application/vnd.apple.mpegurl\r\n"),
                  std::string::npos);
        EXPECT_NE(sink.out.find("room/1.ts\n"), std::string::npos);
    }

    // 2. GET /live/room/index.m3u8 -> 200 OK with relative "1.ts"
    {
        flv::HttpFlvSession session(hub, std::chrono::milliseconds(1000), {}, hls);
        CaptureSink sink;
        EXPECT_EQ(
            session.on_data("GET /live/room/index.m3u8 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
            SessionAction::kClose);
        EXPECT_NE(sink.out.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(sink.out.find("\n1.ts\n"), std::string::npos);
    }

    // 3. GET /live/room/1.ts -> 200 OK with video/mp2t & valid 188B TS body
    {
        flv::HttpFlvSession session(hub, std::chrono::milliseconds(1000), {}, hls);
        CaptureSink sink;
        EXPECT_EQ(session.on_data("GET /live/room/1.ts HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
                  SessionAction::kClose);
        EXPECT_NE(sink.out.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(sink.out.find("Content-Type: video/mp2t\r\n"), std::string::npos);
        const std::size_t sep = sink.out.find("\r\n\r\n");
        ASSERT_NE(sep, std::string::npos);
        const std::string body = sink.out.substr(sep + 4);
        std::vector<std::uint8_t> ts_bytes(body.begin(), body.end());
        TsValidationResult vr;
        validate_ts_stream(ts_bytes, vr);
        EXPECT_EQ(vr.pat_count, 1u);
        EXPECT_EQ(vr.pmt_count, 1u);
    }

    // 4. Missing segment -> 404; path traversal -> 400
    {
        flv::HttpFlvSession session(hub, std::chrono::milliseconds(1000), {}, hls);
        CaptureSink sink;
        EXPECT_EQ(
            session.on_data("GET /live/room/999.ts HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
            SessionAction::kClose);
        EXPECT_NE(sink.out.find("HTTP/1.1 404 Not Found\r\n"), std::string::npos);
    }
    {
        flv::HttpFlvSession session(hub, std::chrono::milliseconds(1000), {}, hls);
        CaptureSink sink;
        EXPECT_EQ(
            session.on_data("GET /live/../secret.m3u8 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
            SessionAction::kClose);
        EXPECT_NE(sink.out.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
    }
}

}  // namespace
}  // namespace streamrelay::hls
