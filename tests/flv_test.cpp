#include "media/packet.hpp"
#include "media/stream_hub.hpp"
#include "net/session.hpp"
#include "protocol/flv/http_session.hpp"
#include "protocol/flv/muxer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace streamrelay;
using namespace streamrelay::flv;
using namespace streamrelay::media;

std::vector<std::uint8_t> make_avc_seq_header() {
    const std::vector<std::uint8_t> sps = {0x67, 0x64, 0x00, 0x1F};
    const std::vector<std::uint8_t> pps = {0x68, 0xEB, 0xE3};
    std::vector<std::uint8_t> out = {
        0x17, 0x00, 0x00, 0x00, 0x00, 0x01, 0x64, 0x00, 0x1F, 0xFF, 0xE1,
        0x00, static_cast<std::uint8_t>(sps.size()),
    };
    out.insert(out.end(), sps.begin(), sps.end());
    out.push_back(0x01);
    out.push_back(0x00);
    out.push_back(static_cast<std::uint8_t>(pps.size()));
    out.insert(out.end(), pps.begin(), pps.end());
    return out;
}

std::vector<std::uint8_t> make_avc_idr(std::size_t nalu_fill = 8) {
    std::vector<std::uint8_t> nalu = {0x65};
    nalu.insert(nalu.end(), nalu_fill, 0x42);
    const std::uint32_t len = static_cast<std::uint32_t>(nalu.size());
    std::vector<std::uint8_t> out = {
        0x17, 0x01, 0x00, 0x00, 0x00,
        static_cast<std::uint8_t>((len >> 24) & 0xFF),
        static_cast<std::uint8_t>((len >> 16) & 0xFF),
        static_cast<std::uint8_t>((len >> 8) & 0xFF),
        static_cast<std::uint8_t>(len & 0xFF),
    };
    out.insert(out.end(), nalu.begin(), nalu.end());
    return out;
}

std::vector<std::uint8_t> make_aac_seq_header() {
    return {0xAF, 0x00, 0x11, 0x90};
}

class MemorySink final : public ConnectionSink {
public:
    bool send(std::string_view data) override {
        std::lock_guard<std::mutex> lock(mutex);
        output.append(data.data(), data.size());
        return true;
    }
    std::string snapshot() const {
        std::lock_guard<std::mutex> lock(mutex);
        return output;
    }
    mutable std::mutex mutex;
    std::string output;
};

SessionContext make_memory_context(MemorySink& sink, std::atomic<bool>& closed_flag) {
    SessionContext ctx;
    ctx.connection_id = 1;
    ctx.post = [&sink, &closed_flag](std::string data, bool close_after) {
        if (!data.empty()) {
            (void)sink.send(data);
        }
        if (close_after) {
            closed_flag.store(true);
        }
        return true;
    };
    ctx.close = [&closed_flag]() { closed_flag.store(true); };
    return ctx;
}

}  // namespace

TEST(FlvMuxer, AC01FlvHeaderAndTagsWithExtendedTimestamp) {
    std::string header;
    encode_flv_header(header);
    const std::string expected_header =
        std::string({'F', 'L', 'V', 0x01, 0x05, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00});
    EXPECT_EQ(header, expected_header);

    // Video tag with extended 32-bit timestamp 0x01020304
    MediaPacket video;
    video.track = Track::kVideo;
    video.codec = Codec::kH264;
    video.kind = PacketKind::kMediaFrame;
    video.dts_ms = 0x01020304;
    video.payload = std::make_shared<PayloadBuffer>(PayloadBuffer{0x17, 0x01, 0x00, 0x00, 0x00});

    std::string out;
    ASSERT_TRUE(encode_flv_tag(video, out));
    // 11-byte header + 5-byte payload + 4-byte PreviousTagSize = 20 bytes
    ASSERT_EQ(out.size(), 20u);
    EXPECT_EQ(static_cast<std::uint8_t>(out[0]), 9);     // TagType = Video
    EXPECT_EQ(static_cast<std::uint8_t>(out[1]), 0x00);  // DataSize = 5
    EXPECT_EQ(static_cast<std::uint8_t>(out[2]), 0x00);
    EXPECT_EQ(static_cast<std::uint8_t>(out[3]), 0x05);
    EXPECT_EQ(static_cast<std::uint8_t>(out[4]), 0x02);  // Timestamp[23:16]
    EXPECT_EQ(static_cast<std::uint8_t>(out[5]), 0x03);  // Timestamp[15:8]
    EXPECT_EQ(static_cast<std::uint8_t>(out[6]), 0x04);  // Timestamp[7:0]
    EXPECT_EQ(static_cast<std::uint8_t>(out[7]), 0x01);  // TimestampExtended[31:24]
    EXPECT_EQ(static_cast<std::uint8_t>(out[8]), 0x00);  // StreamID = 0
    EXPECT_EQ(static_cast<std::uint8_t>(out[9]), 0x00);
    EXPECT_EQ(static_cast<std::uint8_t>(out[10]), 0x00);
    EXPECT_EQ(static_cast<std::uint8_t>(out[16]), 0x00);  // PreviousTagSize = 16
    EXPECT_EQ(static_cast<std::uint8_t>(out[17]), 0x00);
    EXPECT_EQ(static_cast<std::uint8_t>(out[18]), 0x00);
    EXPECT_EQ(static_cast<std::uint8_t>(out[19]), 16);

    // Script tag (18) and Audio tag (8)
    MediaPacket script;
    script.track = Track::kData;
    script.payload = std::make_shared<PayloadBuffer>(PayloadBuffer{0x02, 0x00, 0x00});
    out.clear();
    ASSERT_TRUE(encode_flv_tag(script, out));
    EXPECT_EQ(static_cast<std::uint8_t>(out[0]), 18);

    MediaPacket audio;
    audio.track = Track::kAudio;
    audio.payload = std::make_shared<PayloadBuffer>(PayloadBuffer{0xAF, 0x01, 0x99});
    out.clear();
    ASSERT_TRUE(encode_flv_tag(audio, out));
    EXPECT_EQ(static_cast<std::uint8_t>(out[0]), 8);
}

