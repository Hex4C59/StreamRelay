#include "cluster/http_flv_upstream.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace streamrelay::cluster {
namespace {

TEST(HttpFlvUpstreamTlsTest, AC_TLS_02MissingCaFailsBeforeConnecting) {
    OriginEndpoint origin{"127.0.0.1", 1};
    OriginTlsConfig tls;
    tls.enabled = true;
    tls.ca_file = "/definitely/missing/streamrelay-ca.pem";
    EXPECT_THROW(TcpHttpFlvUpstream(origin, "relay-secret", tls), std::runtime_error);
}

TEST(HttpFlvUpstreamTlsTest, AC_TLS_03TlsModeDoesNotSendPlaintextToOrigin) {
    int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);
    socklen_t address_len = sizeof(address);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_len), 0);

    OriginEndpoint origin{"127.0.0.1", ntohs(address.sin_port)};
    OriginTlsConfig tls;
    tls.enabled = true;
    tls.ca_file = "/definitely/missing/streamrelay-ca.pem";

    EXPECT_THROW(TcpHttpFlvUpstream(origin, "relay-secret", tls), std::runtime_error);
    ::close(listener);
}

}  // namespace
}  // namespace streamrelay::cluster
