#include "rtc/rtp_packet.hpp"
#include "rtc/rtcp_packet.hpp"
#include "rtc/rtc_server.hpp"
#include "access/control.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

using namespace std::chrono_literals;
using streamrelay::access::GrantStore;
using streamrelay::access::Purpose;
using streamrelay::rtc::RtpPacket;
using streamrelay::rtc::RtcConfig;
using streamrelay::rtc::RtcServer;
using streamrelay::rtc::RtcState;
using streamrelay::rtc::parse_rtp_packet;

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::vector<std::uint8_t> make_rtp(std::uint8_t payload_type, std::uint32_t timestamp,
                                   std::vector<std::uint8_t> payload = {1, 2, 3, 4}) {
    std::vector<std::uint8_t> out(12 + payload.size(), 0);
    out[0] = 0x80;
    out[1] = payload_type;
    out[2] = 0x00;
    out[3] = 0x01;
    out[4] = static_cast<std::uint8_t>(timestamp >> 24);
    out[5] = static_cast<std::uint8_t>(timestamp >> 16);
    out[6] = static_cast<std::uint8_t>(timestamp >> 8);
    out[7] = static_cast<std::uint8_t>(timestamp);
    out[8] = 0xDE;
    out[9] = 0xAD;
    out[10] = 0xBE;
    out[11] = 0xEF;
    std::memcpy(out.data() + 12, payload.data(), payload.size());
    return out;
}

class UdpPeer {
public:
    UdpPeer() : fd_(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) {
        if (fd_.get() < 0) throw std::runtime_error("udp socket failed");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            throw std::runtime_error("udp bind failed");
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(fd_.get(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            throw std::runtime_error("udp getsockname failed");
        }
        port_ = ntohs(addr.sin_port);
        dest_.sin_family = AF_INET;
        dest_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dest_.sin_port = htons(0);
    }

    std::uint16_t port() const { return port_; }
    int fd() const { return fd_.get(); }

    void set_dest(std::uint16_t port) { dest_.sin_port = htons(port); }

    void send(std::string_view data) {
        const ssize_t n = ::sendto(fd_.get(), data.data(), data.size(), 0,
                                   reinterpret_cast<const sockaddr*>(&dest_), sizeof(dest_));
        ASSERT_EQ(n, static_cast<ssize_t>(data.size()));
    }

    bool recv(std::string& out, int timeout_ms = 300) {
        pollfd pfd{fd_.get(), POLLIN, 0};
        if (::poll(&pfd, 1, timeout_ms) <= 0) return false;
        char buf[2048];
        const ssize_t n = ::recv(fd_.get(), buf, sizeof(buf), 0);
        if (n <= 0) return false;
        out.assign(buf, static_cast<std::size_t>(n));
        return true;
    }

private:
    streamrelay::Fd fd_;
    std::uint16_t port_ = 0;
    sockaddr_in dest_{};
};

// Receives the next non-KEEPALIVE message, ignoring periodic keepalives.
bool recv_status(UdpPeer& peer, std::string& out, int timeout_ms = 300) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (left <= 0) return false;
        if (!peer.recv(out, static_cast<int>(left))) return false;
        if (out == "KEEPALIVE\n") continue;
        return true;
    }
}

