#include "rtc/rtp_packet.hpp"
#include "rtc/rtc_server.hpp"
#include "access/control.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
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

}  // namespace