TEST(FlvMuxer, AC02HttpChunkedEncodingAndHeaders) {
    const std::string headers = build_http_flv_response_headers();
    EXPECT_NE(headers.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(headers.find("Content-Type: video/x-flv\r\n"), std::string::npos);
    EXPECT_NE(headers.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
    EXPECT_NE(headers.find("Access-Control-Allow-Origin: *\r\n"), std::string::npos);

    std::string chunk;
    encode_http_chunk("0123456789abcdef", chunk);  // 16 bytes = 0x10
    EXPECT_EQ(chunk, "10\r\n0123456789abcdef\r\n");
    EXPECT_EQ(http_chunk_terminator(), "0\r\n\r\n");
}

namespace {

// Appends an AMF0 short string marker (0x02), big-endian u16 length and bytes.
void append_amf0_string(std::string_view text, PayloadBuffer& out) {
    out.push_back(0x02);
    out.push_back(static_cast<std::uint8_t>((text.size() >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(text.size() & 0xFFu));
    out.insert(out.end(), text.begin(), text.end());
}

// onMetaData ECMA array with one key "width" = 1280.0 (IEEE-754 0x4094000000000000).
PayloadBuffer make_on_metadata_body() {
    PayloadBuffer out;
    append_amf0_string("onMetaData", out);
    const PayloadBuffer array = {
        0x08, 0x00, 0x00, 0x00, 0x01,
        0x00, 0x05, 'w', 'i', 'd', 't', 'h',
        0x00, 0x40, 0x94, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x09,
    };
    out.insert(out.end(), array.begin(), array.end());
    return out;
}

std::string expected_script_tag(const PayloadBuffer& body) {
    const auto size = static_cast<std::uint32_t>(body.size());
    std::string out;
    out.push_back(0x12);
    out.push_back(static_cast<char>((size >> 16) & 0xFFu));
    out.push_back(static_cast<char>((size >> 8) & 0xFFu));
    out.push_back(static_cast<char>(size & 0xFFu));
    out.append(7, '\0');  // Timestamp 0 + extended 0 + StreamID 0
    out.append(reinterpret_cast<const char*>(body.data()), body.size());
    const std::uint32_t prev = 11u + size;
    out.push_back(static_cast<char>((prev >> 24) & 0xFFu));
    out.push_back(static_cast<char>((prev >> 16) & 0xFFu));
    out.push_back(static_cast<char>((prev >> 8) & 0xFFu));
    out.push_back(static_cast<char>(prev & 0xFFu));
    return out;
}

MediaPacket make_script_packet(PayloadBuffer payload) {
    MediaPacket script;
    script.track = Track::kData;
    script.codec = Codec::kMetadata;
    script.kind = PacketKind::kMetadata;
    script.dts_ms = 0;
    script.payload = std::make_shared<PayloadBuffer>(std::move(payload));
    return script;
}

}  // namespace

TEST(FlvMuxer, M15AC01ScriptTagStripsSetDataFrame) {
    PayloadBuffer raw;
    append_amf0_string("@setDataFrame", raw);
    const PayloadBuffer body = make_on_metadata_body();
    raw.insert(raw.end(), body.begin(), body.end());
    const PayloadBuffer original = raw;
    const MediaPacket script = make_script_packet(raw);

    std::string out;
    ASSERT_TRUE(encode_flv_tag(script, out));
    EXPECT_EQ(out, expected_script_tag(body));
    EXPECT_EQ(*script.payload, original);
}

TEST(FlvMuxer, M15AC02ScriptTagWithoutPrefixUnchanged) {
    PayloadBuffer truncated = {0x02, 0x00, 0x0D, '@', 's', 'e', 't'};
    PayloadBuffer other_name;
    append_amf0_string("@setOtherData", other_name);  // 13 bytes, not @setDataFrame
    other_name.push_back(0x05);                        // AMF0 null
    const std::vector<PayloadBuffer> samples = {make_on_metadata_body(), truncated, other_name};

    for (const auto& sample : samples) {
        std::string out;
        ASSERT_TRUE(encode_flv_tag(make_script_packet(sample), out));
        EXPECT_EQ(out, expected_script_tag(sample));
    }
}

TEST(FlvHttpParser, AC03AC04SegmentedParsingStreamKeyAndErrorRejection) {
    HttpRequestParser parser;
    HttpRequest req;
    const std::string raw =
        "GET /live/demo.flv?token=abc HTTP/1.1\r\n"
        "Host: 127.0.0.1:8080\r\n"
        "Connection: keep-alive\r\n\r\n";

    // Byte-by-byte feeding
    for (std::size_t i = 0; i + 1 < raw.size(); ++i) {
        EXPECT_EQ(parser.feed(std::string_view(raw.data() + i, 1), req),
                  HttpParseStatus::kNeedMore);
    }
    EXPECT_EQ(parser.feed(std::string_view(raw.data() + raw.size() - 1, 1), req),
              HttpParseStatus::kOk);
    EXPECT_EQ(req.method, "GET");
    EXPECT_EQ(req.target, "/live/demo.flv?token=abc");
    EXPECT_EQ(req.host, "127.0.0.1:8080");

    std::string key1, key2;
    ASSERT_TRUE(normalize_http_stream_key("127.0.0.1:8080", "/live/demo.flv?token=abc", key1));
    ASSERT_TRUE(normalize_http_stream_key("127.0.0.1", "/live/demo", key2));
    EXPECT_EQ(key1, "__defaultVhost__/live/demo");
    EXPECT_EQ(key1, key2);

    // Path traversal rejected
    std::string bad_key;
    EXPECT_FALSE(normalize_http_stream_key("127.0.0.1", "/live/../secret.flv", bad_key));

    // Oversized header (> 8 KiB) rejected
    HttpRequestParser big_parser;
    std::string huge = "GET /live/demo.flv HTTP/1.1\r\nX-Big: ";
    huge.append(kMaxHttpHeaderBytes + 64, 'a');
    huge.append("\r\n\r\n");
    EXPECT_EQ(big_parser.feed(huge, req), HttpParseStatus::kError);
}

TEST(FlvHttpSession, AccessAC04RejectsUntrackedViewerBeforeRelay) {
    auto grants = std::make_shared<access::GrantStore>();
    const auto key = "__defaultVhost__/live/demo";
    ASSERT_TRUE(grants->register_grant("watch", key, access::Purpose::kWatch, INT64_MAX));
    auto hub = std::make_shared<StreamHub>();
    ASSERT_TRUE(hub->on_publish_start(key, 1));
    int relay_calls = 0;
    EdgeRelayHooks hooks;
    hooks.acquire_flv = [&](const std::string&) { ++relay_calls; return true; };
    hooks.touch_hls = hooks.acquire_flv;
    for (const auto* path : {"demo.flv", "demo.m3u8", "demo/1.ts"}) {
        SCOPED_TRACE(path);
        HttpFlvSession session(hub, std::chrono::seconds(5), {}, {}, hooks, grants);
        SessionContext ctx;
        ctx.connection_id = 1;  // No usable close task: the connection cannot be revoked.
        session.on_open(ctx);
        MemorySink sink;
        const auto request = std::string("GET /live/") + path +
            "?token=watch HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        EXPECT_EQ(session.on_data(request, sink), SessionAction::kClose);
        EXPECT_EQ(sink.snapshot().find("HTTP/1.1 403 Forbidden"), 0U);
        EXPECT_EQ(hub->subscriber_count(key), 0U);
        EXPECT_EQ(relay_calls, 0);
    }
}

TEST(FlvHttpSession, AC04Options404AndBadMethod) {
    auto hub = std::make_shared<StreamHub>();

    // OPTIONS preflight
    {
        HttpFlvSession session(hub);
        MemorySink sink;
        std::atomic<bool> closed{false};
        session.on_open(make_memory_context(sink, closed));
        EXPECT_EQ(session.on_data("OPTIONS /live/demo.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
                                  sink),
                  SessionAction::kClose);
        EXPECT_NE(sink.snapshot().find("204 No Content"), std::string::npos);
    }

    // POST -> 405
    {
        HttpFlvSession session(hub);
        MemorySink sink;
        std::atomic<bool> closed{false};
        session.on_open(make_memory_context(sink, closed));
        EXPECT_EQ(session.on_data("POST /live/demo.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
                  SessionAction::kClose);
        EXPECT_NE(sink.snapshot().find("405 Method Not Allowed"), std::string::npos);
    }

    // Missing stream -> 404
    {
        HttpFlvSession session(hub);
        MemorySink sink;
        std::atomic<bool> closed{false};
        session.on_open(make_memory_context(sink, closed));
        EXPECT_EQ(session.on_data("GET /live/missing.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
                                  sink),
                  SessionAction::kClose);
        EXPECT_NE(sink.snapshot().find("404 Not Found"), std::string::npos);
    }
}

TEST(FlvHttpSession, AC05AC09HotStreamPlaybackAndCleanEndTerminator) {
    auto hub = std::make_shared<StreamHub>();
    const std::string key = "__defaultVhost__/live/demo";
    ASSERT_TRUE(hub->on_publish_start(key, 1));
    const auto vcfg = make_avc_seq_header();
    const auto acfg = make_aac_seq_header();
    const auto idr = make_avc_idr(12);
    ASSERT_EQ(hub->on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub->on_audio_tag(key, 1, 0, acfg.data(), acfg.size()), DemuxStatus::kOk);
    ASSERT_EQ(hub->on_video_tag(key, 1, 40, idr.data(), idr.size()), DemuxStatus::kOk);

    HttpFlvSession session(hub);
    MemorySink sink;
    std::atomic<bool> closed{false};
    session.on_open(make_memory_context(sink, closed));
    ASSERT_EQ(session.on_data("GET /live/demo.flv HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n\r\n", sink),
              SessionAction::kContinue);
    EXPECT_TRUE(session.exempt_idle_timeout());

    const std::string data = sink.snapshot();
    EXPECT_NE(data.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(data.find("FLV\x01\x05"), std::string::npos);

    // Stream ends -> sends chunked terminator 0\r\n\r\n and signals close
    ASSERT_TRUE(hub->on_publish_stop(key, 1));
    EXPECT_TRUE(closed.load());
    const std::string final_data = sink.snapshot();
    EXPECT_GE(final_data.size(), 5u);
    EXPECT_EQ(final_data.substr(final_data.size() - 5), "0\r\n\r\n");
}

TEST(FlvHttpSession, AC06ColdStreamNonBlockingWaitWakeupAndTimeout504) {
    auto hub = std::make_shared<StreamHub>();
    const std::string key = "__defaultVhost__/live/cold";
    ASSERT_TRUE(hub->on_publish_start(key, 1));

    // 1. Timeout -> 504 Gateway Timeout via sweep_expired_waiters()
    {
        HttpFlvSession session(hub, std::chrono::milliseconds(30));
        MemorySink sink;
        std::atomic<bool> closed{false};
        session.on_open(make_memory_context(sink, closed));
        ASSERT_EQ(session.on_data("GET /live/cold.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
                  SessionAction::kContinue);
        EXPECT_EQ(hub->waiter_count(key), 1u);
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        EXPECT_EQ(hub->sweep_expired_waiters(), 1u);
        EXPECT_TRUE(closed.load());
        EXPECT_NE(sink.snapshot().find("504 Gateway Timeout"), std::string::npos);
        EXPECT_EQ(hub->waiter_count(key), 0u);
    }

    // 2. Wakeup once config + IDR arrive before deadline
    {
        HttpFlvSession session(hub, std::chrono::milliseconds(2000));
        MemorySink sink;
        std::atomic<bool> closed{false};
        session.on_open(make_memory_context(sink, closed));
        ASSERT_EQ(session.on_data("GET /live/cold.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", sink),
                  SessionAction::kContinue);
        EXPECT_EQ(hub->waiter_count(key), 1u);

        const auto vcfg = make_avc_seq_header();
        const auto idr = make_avc_idr(8);
        ASSERT_EQ(hub->on_video_tag(key, 1, 0, vcfg.data(), vcfg.size()), DemuxStatus::kOk);
        ASSERT_EQ(hub->on_video_tag(key, 1, 0, idr.data(), idr.size()), DemuxStatus::kOk);
        EXPECT_EQ(hub->waiter_count(key), 0u);
        EXPECT_TRUE(session.exempt_idle_timeout());
        EXPECT_NE(sink.snapshot().find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(sink.snapshot().find("FLV\x01\x05"), std::string::npos);
    }
}