TEST(RtcpPacketTest, IndependentSamplesAndBoundsAC14) {
    using streamrelay::rtc::parse_rtcp_packet;
    using Bytes = std::vector<std::uint8_t>;
    const Bytes sr{0x80,200,0,6, 1,2,3,4, 8,7,6,5,4,3,2,1, 0,0,0,8, 0,0,0,1, 0,0,0,4};
    const Bytes rr{0x81,201,0,7, 1,2,3,4, 5,6,7,8, 2,0,0,1, 0,1,0,4, 0,0,0,3, 6,5,4,3, 0,1,0,0};
    const Bytes nack{0x81,205,0,3, 1,2,3,4, 5,6,7,8, 0xff,0xff,0,1};
    const Bytes pli{0x81,206,0,2, 1,2,3,4, 5,6,7,8};
    for (const auto& bytes : {sr, rr, nack, pli}) {
        for (std::size_t i = 0; i < bytes.size(); ++i) EXPECT_FALSE(parse_rtcp_packet(bytes.data(), i));
        const auto packet = parse_rtcp_packet(bytes.data(), bytes.size());
        ASSERT_TRUE(packet);
        EXPECT_EQ(static_cast<std::uint8_t>(packet->type), bytes[1]);
        EXPECT_EQ(packet->sender_ssrc, 0x01020304u);
        EXPECT_EQ(packet->media_ssrc, bytes == sr ? 0x01020304u : 0x05060708u);
        for (auto bit : {0x01, 0x20, 0x40}) {
            auto bad = bytes;
            bad[0] ^= bit;
            EXPECT_FALSE(parse_rtcp_packet(bad.data(), bad.size()));
        }
        auto compound = bytes;
        compound.insert(compound.end(), pli.begin(), pli.end());
        EXPECT_FALSE(parse_rtcp_packet(compound.data(), compound.size()));
    }
    auto n = pli;
    n[1] = 205;
    EXPECT_FALSE(parse_rtcp_packet(n.data(), n.size()));
    n.insert(n.end(), {0,1,255,255, 0,18,63,255}); // 17 + 15 = 32
    n[3] = 4;
    EXPECT_TRUE(parse_rtcp_packet(n.data(), n.size()));
    n[18] = 127;
    EXPECT_FALSE(parse_rtcp_packet(n.data(), n.size()));
    n[18] = 0;
    n.resize(28);
    n[3] = 6;
    EXPECT_TRUE(parse_rtcp_packet(n.data(), n.size()));
    n.resize(32);
    n[3] = 7;
    EXPECT_FALSE(parse_rtcp_packet(n.data(), n.size()));
    EXPECT_FALSE(parse_rtcp_packet(nullptr, 12));
}

TEST(RtpPacketTest, ValidatesHeaderAndExtends) {
    const auto basic = make_rtp(96, 1234);
    const auto parsed = parse_rtp_packet(basic.data(), basic.size());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->payload_type, 96);
    EXPECT_EQ(parsed->timestamp, 1234u);
    EXPECT_EQ(parsed->payload_size, 4u);

    EXPECT_FALSE(parse_rtp_packet(basic.data(), 11).has_value());
    std::vector<std::uint8_t> bad_version = basic;
    bad_version[0] = 0x40;
    EXPECT_FALSE(parse_rtp_packet(bad_version.data(), bad_version.size()).has_value());

    std::vector<std::uint8_t> bad_csrc = basic;
    bad_csrc[0] = 0x82;  // 2 CSRCs but no bytes follow
    EXPECT_FALSE(parse_rtp_packet(bad_csrc.data(), bad_csrc.size()).has_value());

    std::vector<std::uint8_t> bad_ext = basic;
    bad_ext[0] = 0x90;
    bad_ext[12] = 0xBE;
    bad_ext[13] = 0xDE;
    bad_ext[14] = 0x00;
    bad_ext[15] = 0x02;  // extension claims 8 bytes, only 4 remain
    EXPECT_FALSE(parse_rtp_packet(bad_ext.data(), bad_ext.size()).has_value());

    EXPECT_FALSE(parse_rtp_packet(basic.data(), 0).has_value());
    EXPECT_FALSE(parse_rtp_packet(nullptr, 0).has_value());
}

TEST(RtpPacketTest, AcceptsPayloadTypesAndPadding) {
    EXPECT_TRUE(parse_rtp_packet(make_rtp(96, 1).data(), 16).has_value());
    EXPECT_TRUE(parse_rtp_packet(make_rtp(97, 1).data(), 16).has_value());
    EXPECT_FALSE(parse_rtp_packet(make_rtp(98, 1).data(), 16).has_value());

    auto padded = make_rtp(96, 1, {1, 2, 3, 4});
    padded[0] = 0xA0;  // padding bit
    padded.back() = 2;
    const auto parsed = parse_rtp_packet(padded.data(), padded.size());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->payload_size, 2u);
}

