#include "protocol/rtmp/amf0.hpp"
#include "protocol/rtmp/chunk.hpp"
#include "protocol/rtmp/handshake.hpp"
#include "protocol/rtmp/registry.hpp"
#include "protocol/rtmp/session.hpp"
#include "protocol/rtmp/stream_key.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace streamrelay::rtmp {
namespace {

class MemorySink final : public ConnectionSink {
public:
    bool send(std::string_view data) override {
        bytes.append(data.data(), data.size());
        return true;
    }
    std::string bytes;
};

std::string make_c1(std::uint8_t seed) {
    std::string c1(kHandshakePacketSize, '\0');
    for (std::size_t i = 0; i < c1.size(); ++i) {
        c1[i] = static_cast<char>((i + seed) & 0xFF);
    }
    return c1;
}

std::string make_command_wire(std::uint32_t csid, std::uint32_t stream_id,
                              const std::vector<Amf0Value>& values,
                              std::uint32_t chunk_size = kDefaultChunkSize) {
    RtmpMessage msg;
    msg.type_id = kMsgCommandAmf0;
    msg.stream_id = stream_id;
    for (const auto& v : values) {
        encode_amf0(v, msg.payload);
    }
    std::string wire;
    encode_chunk(csid, msg, chunk_size, wire);
    return wire;
}

std::vector<RtmpMessage> decode_all(std::string_view wire) {
    std::vector<RtmpMessage> out;
    ChunkDecoder decoder;
    const DecodeStatus status = decoder.feed(wire, [&](RtmpMessage&& msg) {
        out.push_back(std::move(msg));
        return true;
    });
    EXPECT_EQ(status, DecodeStatus::kOk);
    return out;
}

std::string do_handshake(RtmpSession& session, MemorySink& sink, std::uint8_t seed = 7) {
    const std::string c1 = make_c1(seed);
    std::string c0c1;
    c0c1.push_back(static_cast<char>(kRtmpVersion));
    c0c1.append(c1);
    EXPECT_EQ(session.on_data(c0c1, sink), SessionAction::kContinue);
    EXPECT_EQ(sink.bytes.size(), 1u + 2u * kHandshakePacketSize);
    // Client sends C2 echoing S1.
    const std::string c2 = sink.bytes.substr(1, kHandshakePacketSize);
    sink.bytes.clear();
    EXPECT_EQ(session.on_data(c2, sink), SessionAction::kContinue);
    return c1;
}

TEST(RtmpHandshake, AC01ByteByByteAndMerged) {
    const std::string c1 = make_c1(11);
    const std::string c2 = make_c1(22);

    // Byte-by-byte feeding.
    {
        Handshake hs;
        std::string resp;
        std::string full;
        full.push_back(static_cast<char>(kRtmpVersion));
        full.append(c1);
        full.append(c2);
        full.append("TAIL");

        HandshakeStatus status = HandshakeStatus::kNeedMore;
        std::size_t total_consumed = 0;
        for (std::size_t i = 0; i < full.size(); ++i) {
            std::size_t c = 0;
            status = hs.feed(std::string_view(&full[i], 1), resp, c);
            total_consumed += c;
            if (status == HandshakeStatus::kDone) {
                break;
            }
            ASSERT_EQ(status, HandshakeStatus::kNeedMore);
        }
        EXPECT_EQ(status, HandshakeStatus::kDone);
        EXPECT_EQ(total_consumed, 1u + 2u * kHandshakePacketSize);
        ASSERT_EQ(resp.size(), 1u + 2u * kHandshakePacketSize);
        EXPECT_EQ(static_cast<std::uint8_t>(resp[0]), kRtmpVersion);
        EXPECT_EQ(resp.substr(1 + kHandshakePacketSize), c1);
    }

    // Merged feeding with trailing chunk byte preserved.
    {
        Handshake hs;
        std::string resp;
        std::size_t consumed = 0;
        std::string merged;
        merged.push_back(static_cast<char>(kRtmpVersion));
        merged.append(c1);
        merged.append(c2);
        merged.push_back('X');
        EXPECT_EQ(hs.feed(merged, resp, consumed), HandshakeStatus::kDone);
        EXPECT_EQ(consumed, 1u + 2u * kHandshakePacketSize);
        EXPECT_EQ(merged.substr(consumed), "X");
    }
}

TEST(RtmpHandshake, AC02InvalidVersionRejected) {
    Handshake hs;
    std::string resp;
    std::size_t consumed = 0;
    const char bad = 0x06;
    EXPECT_EQ(hs.feed(std::string_view(&bad, 1), resp, consumed), HandshakeStatus::kError);
    EXPECT_TRUE(resp.empty());
}

TEST(RtmpChunk, AC03InterleavedCsidsAndDynamicChunkSize) {
    // Build interleaved chunks across 1-byte csid (4), 2-byte csid (70), and 3-byte csid (350),
    // plus a Set Chunk Size (type 1) to 256 bytes mid-stream.
    std::string wire;

    // Message A on csid=4 (200 bytes, split into 128 + 72).
    RtmpMessage msg_a{1000, kMsgAudio, 1, std::string(200, 'A')};
    std::string wire_a;
    encode_chunk(4, msg_a, 128, wire_a);

    // Message B on csid=70 (2-byte basic header, 160 bytes, split into 128 + 32).
    RtmpMessage msg_b{2000, kMsgVideo, 1, std::string(160, 'B')};
    std::string wire_b;
    encode_chunk(70, msg_b, 128, wire_b);

    // Interleave: first chunk of A (12B hdr + 128B), first chunk of B (13B hdr + 128B),
    // second chunk of A (1B hdr + 72B), second chunk of B (2B hdr + 32B).
    wire.append(wire_a.substr(0, 12 + 128));
    wire.append(wire_b.substr(0, 13 + 128));
    wire.append(wire_a.substr(12 + 128));
    wire.append(wire_b.substr(13 + 128));

    // Set Chunk Size to 256 on csid=2.
    RtmpMessage set_sz{0, kMsgSetChunkSize, 0, std::string("\x00\x00\x01\x00", 4)};
    encode_chunk(2, set_sz, 128, wire);

    // Message C on csid=350 (3-byte basic header, 300 bytes with chunk_size=256).
    RtmpMessage msg_c{3000, kMsgVideo, 1, std::string(300, 'C')};
    encode_chunk(350, msg_c, 256, wire);

    // Feed byte-by-byte to stress fragmentation handling.
    ChunkDecoder decoder;
    std::vector<RtmpMessage> decoded;
    for (char ch : wire) {
        ASSERT_EQ(decoder.feed(std::string_view(&ch, 1), [&](RtmpMessage&& m) {
            decoded.push_back(std::move(m));
            return true;
        }), DecodeStatus::kOk);
    }

    ASSERT_EQ(decoded.size(), 4u);
    EXPECT_EQ(decoded[0].type_id, kMsgAudio);
    EXPECT_EQ(decoded[0].timestamp, 1000u);
    EXPECT_EQ(decoded[0].payload, msg_a.payload);
    EXPECT_EQ(decoded[1].type_id, kMsgVideo);
    EXPECT_EQ(decoded[1].timestamp, 2000u);
    EXPECT_EQ(decoded[1].payload, msg_b.payload);
    EXPECT_EQ(decoded[2].type_id, kMsgSetChunkSize);
    EXPECT_EQ(decoder.in_chunk_size(), 256u);
    EXPECT_EQ(decoded[3].type_id, kMsgVideo);
    EXPECT_EQ(decoded[3].timestamp, 3000u);
    EXPECT_EQ(decoded[3].payload, msg_c.payload);
}

TEST(RtmpChunk, AC04ExtendedTimestampAcrossContinuationChunks) {
    const std::uint32_t big_ts = 0x01020304u;
    RtmpMessage msg{big_ts, kMsgVideo, 1, std::string(300, 'V')};
    std::string wire;
    encode_chunk(6, msg, 128, wire);

    // Verify wire contains 0xFFFFFF in 24-bit header and 4-byte extended timestamp in fmt0 + fmt3.
    ASSERT_GE(wire.size(), 16u);
    EXPECT_EQ(static_cast<std::uint8_t>(wire[1]), 0xFF);
    EXPECT_EQ(static_cast<std::uint8_t>(wire[2]), 0xFF);
    EXPECT_EQ(static_cast<std::uint8_t>(wire[3]), 0xFF);

    const auto decoded = decode_all(wire);
    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(decoded[0].timestamp, big_ts);
    EXPECT_EQ(decoded[0].payload, msg.payload);
}

TEST(RtmpChunk, AC05RejectsInvalidChunkSizeOversizeAndHandlesAbort) {
    // 1. Chunk size 0 rejected.
    {
        ChunkDecoder dec;
        std::string wire;
        encode_chunk(2, RtmpMessage{0, kMsgSetChunkSize, 0, std::string("\x00\x00\x00\x00", 4)},
                     128, wire);
        EXPECT_EQ(dec.feed(wire, {}), DecodeStatus::kError);
    }
    // 2. Chunk size > 65536 rejected.
    {
        ChunkDecoder dec;
        std::string wire;
        encode_chunk(2, RtmpMessage{0, kMsgSetChunkSize, 0, std::string("\x00\x01\x00\x01", 4)},
                     128, wire);
        EXPECT_EQ(dec.feed(wire, {}), DecodeStatus::kError);
    }
    // 3. Control message > 64 KiB rejected before allocation.
    {
        ChunkDecoder dec;
        std::string bad_hdr(12, '\0');
        bad_hdr[0] = 0x03;  // fmt=0, csid=3
        // length = 0x010001 (65537)
        bad_hdr[4] = 0x01;
        bad_hdr[5] = 0x00;
        bad_hdr[6] = 0x01;
        bad_hdr[7] = static_cast<char>(kMsgCommandAmf0);
        EXPECT_EQ(dec.feed(bad_hdr, {}), DecodeStatus::kError);
    }
    // 4. Abort drops only target csid partial payload.
    {
        ChunkDecoder dec;
        std::string wire;
        RtmpMessage partial{10, kMsgAudio, 1, std::string(200, 'X')};
        std::string partial_wire;
        encode_chunk(4, partial, 128, partial_wire);
        // Send only first chunk of csid=4.
        wire.append(partial_wire.substr(0, 12 + 128));
        // Abort csid=4.
        encode_chunk(2, RtmpMessage{0, kMsgAbort, 0, std::string("\x00\x00\x00\x04", 4)},
                     128, wire);
        // Now send a fresh complete message on csid=4.
        RtmpMessage fresh{20, kMsgAudio, 1, "ok"};
        encode_chunk(4, fresh, 128, wire);

        std::vector<RtmpMessage> out;
        ASSERT_EQ(dec.feed(wire, [&](RtmpMessage&& m) {
            out.push_back(std::move(m));
            return true;
        }), DecodeStatus::kOk);
        ASSERT_EQ(out.size(), 2u);
        EXPECT_EQ(out[0].type_id, kMsgAbort);
        EXPECT_EQ(out[1].payload, "ok");
    }
}

TEST(RtmpAmf0, AC06IndependentBytesAndMalformedRejection) {
    // Independent AMF0 bytes: string "connect" + number 1.0 + null.
    const std::string sample("\x02\x00\x07" "connect"
                             "\x00\x3f\xf0\x00\x00\x00\x00\x00\x00"
                             "\x05", 1 + 2 + 7 + 9 + 1);
    std::vector<Amf0Value> values;
    ASSERT_TRUE(decode_amf0(sample, values));
    ASSERT_EQ(values.size(), 3u);
    EXPECT_EQ(values[0].type, Amf0Type::kString);
    EXPECT_EQ(values[0].string, "connect");
    EXPECT_EQ(values[1].type, Amf0Type::kNumber);
    EXPECT_DOUBLE_EQ(values[1].number, 1.0);
    EXPECT_EQ(values[2].type, Amf0Type::kNull);

    // Re-encode and verify byte-exact match.
    std::string reencoded;
    for (const auto& v : values) {
        encode_amf0(v, reencoded);
    }
    EXPECT_EQ(reencoded, sample);

    // Malformed: unknown marker.
    EXPECT_FALSE(decode_amf0(std::string("\x7f", 1), values));
    // Malformed: truncated string.
    EXPECT_FALSE(decode_amf0(std::string("\x02\x00\x05" "abc", 6), values));
    // Malformed: nesting depth > 16.
    std::string deep;
    for (int i = 0; i < 18; ++i) {
        deep.append("\x03\x00\x01" "a", 4);
    }
    deep.push_back('\x05');
    for (int i = 0; i < 18; ++i) {
        deep.append("\x00\x00\x09", 3);
    }
    EXPECT_FALSE(decode_amf0(deep, values));
}

TEST(RtmpStreamKey, AC10NormalizationAndPathRejection) {
    const auto k1 = normalize_stream_key("rtmp://127.0.0.1:1935/live", "live", "test?token=abc");
    const auto k2 = normalize_stream_key("rtmp://127.0.0.1/live/", "", "/test.flv");
    const auto k3 = normalize_stream_key("rtmp://Example.COM:1935/live", "live", "test");
    ASSERT_TRUE(k1.has_value());
    ASSERT_TRUE(k2.has_value());
    ASSERT_TRUE(k3.has_value());
    EXPECT_EQ(*k1, *k2);
    EXPECT_EQ(k1->vhost, kDefaultVhost);
    EXPECT_EQ(k1->app, "live");
    EXPECT_EQ(k1->stream, "test");
    EXPECT_EQ(k3->vhost, "example.com");
    EXPECT_FALSE(*k1 == *k3);

    EXPECT_FALSE(normalize_stream_key("rtmp://127.0.0.1/live", "live", "").has_value());
    EXPECT_FALSE(normalize_stream_key("rtmp://127.0.0.1/live", "live", "../escape").has_value());
    EXPECT_FALSE(normalize_stream_key("rtmp://127.0.0.1/live", "live", "bad\x01name").has_value());
}

TEST(RtmpStreamKey, AC10IpLiteralAndLocalhostMapToDefaultVhost) {
    const char* urls[] = {
        "rtmp://127.0.0.1:1935/live",
        "rtmp://192.168.1.20:1935/live",
        "rtmp://10.0.0.5:8080/live",
        "rtmp://0.0.0.0:1935/live",
        "rtmp://LOCALHOST:1935/live",
        "rtmp://[2001:db8::1]:1935/live",
        "rtmp://[::1]/live",
    };
    for (const char* url : urls) {
        SCOPED_TRACE(url);
        const auto key = normalize_stream_key(url, "", "test");
        ASSERT_TRUE(key.has_value());
        EXPECT_EQ(key->to_string(), "__defaultVhost__/live/test");
    }

    // Non-IP domain names still keep their own vhost.
    const auto domain = normalize_stream_key("rtmp://Sub.Example.COM:1935/live", "", "test");
    ASSERT_TRUE(domain.has_value());
    EXPECT_EQ(domain->vhost, "sub.example.com");
    EXPECT_NE(domain->to_string(), "__defaultVhost__/live/test");

    // Malformed authorities must be rejected, not silently turned into vhosts.
    const char* bad_urls[] = {
        "rtmp://[2001:db8::1/live",
        "rtmp://[2001:db8::1]:abc/live",
        "rtmp://2001:db8::1:1935/live",
        "rtmp://host:abc/live",
        "rtmp://host:99999/live",
        "rtmp://host:port:extra/live",
    };
    for (const char* url : bad_urls) {
        SCOPED_TRACE(url);
        EXPECT_FALSE(normalize_stream_key(url, "", "test").has_value());
    }
}

TEST(RtmpSession, AC07AC08AC09SignalingMediaAndOutOfOrderRejection) {
    PublishRegistry registry;
    std::vector<RtmpMessage> received_media;
    RtmpSession session(registry, [&](const StreamKey&, std::uint64_t, const RtmpMessage& m) {
        received_media.push_back(m);
    });
    MemorySink sink;
    do_handshake(session, sink);

    // Send connect.
    const std::string connect_wire = make_command_wire(
        3, 0,
        {Amf0Value::make_string("connect"), Amf0Value::make_number(1.0),
         Amf0Value::make_object({{"app", Amf0Value::make_string("live")},
                                 {"tcUrl", Amf0Value::make_string("rtmp://127.0.0.1:1935/live")}})});
    ASSERT_EQ(session.on_data(connect_wire, sink), SessionAction::kContinue);
    const auto connect_replies = decode_all(sink.bytes);
    ASSERT_EQ(connect_replies.size(), 4u);
    EXPECT_EQ(connect_replies[0].type_id, kMsgWindowAckSize);
    EXPECT_EQ(connect_replies[1].type_id, kMsgSetPeerBandwidth);
    EXPECT_EQ(connect_replies[2].type_id, kMsgSetChunkSize);
    EXPECT_EQ(connect_replies[3].type_id, kMsgCommandAmf0);
    sink.bytes.clear();

    // PingRequest -> PingResponse.
    std::string ping_wire;
    encode_chunk(2, RtmpMessage{0, kMsgUserControl, 0, std::string("\x00\x06\x12\x34\x56\x78", 6)},
                 128, ping_wire);
    ASSERT_EQ(session.on_data(ping_wire, sink), SessionAction::kContinue);
    const auto pong_msgs = decode_all(sink.bytes);
    ASSERT_EQ(pong_msgs.size(), 1u);
    EXPECT_EQ(pong_msgs[0].payload, std::string("\x00\x07\x12\x34\x56\x78", 6));
    sink.bytes.clear();

    // releaseStream + FCPublish + createStream.
    ASSERT_EQ(session.on_data(make_command_wire(3, 0, {Amf0Value::make_string("releaseStream"),
                                                       Amf0Value::make_number(2.0),
                                                       Amf0Value::make_null(),
                                                       Amf0Value::make_string("demo")}),
                              sink),
              SessionAction::kContinue);
    ASSERT_EQ(session.on_data(make_command_wire(3, 0, {Amf0Value::make_string("FCPublish"),
                                                       Amf0Value::make_number(3.0),
                                                       Amf0Value::make_null(),
                                                       Amf0Value::make_string("demo")}),
                              sink),
              SessionAction::kContinue);
    sink.bytes.clear();

    ASSERT_EQ(session.on_data(make_command_wire(3, 0, {Amf0Value::make_string("createStream"),
                                                       Amf0Value::make_number(4.0),
                                                       Amf0Value::make_null()}),
                              sink),
              SessionAction::kContinue);
    const auto cs_msgs = decode_all(sink.bytes);
    ASSERT_EQ(cs_msgs.size(), 1u);
    std::vector<Amf0Value> cs_args;
    ASSERT_TRUE(decode_amf0(cs_msgs[0].payload, cs_args));
    ASSERT_EQ(cs_args.size(), 4u);
    EXPECT_DOUBLE_EQ(cs_args[3].number, 1.0);
    sink.bytes.clear();

    // publish.
    ASSERT_EQ(session.on_data(make_command_wire(8, 1, {Amf0Value::make_string("publish"),
                                                       Amf0Value::make_number(5.0),
                                                       Amf0Value::make_null(),
                                                       Amf0Value::make_string("demo?token=secret"),
                                                       Amf0Value::make_string("live")}),
                              sink),
              SessionAction::kContinue);
    EXPECT_TRUE(session.publishing());
    EXPECT_EQ(registry.active_count(), 1u);
    const auto pub_msgs = decode_all(sink.bytes);
    ASSERT_EQ(pub_msgs.size(), 1u);
    std::vector<Amf0Value> pub_args;
    ASSERT_TRUE(decode_amf0(pub_msgs[0].payload, pub_args));
    ASSERT_EQ(pub_args.size(), 4u);
    ASSERT_NE(pub_args[3].find("code"), nullptr);
    EXPECT_EQ(pub_args[3].find("code")->string, "NetStream.Publish.Start");
    sink.bytes.clear();

    // Media & metadata reception (AC-09).
    std::string media_wire;
    encode_chunk(4, RtmpMessage{100, kMsgDataAmf0, 1, "meta"}, 128, media_wire);
    encode_chunk(4, RtmpMessage{120, kMsgAudio, 1, "audio_frame"}, 128, media_wire);
    encode_chunk(6, RtmpMessage{0x01000001u, kMsgVideo, 1, std::string(400, 'V')}, 128, media_wire);
    ASSERT_EQ(session.on_data(media_wire, sink), SessionAction::kContinue);
    ASSERT_EQ(received_media.size(), 3u);
    EXPECT_EQ(session.stats().data_messages, 1u);
    EXPECT_EQ(session.stats().audio_messages, 1u);
    EXPECT_EQ(session.stats().video_messages, 1u);

    // Out-of-order rejection (AC-08): createStream before connect.
    RtmpSession bad_session(registry);
    MemorySink bad_sink;
    do_handshake(bad_session, bad_sink, 99);
    EXPECT_EQ(bad_session.on_data(make_command_wire(3, 0, {Amf0Value::make_string("createStream"),
                                                           Amf0Value::make_number(1.0),
                                                           Amf0Value::make_null()}),
                                  bad_sink),
              SessionAction::kClose);
}

void prepare_publish(RtmpSession& session, MemorySink& sink) {
    do_handshake(session, sink);
    ASSERT_EQ(session.on_data(make_command_wire(3, 0, {
        Amf0Value::make_string("connect"), Amf0Value::make_number(1),
        Amf0Value::make_object({{"app", Amf0Value::make_string("live")},
                                {"tcUrl", Amf0Value::make_string("rtmp://127.0.0.1/live")}})}), sink),
        SessionAction::kContinue);
    ASSERT_EQ(session.on_data(make_command_wire(3, 0, {
        Amf0Value::make_string("createStream"), Amf0Value::make_number(2), Amf0Value::make_null()}), sink),
        SessionAction::kContinue);
    sink.bytes.clear();
}

TEST(RtmpSession, AccessAC05RejectsUntrackedPublisher) {
    PublishRegistry registry;
    auto grants = std::make_shared<access::GrantStore>();
    ASSERT_TRUE(grants->register_grant("publish", "__defaultVhost__/live/demo",
                                       access::Purpose::kPublish, INT64_MAX));
    RtmpSession session(registry, {}, {}, grants);
    MemorySink sink;
    prepare_publish(session, sink);
    EXPECT_EQ(session.on_data(make_command_wire(8, 1, {
        Amf0Value::make_string("publish"), Amf0Value::make_number(3), Amf0Value::make_null(),
        Amf0Value::make_string("demo?token=publish"), Amf0Value::make_string("live")}), sink),
        SessionAction::kClose);
    EXPECT_NE(sink.bytes.find("NetStream.Publish.Unauthorized"), std::string::npos);
    EXPECT_FALSE(session.publishing());
    EXPECT_EQ(registry.active_count(), 0U);
}

TEST(RtmpSession, AccessAC05DuplicatePublisherDetachesOnlyRejectedConnection) {
    PublishRegistry registry;
    auto grants = std::make_shared<access::GrantStore>();
    const auto key = "__defaultVhost__/live/demo";
    ASSERT_TRUE(grants->register_grant("publish", key, access::Purpose::kPublish, INT64_MAX));
    RtmpSession first(registry, {}, {}, grants), duplicate(registry, {}, {}, grants);
    std::vector<std::uint64_t> closed;
    auto context = [&](std::uint64_t id) {
        return SessionContext{id, {}, [&, id](AsyncTaskFn) { closed.push_back(id); return true; }, {}};
    };
    first.on_open(context(1));
    duplicate.on_open(context(2));
    MemorySink first_sink, duplicate_sink;
    prepare_publish(first, first_sink);
    prepare_publish(duplicate, duplicate_sink);
    const auto publish = make_command_wire(8, 1, {
        Amf0Value::make_string("publish"), Amf0Value::make_number(3), Amf0Value::make_null(),
        Amf0Value::make_string("demo?token=publish"), Amf0Value::make_string("live")});
    ASSERT_EQ(first.on_data(publish, first_sink), SessionAction::kContinue);
    ASSERT_TRUE(first.publishing());
    EXPECT_EQ(duplicate.on_data(publish, duplicate_sink), SessionAction::kClose);
    EXPECT_NE(duplicate_sink.bytes.find("NetStream.Publish.BadName"), std::string::npos);
    EXPECT_EQ(registry.active_count(), 1U);
    EXPECT_EQ(grants->revoke("publish"), 1U);
    EXPECT_EQ(closed, std::vector<std::uint64_t>{1});
}

TEST(RtmpRegistry, AC11AC12AC13ConflictRepublishOldGenerationAndConcurrency) {
    PublishRegistry registry;
    const StreamKey key{std::string(kDefaultVhost), "live", "room1"};

    const auto g1 = registry.try_acquire(key);
    ASSERT_TRUE(g1.has_value());
    EXPECT_FALSE(registry.try_acquire(key).has_value());

    // Release G1 and acquire G2.
    EXPECT_TRUE(registry.release(key, *g1));
    const auto g2 = registry.try_acquire(key);
    ASSERT_TRUE(g2.has_value());
    EXPECT_GT(*g2, *g1);

    // Late release of G1 must NOT remove G2.
    EXPECT_FALSE(registry.release(key, *g1));
    EXPECT_EQ(registry.active_count(), 1u);
    EXPECT_TRUE(registry.release(key, *g2));
    EXPECT_EQ(registry.active_count(), 0u);

    // Multi-threaded contention under TSan/ASan.
    std::atomic<int> acquired_count{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 200; ++i) {
                if (auto g = registry.try_acquire(key)) {
                    acquired_count.fetch_add(1, std::memory_order_relaxed);
                    EXPECT_TRUE(registry.release(key, *g));
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_GT(acquired_count.load(), 0);
    EXPECT_EQ(registry.active_count(), 0u);
}

}  // namespace
}  // namespace streamrelay::rtmp