TEST(RtcServerTest, HelloAuthFanoutAndRevoke) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;  // ephemeral
    cfg.idle_timeout = 2000ms;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();
    const auto port = server.port();

    UdpPeer publisher, listener, outsider;
    publisher.set_dest(port);
    listener.set_dest(port);
    outsider.set_dest(port);

    const std::string key = "__defaultVhost__/rtc/L1_A1";
    const auto expires = now_ms() + 60000;
    ASSERT_TRUE(grants->register_grant("pub-tok", key, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("lis-tok", key, Purpose::kRtcListen, expires));
    ASSERT_TRUE(grants->register_grant("wrong-purpose", key, Purpose::kWatch, expires));
    ASSERT_TRUE(grants->register_grant("wrong-key", "__defaultVhost__/rtc/other", Purpose::kRtcListen, expires));

    // Unauthorized RTP is ignored.
    const auto rtp = make_rtp(96, 42);
    publisher.send(std::string(reinterpret_cast<const char*>(rtp.data()), rtp.size()));
    std::string reply;
    EXPECT_FALSE(publisher.recv(reply, 100));

    // Wrong purpose and wrong stream key are rejected.
    publisher.send("HELLO " + key + " wrong-purpose publish\n");
    ASSERT_TRUE(publisher.recv(reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
    listener.send("HELLO " + key + " wrong-key listen\n");
    ASSERT_TRUE(listener.recv(reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");

    publisher.send("HELLO " + key + " pub-tok publish\n");
    ASSERT_TRUE(publisher.recv(reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    listener.send("HELLO " + key + " lis-tok listen\n");
    ASSERT_TRUE(listener.recv(reply));
    EXPECT_EQ(reply, "HELLO_OK\n");

    RtcState st = server.state(key);
    EXPECT_EQ(st.publishers, 1u);
    EXPECT_EQ(st.subscribers, 1u);
    EXPECT_FALSE(st.receiving);

    publisher.send(std::string(reinterpret_cast<const char*>(rtp.data()), rtp.size()));
    std::string forwarded;
    ASSERT_TRUE(listener.recv(forwarded));
    EXPECT_EQ(forwarded, std::string(reinterpret_cast<const char*>(rtp.data()), rtp.size()));
    EXPECT_FALSE(outsider.recv(reply, 100));

    st = server.state(key);
    EXPECT_TRUE(st.receiving);
    EXPECT_EQ(st.rtp_packets, 1u);
    EXPECT_EQ(st.generation, 1u);

    // Revoking the listener affects only the listener.
    EXPECT_EQ(grants->revoke("lis-tok"), 1u);
    publisher.send(std::string(reinterpret_cast<const char*>(rtp.data()), rtp.size()));
    EXPECT_FALSE(listener.recv(reply, 100));
    EXPECT_EQ(server.state(key).subscribers, 0u);

    // Revoking the publisher stops forwarding and invalidates the endpoint.
    EXPECT_EQ(grants->revoke("pub-tok"), 1u);
    publisher.send(std::string(reinterpret_cast<const char*>(rtp.data()), rtp.size()));
    EXPECT_FALSE(publisher.recv(reply, 100));
    EXPECT_EQ(server.state(key).publishers, 0u);
}

TEST(RtcServerTest, RtcpRateLimitsAndTakeoverAC16) {
    auto grants = std::make_shared<GrantStore>();
    std::atomic<int> ms{0};
    RtcConfig cfg;
    cfg.feedback_clock = [&] { return std::chrono::steady_clock::time_point{} + 1s * 10 +
                                      std::chrono::milliseconds(ms.load()); };
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started());
    UdpPeer pub, other, a, b, c;
    const auto expiry = now_ms() + 30000;
    ASSERT_TRUE(grants->register_grant("publisher", "rtc", Purpose::kRtcPublish, expiry));
    ASSERT_TRUE(grants->register_grant("listener", "rtc", Purpose::kRtcListen, expiry));
    std::string reply;
    auto join = [&](UdpPeer& peer, bool publishing) {
        peer.set_dest(server.port());
        peer.send(publishing ? "HELLO rtc publisher publish\n" : "HELLO rtc listener listen\n");
        ASSERT_TRUE(recv_status(peer, reply));
        ASSERT_EQ(reply, "HELLO_OK\n");
    };
    join(pub, true);
    for (auto* peer : {&a, &b, &c}) join(*peer, false);
    auto video = make_rtp(96, 42);
    auto publish = [&](UdpPeer& p) {
        p.send({reinterpret_cast<const char*>(video.data()), video.size()});
        for (auto* peer : {&a, &b, &c}) ASSERT_TRUE(recv_status(*peer, reply));
    };
    publish(pub);
    const std::string pli("\x81\xce\x00\x02\x01\x02\x03\x04\xde\xad\xbe\xef", 12);
    const std::string nack("\x81\xcd\x00\x03\x01\x02\x03\x04\xde\xad\xbe\xef\x00\x01\x00\x00", 16);
    a.send(pli);
    ASSERT_TRUE(recv_status(pub, reply));
    EXPECT_EQ(reply, pli);
    ms = 499;
    b.send(pli);
    EXPECT_FALSE(recv_status(pub, reply, 50));
    ms = 500;
    b.send(pli);
    ASSERT_TRUE(recv_status(pub, reply));
    for (auto* peer : {&a, &b}) {
        for (int i = 0; i < 63; ++i) {
            peer->send(nack);
            ASSERT_TRUE(recv_status(pub, reply));
            EXPECT_EQ(reply, nack);
        }
        join(*peer, false);
        peer->send(nack);
        EXPECT_FALSE(recv_status(pub, reply, 50));
    }
    c.send(nack);
    EXPECT_FALSE(recv_status(pub, reply, 50));
    EXPECT_EQ(server.state("rtc").rtcp_limited, 4u);
    ms = 1000;
    a.send(nack);
    ASSERT_TRUE(recv_status(pub, reply));
    join(other, true);
    a.send(nack);
    EXPECT_FALSE(recv_status(other, reply, 50));
    video[11] = 0x10;
    publish(other);
    a.send(nack);
    EXPECT_FALSE(recv_status(other, reply, 50));
    auto fresh = pli;
    fresh[11] = 0x10;
    a.send(fresh);
    ASSERT_TRUE(recv_status(other, reply));
    EXPECT_EQ(reply, fresh);
    EXPECT_EQ(server.state("rtc").rtcp_limited, 0u);
    EXPECT_EQ(grants->revoke("listener"), 3u);
    ms = 1500;
    a.send(fresh);
    EXPECT_FALSE(recv_status(other, reply, 50));
    ASSERT_TRUE(grants->register_grant("next", "rtc", Purpose::kRtcListen, expiry));
    c.send("HELLO rtc next listen\n");
    ASSERT_TRUE(recv_status(c, reply));
    ASSERT_EQ(reply, "HELLO_OK\n");
    c.send(fresh);
    ASSERT_TRUE(recv_status(other, reply));
    c.send(fresh);
    EXPECT_FALSE(recv_status(other, reply, 50));
    EXPECT_EQ(server.state("rtc").rtcp_limited, 1u);
    EXPECT_EQ(grants->revoke("publisher"), 1u);
    EXPECT_EQ(server.state("rtc").rtcp_limited, 0u);
    EXPECT_EQ(server.state("rtc").subscribers, 1u);
}

TEST(RtcServerTest, ExpiryClosesEndpoint) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 2000ms;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    UdpPeer listener;
    listener.set_dest(server.port());
    const std::string key = "__defaultVhost__/rtc/L2_A2";
    ASSERT_TRUE(grants->register_grant("short-tok", key, Purpose::kRtcListen, now_ms() + 200));
    listener.send("HELLO " + key + " short-tok listen\n");
    std::string reply;
    ASSERT_TRUE(listener.recv(reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_EQ(server.state(key).subscribers, 1u);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.state(key).subscribers != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(server.state(key).subscribers, 0u);
    listener.send("HELLO " + key + " short-tok listen\n");
    ASSERT_TRUE(listener.recv(reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
}

TEST(RtcServerTest, DuplicateHelloIsIdempotent) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 5000ms;
    cfg.keepalive_interval = 3600s;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    const std::string key = "__defaultVhost__/rtc/dup";
    const auto expires = now_ms() + 60000;
    ASSERT_TRUE(grants->register_grant("pub-dup", key, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("lis-dup", key, Purpose::kRtcListen, expires));

    UdpPeer publisher, listener, outsider;
    publisher.set_dest(server.port());
    listener.set_dest(server.port());
    outsider.set_dest(server.port());

    std::string reply;
    publisher.send("HELLO " + key + " pub-dup publish\n");
    ASSERT_TRUE(recv_status(publisher, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    listener.send("HELLO " + key + " lis-dup listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");

    const auto rtp = make_rtp(96, 7);
    const std::string packet(reinterpret_cast<const char*>(rtp.data()), rtp.size());
    publisher.send(packet);
    std::string forwarded;
    ASSERT_TRUE(recv_status(listener, forwarded));
    EXPECT_EQ(forwarded, packet);

    // Duplicate HELLO with identical parameters is idempotent.
    publisher.send("HELLO " + key + " pub-dup publish\n");
    ASSERT_TRUE(recv_status(publisher, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    listener.send("HELLO " + key + " lis-dup listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");

    RtcState st = server.state(key);
    EXPECT_EQ(st.publishers, 1u);
    EXPECT_EQ(st.subscribers, 1u);
    EXPECT_EQ(st.generation, 1u);
    EXPECT_EQ(st.rtp_packets, 1u);
    EXPECT_EQ(server.endpoint_count(), 2u);

    // One packet is forwarded exactly once after duplicate HELLO.
    publisher.send(packet);
    ASSERT_TRUE(recv_status(listener, forwarded));
    EXPECT_EQ(forwarded, packet);
    EXPECT_FALSE(recv_status(listener, reply, 150));
    EXPECT_FALSE(recv_status(outsider, reply, 100));

    // Same address with different parameters is still denied.
    listener.send("HELLO " + key + " pub-dup listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
    st = server.state(key);
    EXPECT_EQ(st.publishers, 1u);
    EXPECT_EQ(st.subscribers, 1u);
}

TEST(RtcServerTest, PublishConflictTakesOverGeneration) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 5000ms;
    cfg.keepalive_interval = 3600s;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    const std::string key = "__defaultVhost__/rtc/takeover";
    const auto expires = now_ms() + 60000;
    ASSERT_TRUE(grants->register_grant("pub-one", key, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("pub-two", key, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("lis-one", key, Purpose::kRtcListen, expires));

    UdpPeer p1, p2, listener;
    for (auto* peer : {&p1, &p2, &listener}) peer->set_dest(server.port());

    std::string reply;
    p1.send("HELLO " + key + " pub-one publish\n");
    ASSERT_TRUE(recv_status(p1, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    listener.send("HELLO " + key + " lis-one listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");

    const auto first = make_rtp(96, 100, {1, 1, 1, 1});
    p1.send(std::string(reinterpret_cast<const char*>(first.data()), first.size()));
    std::string forwarded;
    ASSERT_TRUE(recv_status(listener, forwarded));
    EXPECT_EQ(forwarded, std::string(reinterpret_cast<const char*>(first.data()), first.size()));
    EXPECT_EQ(server.state(key).rtp_packets, 1u);
    EXPECT_EQ(server.state(key).generation, 1u);

    // Another address with a valid rtc_publish ticket takes over the stream.
    p2.send("HELLO " + key + " pub-two publish\n");
    ASSERT_TRUE(recv_status(p2, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    RtcState st = server.state(key);
    EXPECT_EQ(st.publishers, 1u);
    EXPECT_EQ(st.subscribers, 1u);
    EXPECT_EQ(st.generation, 2u);
    EXPECT_EQ(st.rtp_packets, 0u);
    EXPECT_EQ(server.endpoint_count(), 2u);

    // Old publisher's RTP is dropped; new publisher's RTP is forwarded.
    const auto stale = make_rtp(96, 200, {2, 2, 2, 2});
    p1.send(std::string(reinterpret_cast<const char*>(stale.data()), stale.size()));
    EXPECT_FALSE(recv_status(listener, reply, 150));
    const auto second = make_rtp(96, 300, {3, 3, 3, 3});
    p2.send(std::string(reinterpret_cast<const char*>(second.data()), second.size()));
    ASSERT_TRUE(recv_status(listener, forwarded));
    EXPECT_EQ(forwarded, std::string(reinterpret_cast<const char*>(second.data()), second.size()));
    EXPECT_EQ(server.state(key).rtp_packets, 1u);

    // The displaced publisher's ticket was not revoked: it can take over again.
    p1.send("HELLO " + key + " pub-one publish\n");
    ASSERT_TRUE(recv_status(p1, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_EQ(server.state(key).generation, 3u);
    p2.send(std::string(reinterpret_cast<const char*>(second.data()), second.size()));
    EXPECT_FALSE(recv_status(listener, reply, 150));
}

TEST(RtcServerTest, KeepalivePingIdleTimeoutSeparateFromTicketExpiry) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 600ms;
    cfg.keepalive_interval = 60ms;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    const std::string key = "__defaultVhost__/rtc/keepalive";
    ASSERT_TRUE(grants->register_grant("lis-keep", key, Purpose::kRtcListen, now_ms() + 60000));

    UdpPeer listener, unknown;
    listener.set_dest(server.port());
    unknown.set_dest(server.port());

    std::string reply;
    listener.send("HELLO " + key + " lis-keep listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");

    // Periodic server keepalive arrives.
    ASSERT_TRUE(listener.recv(reply, 400));
    EXPECT_EQ(reply, "KEEPALIVE\n");

    // Unknown address PING is silently dropped.
    unknown.send("PING\n");
    EXPECT_FALSE(recv_status(unknown, reply, 100));

    // PING refreshes liveness and gets PONG; stay alive longer than idle_timeout.
    for (int i = 0; i < 7; ++i) {
        std::this_thread::sleep_for(100ms);
        listener.send("PING\n");
        ASSERT_TRUE(recv_status(listener, reply, 400));
        EXPECT_EQ(reply, "PONG\n");
        EXPECT_EQ(server.state(key).subscribers, 1u);
    }

    // Stop sending: endpoint times out, ticket stays valid, TIMEOUT is sent once.
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (server.state(key).subscribers != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(server.state(key).subscribers, 0u);
    EXPECT_EQ(server.endpoint_count(), 0u);
    bool saw_timeout = false;
    for (int i = 0; i < 20 && !saw_timeout; ++i) {
        std::string msg;
        if (!listener.recv(msg, 100)) break;
        if (msg == "TIMEOUT\n") saw_timeout = true;
    }
    EXPECT_TRUE(saw_timeout);

    // Same ticket can re-HELLO because idle timeout did not revoke it.
    listener.send("HELLO " + key + " lis-keep listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_EQ(server.state(key).subscribers, 1u);

    // Ticket expiry still removes the endpoint and denies reuse.
    const std::string expiry_key = "__defaultVhost__/rtc/expiry";
    ASSERT_TRUE(grants->register_grant("short-tok", expiry_key, Purpose::kRtcListen,
                                       now_ms() + 250));
    UdpPeer short_peer;
    short_peer.set_dest(server.port());
    short_peer.send("HELLO " + expiry_key + " short-tok listen\n");
    ASSERT_TRUE(recv_status(short_peer, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_EQ(server.state(expiry_key).subscribers, 1u);
    const auto expiry_deadline = std::chrono::steady_clock::now() + 3s;
    while (server.state(expiry_key).subscribers != 0 &&
           std::chrono::steady_clock::now() < expiry_deadline) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(server.state(expiry_key).subscribers, 0u);
    short_peer.send("HELLO " + expiry_key + " short-tok listen\n");
    ASSERT_TRUE(recv_status(short_peer, reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
}

TEST(RtcServerTest, RevokeDuringAuthorizeLeavesNoEndpoint) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 60000ms;
    cfg.keepalive_interval = 3600s;
    std::atomic<int> hook_calls{0};
    std::mutex hook_mutex;
    std::string hook_token;
    cfg.after_authorize = [&] {
        hook_calls.fetch_add(1);
        std::string token_copy;
        {
            std::lock_guard<std::mutex> lock(hook_mutex);
            token_copy = hook_token;
        }
        if (!token_copy.empty()) grants->revoke(token_copy);
    };
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    const std::string key = "__defaultVhost__/rtc/race";
    UdpPeer publisher, listener;
    publisher.set_dest(server.port());
    listener.set_dest(server.port());

    // Revoke arrives after authorize succeeded but before activation.
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        hook_token = "pub-race";
    }
    ASSERT_TRUE(grants->register_grant("pub-race", key, Purpose::kRtcPublish, now_ms() + 60000));
    publisher.send("HELLO " + key + " pub-race publish\n");
    std::string reply;
    ASSERT_TRUE(recv_status(publisher, reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
    EXPECT_EQ(hook_calls.load(), 1);
    EXPECT_EQ(server.endpoint_count(), 0u);
    EXPECT_EQ(server.state(key).publishers, 0u);
    publisher.send("PING\n");
    EXPECT_FALSE(recv_status(publisher, reply, 100));

    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        hook_token = "lis-race";
    }
    ASSERT_TRUE(grants->register_grant("lis-race", key, Purpose::kRtcListen, now_ms() + 60000));
    listener.send("HELLO " + key + " lis-race listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_DENIED\n");
    EXPECT_EQ(server.endpoint_count(), 0u);
    EXPECT_EQ(server.state(key).subscribers, 0u);

    // Without the racing revoke, registration works and revoke stops forwarding.
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        hook_token.clear();
    }
    ASSERT_TRUE(grants->register_grant("pub-ok", key, Purpose::kRtcPublish, now_ms() + 60000));
    ASSERT_TRUE(grants->register_grant("lis-ok", key, Purpose::kRtcListen, now_ms() + 60000));
    publisher.send("HELLO " + key + " pub-ok publish\n");
    ASSERT_TRUE(recv_status(publisher, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    listener.send("HELLO " + key + " lis-ok listen\n");
    ASSERT_TRUE(recv_status(listener, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    const auto rtp = make_rtp(96, 55);
    const std::string packet(reinterpret_cast<const char*>(rtp.data()), rtp.size());
    publisher.send(packet);
    std::string forwarded;
    ASSERT_TRUE(recv_status(listener, forwarded));
    EXPECT_EQ(forwarded, packet);
    EXPECT_EQ(grants->revoke("lis-ok"), 1u);
    publisher.send(packet);
    EXPECT_FALSE(recv_status(listener, reply, 150));
    EXPECT_EQ(server.state(key).subscribers, 0u);
    EXPECT_EQ(grants->revoke("pub-ok"), 1u);
    EXPECT_EQ(server.endpoint_count(), 0u);
    EXPECT_EQ(server.stream_count(), 0u);
}

TEST(RtcServerTest, MultiStreamSharedTicketAndSingleEndpointCleanup) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 600ms;
    cfg.keepalive_interval = 3600s;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    const std::string k1 = "__defaultVhost__/rtc/stream1";
    const std::string k2 = "__defaultVhost__/rtc/stream2";
    const auto expires = now_ms() + 60000;
    ASSERT_TRUE(grants->register_grant("k1-pub", k1, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("k1-lis", k1, Purpose::kRtcListen, expires));
    ASSERT_TRUE(grants->register_grant("k2-pub", k2, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("k2-pub2", k2, Purpose::kRtcPublish, expires));
    ASSERT_TRUE(grants->register_grant("k2-lis", k2, Purpose::kRtcListen, expires));

    UdpPeer p1, l1, l2, p2, p2b, l3;
    for (auto* peer : {&p1, &l1, &l2, &p2, &p2b, &l3}) peer->set_dest(server.port());

    auto hello = [&](UdpPeer& peer, const std::string& key, const std::string& token,
                     const char* role) {
        peer.send("HELLO " + key + " " + token + " " + role + "\n");
        std::string out;
        EXPECT_TRUE(recv_status(peer, out)) << "no HELLO reply for " << token;
        EXPECT_EQ(out, "HELLO_OK\n") << token;
    };
    hello(p1, k1, "k1-pub", "publish");
    hello(l1, k1, "k1-lis", "listen");
    hello(l2, k1, "k1-lis", "listen");  // shared listen ticket from another address
    hello(p2, k2, "k2-pub", "publish");
    hello(l3, k2, "k2-lis", "listen");

    EXPECT_EQ(server.state(k1).publishers, 1u);
    EXPECT_EQ(server.state(k1).subscribers, 2u);
    EXPECT_EQ(server.state(k2).subscribers, 1u);

    const auto rtp1 = make_rtp(96, 11, {9, 9, 9, 9});
    const auto rtp2 = make_rtp(96, 22, {8, 8, 8, 8});
    const std::string packet1(reinterpret_cast<const char*>(rtp1.data()), rtp1.size());
    const std::string packet2(reinterpret_cast<const char*>(rtp2.data()), rtp2.size());
    p1.send(packet1);
    std::string got;
    ASSERT_TRUE(recv_status(l1, got));
    EXPECT_EQ(got, packet1);
    ASSERT_TRUE(recv_status(l2, got));
    EXPECT_EQ(got, packet1);
    EXPECT_FALSE(recv_status(l3, got, 120));
    p2.send(packet2);
    ASSERT_TRUE(recv_status(l3, got));
    EXPECT_EQ(got, packet2);
    EXPECT_FALSE(recv_status(l1, got, 120));

    // L1 goes idle while L2 and the other endpoints keep pinging with the shared ticket.
    std::string reply;
    for (int i = 0; i < 7; ++i) {
        std::this_thread::sleep_for(100ms);
        for (auto* peer : {&l2, &p1, &p2, &l3}) {
            peer->send("PING\n");
            ASSERT_TRUE(recv_status(*peer, reply, 400));
            EXPECT_EQ(reply, "PONG\n");
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.state(k1).subscribers != 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(server.state(k1).subscribers, 1u);
    ASSERT_TRUE(recv_status(l1, reply, 400));
    EXPECT_EQ(reply, "TIMEOUT\n");

    // The shared ticket was detached, not revoked: L1 can re-HELLO with it.
    l1.send("HELLO " + k1 + " k1-lis listen\n");
    ASSERT_TRUE(recv_status(l1, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_EQ(server.state(k1).subscribers, 2u);
    p1.send(packet1);
    ASSERT_TRUE(recv_status(l1, got));
    ASSERT_TRUE(recv_status(l2, got));

    // Revoking the shared ticket removes both listeners; K2 is unaffected.
    EXPECT_EQ(grants->revoke("k1-lis"), 2u);
    p1.send(packet1);
    EXPECT_FALSE(recv_status(l1, reply, 120));
    EXPECT_FALSE(recv_status(l2, reply, 120));
    EXPECT_EQ(server.state(k1).subscribers, 0u);
    p2.send(packet2);
    ASSERT_TRUE(recv_status(l3, got));
    EXPECT_EQ(server.state(k2).publishers, 1u);
    EXPECT_EQ(server.state(k2).subscribers, 1u);

    // Replacing K2's publisher affects only K2; L3 keeps receiving the new generation.
    const auto k2_generation = server.state(k2).generation;
    hello(p2b, k2, "k2-pub2", "publish");
    EXPECT_GT(server.state(k2).generation, k2_generation);
    p2.send(packet2);
    EXPECT_FALSE(recv_status(l3, reply, 120));
    p2b.send(packet2);
    ASSERT_TRUE(recv_status(l3, got));
    EXPECT_EQ(got, packet2);
}

TEST(RtcServerTest, StreamStateCleanupLongRunAndEndpointCapacity) {
    auto grants = std::make_shared<GrantStore>();
    RtcConfig cfg;
    cfg.port = 0;
    cfg.idle_timeout = 500ms;
    cfg.keepalive_interval = 3600s;
    cfg.max_endpoints = 2;
    RtcServer server(cfg, grants);
    ASSERT_TRUE(server.started()) << server.start_error();

    std::uint64_t max_generation = 0;
    for (int round = 0; round < 12; ++round) {
        const std::string key = "__defaultVhost__/rtc/round" + std::to_string(round);
        const std::string pub = "pub-" + std::to_string(round);
        const std::string lis = "lis-" + std::to_string(round);
        const auto expires = now_ms() + 60000;
        ASSERT_TRUE(grants->register_grant(pub, key, Purpose::kRtcPublish, expires));
        ASSERT_TRUE(grants->register_grant(lis, key, Purpose::kRtcListen, expires));

        UdpPeer publisher, listener;
        publisher.set_dest(server.port());
        listener.set_dest(server.port());
        std::string reply;
        publisher.send("HELLO " + key + " " + pub + " publish\n");
        ASSERT_TRUE(recv_status(publisher, reply));
        ASSERT_EQ(reply, "HELLO_OK\n");
        listener.send("HELLO " + key + " " + lis + " listen\n");
        ASSERT_TRUE(recv_status(listener, reply));
        ASSERT_EQ(reply, "HELLO_OK\n");

        // Capacity is full with these two endpoints; duplicate HELLO does not add one.
        UdpPeer extra;
        extra.set_dest(server.port());
        extra.send("HELLO " + key + " " + lis + " listen\n");
        ASSERT_TRUE(recv_status(extra, reply));
        EXPECT_EQ(reply, "HELLO_DENIED\n");
        publisher.send("HELLO " + key + " " + pub + " publish\n");
        ASSERT_TRUE(recv_status(publisher, reply));
        EXPECT_EQ(reply, "HELLO_OK\n");

        const auto rtp = make_rtp(96, static_cast<std::uint32_t>(round + 1));
        const std::string packet(reinterpret_cast<const char*>(rtp.data()), rtp.size());
        publisher.send(packet);
        std::string forwarded;
        ASSERT_TRUE(recv_status(listener, forwarded));
        EXPECT_EQ(forwarded, packet);
        max_generation = std::max(max_generation, server.state(key).generation);

        if (round % 3 == 0) {
            // Idle timeout removes both endpoints and clears the stream state.
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (server.endpoint_count() != 0 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(20ms);
            }
        } else {
            ASSERT_EQ(grants->revoke(lis), 1u);
            ASSERT_EQ(grants->revoke(pub), 1u);
        }
        EXPECT_EQ(server.endpoint_count(), 0u);
        EXPECT_EQ(server.stream_count(), 0u);
        const RtcState st = server.state(key);
        EXPECT_EQ(st.publishers, 0u);
        EXPECT_EQ(st.subscribers, 0u);
        EXPECT_EQ(st.rtp_packets, 0u);
        EXPECT_EQ(st.generation, 0u);
        EXPECT_FALSE(st.receiving);
    }

    // New publishers keep getting a strictly larger, non-reused generation.
    const std::string key = "__defaultVhost__/rtc/final";
    ASSERT_TRUE(grants->register_grant("final-pub", key, Purpose::kRtcPublish, now_ms() + 60000));
    UdpPeer publisher;
    publisher.set_dest(server.port());
    std::string reply;
    publisher.send("HELLO " + key + " final-pub publish\n");
    ASSERT_TRUE(recv_status(publisher, reply));
    EXPECT_EQ(reply, "HELLO_OK\n");
    EXPECT_GT(server.state(key).generation, max_generation);
}

}  // namespace
