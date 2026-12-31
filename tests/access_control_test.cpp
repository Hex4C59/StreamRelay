#include "access/control.hpp"
#include "net/fd.hpp"
#include "net/worker.hpp"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

using namespace std::chrono_literals;
using streamrelay::access::ControlConfig;
using streamrelay::access::ControlServer;
using streamrelay::access::GrantStore;
using streamrelay::access::Purpose;

class TemporaryGrantState {
public:
    TemporaryGrantState() {
        path_ = std::filesystem::temp_directory_path() /
                ("streamrelay-grants-" + std::to_string(::getpid()) + ".state");
        std::error_code error;
        std::filesystem::remove(path_, error);
    }
    ~TemporaryGrantState() {
        std::error_code error;
        std::filesystem::remove(path_, error);
        std::filesystem::remove(path_.string() + ".tmp", error);
    }
    const std::filesystem::path& path() const { return path_; }
    void create_empty() const {
        std::ofstream output(path_);
        output << "STREAMRELAY_GRANTS_V1\nCOUNT 0\nCHECKSUM "
                "f1c5ef260f07188b000ee943320bccb22c8af47c91f45fba6793ebc46b0e94e0\n";
        output.close();
        ASSERT_EQ(chmod(path_.c_str(), 0600), 0);
    }

private:
    std::filesystem::path path_;
};

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string http_request(std::uint16_t port, const std::string& raw,
                         std::size_t fragment_size = std::numeric_limits<std::size_t>::max(),
                         bool half_close = false) {
    streamrelay::Fd fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (fd.get() < 0) return {};
    const timeval timeout{3, 0};
    if (setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) return {};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return {};
    for (std::size_t sent = 0; sent < raw.size();) {
        const ssize_t n = send(fd.get(), raw.data() + sent,
                               std::min(fragment_size, raw.size() - sent), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += static_cast<std::size_t>(n);
    }
    if (half_close) (void)shutdown(fd.get(), SHUT_WR);
    std::string response;
    char buf[1024];
    while (response.size() < 16384) {
        const ssize_t n = recv(fd.get(), buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        response.append(buf, static_cast<std::size_t>(n));
        const auto end = response.find("\r\n\r\n");
        if (end != std::string::npos) {
            const auto len_pos = response.find("Content-Length: ");
            if (len_pos == std::string::npos || len_pos > end) break;
            const auto value_pos = len_pos + 16;
            const auto eol = response.find("\r\n", value_pos);
            if (eol == std::string::npos || eol > end) break;
            const std::size_t content_length =
                std::stoul(response.substr(value_pos, eol - value_pos));
            if (response.size() >= end + 4 + content_length) break;
        }
    }
    return response;
}

std::string post_form(const std::string& path, const std::string& body,
                      const std::string& token) {
    return "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Control-Token: " + token +
           "\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

std::uint16_t free_port() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    (void)bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    (void)getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    const auto port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

TEST(AccessControlTest, TokenQueryAndPercentDecode) {
    using streamrelay::access::percent_decode;
    using streamrelay::access::token_from_query;
    EXPECT_EQ(token_from_query("/live/demo.flv?token=abc%2Bdef"), "abc%2Bdef");
    EXPECT_EQ(token_from_query("/live/demo?foo=1&token=xyz&bar=2"), "xyz");
    EXPECT_EQ(token_from_query("/live/demo.flv"), "");
    std::string decoded;
    EXPECT_TRUE(percent_decode("a+b%2Fc%3D", decoded));
    EXPECT_EQ(decoded, "a b/c=");
    EXPECT_FALSE(percent_decode("bad%2", decoded));
}

TEST(AccessControlTest, GrantVerifyRevokeAndExpire) {
    GrantStore store;
    const std::int64_t future = now_ms() + 60000;
    EXPECT_TRUE(store.register_grant("pub-token", "__defaultVhost__/live/demo", Purpose::kPublish, future));
    EXPECT_TRUE(store.register_grant("watch-token", "__defaultVhost__/live/demo", Purpose::kWatch, future));
    EXPECT_TRUE(store.register_grant("pub-token", "__defaultVhost__/live/demo", Purpose::kPublish, future));

    EXPECT_TRUE(store.verify("pub-token", "__defaultVhost__/live/demo", Purpose::kPublish));
    EXPECT_FALSE(store.verify("pub-token", "__defaultVhost__/live/demo", Purpose::kWatch));
    EXPECT_FALSE(store.verify("pub-token", "__defaultVhost__/live/other", Purpose::kPublish));
    EXPECT_FALSE(store.verify("wrong", "__defaultVhost__/live/demo", Purpose::kPublish));

    std::atomic<int> closes{0};
    auto post_task = [&closes](streamrelay::AsyncTaskFn fn) {
        struct Writer final : streamrelay::ConnectionWriter {
            std::atomic<int>& closes;
            explicit Writer(std::atomic<int>& c) : closes(c) {}
            std::size_t queued_bytes() const override { return 0; }
            void push_unit(streamrelay::SendUnit) override {}
            streamrelay::DropResult drop_pending_droppable() override {
                return {};
            }
            void close_after_flush() override {}
            void close_now(std::string_view reason) override {
                if (reason == "access_revoked") ++closes;
            }
        };
        Writer writer(closes);
        fn(writer);
        return true;
    };

    ASSERT_TRUE(store.authorize("watch-token", "__defaultVhost__/live/demo", Purpose::kWatch,
                                {42, {}, post_task, {}}));
    EXPECT_EQ(store.revoke("watch-token"), 1U);
    EXPECT_EQ(store.revoke("watch-token"), 0U);
    EXPECT_EQ(store.revoke("unknown-token"), 0U);
    EXPECT_FALSE(store.verify("watch-token", "__defaultVhost__/live/demo", Purpose::kWatch));
    EXPECT_EQ(closes.load(), 1);

    EXPECT_TRUE(store.register_grant("short", "__defaultVhost__/live/demo", Purpose::kWatch,
                                     now_ms() + 1));
    std::this_thread::sleep_for(10ms);
    EXPECT_FALSE(store.verify("short", "__defaultVhost__/live/demo", Purpose::kWatch));
    // `pub-token` and `watch-token` (60s) remain; `short` is expired and swept.
    EXPECT_EQ(store.size(), 3U);
    EXPECT_EQ(store.sweep_expired(), 0U);
    EXPECT_EQ(store.size(), 2U);
    EXPECT_FALSE(store.register_grant("watch-token", "__defaultVhost__/live/demo", Purpose::kWatch,
                                      future));
    EXPECT_FALSE(store.verify("watch-token", "__defaultVhost__/live/demo", Purpose::kWatch));
    EXPECT_TRUE(store.verify("pub-token", "__defaultVhost__/live/demo", Purpose::kPublish));
}

TEST(AccessControlTest, RetireOnlyScopedPublicationsWithNoLiveViewersAC7) {
    GrantStore grants;
    const auto until = now_ms() + 60000;
    const std::string key = "v/live/isolated";
    ASSERT_TRUE(grants.register_grant("scope-p", key, Purpose::kPublish, until, "session"));
    ASSERT_TRUE(grants.register_grant("independent", key, Purpose::kWatch, until));
    EXPECT_FALSE(grants.can_release_media(key));
    grants.revoke_group("session");
    EXPECT_FALSE(grants.can_release_media(key));
    grants.revoke("independent");
    EXPECT_TRUE(grants.can_release_media(key));
    EXPECT_FALSE(grants.can_release_media("v/live/isolated-extra"));
    ASSERT_TRUE(grants.register_grant("next", key, Purpose::kPublish, until, "next"));
    EXPECT_FALSE(grants.can_release_media(key));
    ASSERT_TRUE(grants.register_grant("other", "other", Purpose::kPublish, until));
    grants.revoke("other");
    EXPECT_FALSE(grants.can_release_media("other"));
    grants.revoke_group("next");
    ASSERT_TRUE(grants.register_grant("legacy", key, Purpose::kPublish, until));
    grants.revoke("legacy");
    EXPECT_FALSE(grants.can_release_media(key));  // old scopes cannot retire a legacy publication
}

TEST(AccessControlTest, ControlEndpointAuthIdempotencyAndStateQuery) {
    auto grants = std::make_shared<GrantStore>();
    const auto port = free_port();
    const std::string secret = "ctl-secret-value";
    auto server = std::make_unique<ControlServer>(ControlConfig{port, secret}, grants,
                         [](const std::string& key) {
                             streamrelay::access::StreamState state;
                             state.publishing = key == "__defaultVhost__/live/demo";
                             state.generation = state.publishing ? 7 : 0;
                             state.ready = state.publishing;
                             state.subscribers = state.publishing ? 2 : 0;
                             return state;
                         });

    for (int i = 0; i < 50; ++i) {
        const auto probe = http_request(port, post_form("/control/v1/grants", "token=x", "wrong"));
        if (!probe.empty()) break;
        std::this_thread::sleep_for(10ms);
    }

    auto unauthorized = http_request(port, post_form("/control/v1/grants", "token=t", "wrong"));
    EXPECT_NE(unauthorized.find("403 Forbidden"), std::string::npos);

    const std::string body = "token=t1&stream_key=__defaultVhost__%2Flive%2Fdemo&purpose=watch&expires_at_ms=" +
                             std::to_string(now_ms() + 60000);
    auto ok = http_request(port, post_form("/control/v1/grants", body, secret));
    EXPECT_NE(ok.find("200 OK"), std::string::npos);
    EXPECT_NE(ok.find("{\"ok\":true}"), std::string::npos);
    EXPECT_TRUE(grants->verify("t1", "__defaultVhost__/live/demo", Purpose::kWatch));

    auto again = http_request(port, post_form("/control/v1/grants", body, secret));
    EXPECT_NE(again.find("200 OK"), std::string::npos);

    auto malformed = http_request(port, post_form("/control/v1/grants", "token=x", secret));
    EXPECT_NE(malformed.find("400 Bad Request"), std::string::npos);

    auto state = http_request(port, "GET /control/v1/streams?stream_key=__defaultVhost__%2Flive%2Fdemo "
                                    "HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Control-Token: " +
                                    secret + "\r\nConnection: close\r\n\r\n");
    EXPECT_NE(state.find("\"publishing\":true,\"generation\":7,\"ready\":true,\"subscribers\":2"),
              std::string::npos);

    auto revoke = http_request(port, post_form("/control/v1/grants/revoke", "token=t1", secret));
    EXPECT_NE(revoke.find("\"closed\":0"), std::string::npos);
    auto revoke_again = http_request(port, post_form("/control/v1/grants/revoke", "token=t1", secret));
    EXPECT_NE(revoke_again.find("200 OK"), std::string::npos);
    EXPECT_FALSE(grants->verify("t1", "__defaultVhost__/live/demo", Purpose::kWatch));
    server.reset();
}

TEST(AccessControlTest, AC07AC10AC12RelayPurposeIsolationAndLifecycle) {
    auto grants = std::make_shared<GrantStore>();
    const Purpose kRelayUnderTest = Purpose::kRelay;
    const auto future = now_ms() + 60000;
    const std::string key = "__defaultVhost__/live/demo";

    ASSERT_TRUE(grants->register_grant("relay-ticket", key, kRelayUnderTest, future));
    EXPECT_TRUE(grants->verify("relay-ticket", key, kRelayUnderTest));
    EXPECT_FALSE(grants->verify("relay-ticket", key, Purpose::kWatch));
    EXPECT_FALSE(grants->verify("relay-ticket", key, Purpose::kPublish));

    ASSERT_TRUE(grants->register_grant("watch-only", key, Purpose::kWatch, future));
    EXPECT_FALSE(grants->verify("watch-only", key, kRelayUnderTest));
    ASSERT_TRUE(grants->register_grant("pub-only", key, Purpose::kPublish, future));
    EXPECT_FALSE(grants->verify("pub-only", key, kRelayUnderTest));

    // Re-registering with a different purpose must not succeed or overwrite.
    EXPECT_FALSE(grants->register_grant("relay-ticket", key, Purpose::kWatch, future));
    EXPECT_FALSE(grants->register_grant("watch-only", key, kRelayUnderTest, future));

    std::atomic<int> relay_closes{0};
    std::atomic<int> watch_closes{0};
    auto make_post = [](std::atomic<int>& counter) {
        return [&counter](streamrelay::AsyncTaskFn fn) {
            struct Writer final : streamrelay::ConnectionWriter {
                std::atomic<int>& c;
                explicit Writer(std::atomic<int>& counter) : c(counter) {}
                std::size_t queued_bytes() const override { return 0; }
                void push_unit(streamrelay::SendUnit) override {}
                streamrelay::DropResult drop_pending_droppable() override { return {}; }
                void close_after_flush() override {}
                void close_now(std::string_view) override { ++c; }
            };
            Writer writer(counter);
            fn(writer);
            return true;
        };
    };
    ASSERT_TRUE(grants->authorize("relay-ticket", key, kRelayUnderTest,
                                  {101, {}, make_post(relay_closes), {}}));
    ASSERT_TRUE(grants->authorize("watch-only", key, Purpose::kWatch,
                                  {102, {}, make_post(watch_closes), {}}));

    // Short-lived relay ticket expires and closes its own connection only.
    ASSERT_TRUE(grants->register_grant("short-relay", key, kRelayUnderTest, now_ms() + 60));
    ASSERT_TRUE(grants->authorize("short-relay", key, kRelayUnderTest,
                                  {103, {}, make_post(relay_closes), {}}));
    std::this_thread::sleep_for(90ms);
    EXPECT_GE(grants->sweep_expired(), 1U);
    EXPECT_FALSE(grants->verify("short-relay", key, kRelayUnderTest));
    EXPECT_EQ(relay_closes.load(), 1);
    EXPECT_EQ(watch_closes.load(), 0);

    // Revoke relay ticket closes relay connections only; repeat revoke returns 0.
    EXPECT_EQ(grants->revoke("relay-ticket"), 1U);
    EXPECT_EQ(relay_closes.load(), 2);
    EXPECT_EQ(watch_closes.load(), 0);
    EXPECT_EQ(grants->revoke("relay-ticket"), 0U);
    // Revoked unexpired ticket cannot be revived by re-registration.
    EXPECT_FALSE(grants->register_grant("relay-ticket", key, kRelayUnderTest, future));

    // Control endpoint accepts purpose=relay and rejects unknown purpose strings.
    const std::string secret = "ctl-relay-secret";
    const auto port = free_port();
    auto grants2 = std::make_shared<GrantStore>();
    ControlServer server(ControlConfig{port, secret}, grants2,
                         [](const std::string&) { return streamrelay::access::StreamState{}; });
    ASSERT_TRUE(server.started()) << server.start_error();
    for (int i = 0; i < 50; ++i) {
        if (!http_request(port, "GET /control/v1/streams?stream_key=x HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Control-Token: " +
                                   secret + "\r\n\r\n").empty()) {
            break;
        }
        std::this_thread::sleep_for(10ms);
    }

    const std::string expires = std::to_string(now_ms() + 60000);
    const auto relay_ok = http_request(
        port, post_form("/control/v1/grants",
                        "token=r1&stream_key=__defaultVhost__%2Flive%2Fdemo&purpose=relay&expires_at_ms=" + expires,
                        secret));
    EXPECT_NE(relay_ok.find("HTTP/1.1 200 OK"), std::string::npos) << relay_ok;
    EXPECT_TRUE(grants2->verify("r1", key, kRelayUnderTest));
    EXPECT_FALSE(grants2->verify("r1", key, Purpose::kWatch));

    for (const char* bad_purpose : {"admin", "RELAY", ""}) {
        const std::string body = std::string("token=bad&stream_key=__defaultVhost__%2Flive%2Fdemo&purpose=") +
                                 bad_purpose + "&expires_at_ms=" + expires;
        const auto resp = http_request(port, post_form("/control/v1/grants", body, secret));
        EXPECT_NE(resp.find("HTTP/1.1 400 Bad Request"), std::string::npos) << bad_purpose;
    }
    EXPECT_EQ(grants2->size(), 1U);
}

class AccessEndpointTest : public ::testing::Test {
protected:
    void SetUp() override {
        port = free_port();
        grants = std::make_shared<GrantStore>();
        server = std::make_unique<ControlServer>(ControlConfig{port, secret}, grants,
            [](const std::string&) { return streamrelay::access::StreamState{}; });
        ASSERT_TRUE(server->started()) << server->start_error();
    }

    std::string grant_body(const std::string& token = "boundary-ticket") const {
        return "token=" + token + "&stream_key=__defaultVhost__%2Flive%2Fdemo&purpose=watch&expires_at_ms=" +
               std::to_string(now_ms() + 60000);
    }

    std::uint16_t port = 0;
    const std::string secret = "ctl-boundary-secret";
    std::shared_ptr<GrantStore> grants;
    std::unique_ptr<ControlServer> server;
};

TEST_F(AccessEndpointTest, AC07HeaderAndBodySizeBoundaries) {
    const std::string base = "GET /control/v1/streams?stream_key=demo HTTP/1.1\r\n"
                             "Host: 127.0.0.1\r\nX-Control-Token: " + secret + "\r\nX-Pad: ";
    for (std::size_t size : {8192U, 8193U, 9216U}) {
        SCOPED_TRACE(size);
        const std::string raw = base + std::string(size - base.size() - 4, 'x') + "\r\n\r\n";
        ASSERT_EQ(raw.size(), size);
        const auto response = http_request(port, raw);
        EXPECT_EQ(response.find(size == 8192 ? "HTTP/1.1 200 OK" : "HTTP/1.1 400 Bad Request"), 0U);
    }
    for (std::size_t size : {4096U, 4097U}) {
        SCOPED_TRACE(size);
        std::string body = grant_body("body-" + std::to_string(size)) + "&pad=";
        body.append(size - body.size(), 'p');
        const auto response = http_request(port, post_form("/control/v1/grants", body, secret));
        EXPECT_EQ(response.find(size == 4096 ? "HTTP/1.1 200 OK" : "HTTP/1.1 400 Bad Request"), 0U);
    }
    EXPECT_EQ(grants->size(), 1U);
    EXPECT_TRUE(grants->verify("body-4096", "__defaultVhost__/live/demo", Purpose::kWatch));
}

TEST_F(AccessEndpointTest, AC07RejectMalformedNumericFields) {
    const std::string body = grant_body();
    const auto raw = post_form("/control/v1/grants", body, secret);
    const std::string field = "Content-Length: " + std::to_string(body.size());
    for (const auto& length : std::vector<std::string>{
             std::to_string(body.size()) + "x", "-1", "+12", "184467440737095516160", ""}) {
        SCOPED_TRACE(length);
        std::string request = raw;
        request.replace(request.find(field), field.size(), "Content-Length: " + length);
        EXPECT_EQ(http_request(port, request, 1024, true).find("HTTP/1.1 400 Bad Request"), 0U);
        EXPECT_EQ(grants->size(), 0U);
    }
    for (const auto& expiry : std::vector<std::string>{
             std::to_string(now_ms() + 60000) + "junk", "9223372036854775808", "-1", "0", ""}) {
        SCOPED_TRACE(expiry);
        const std::string malformed = body.substr(0, body.find("expires_at_ms=") + 14) + expiry;
        EXPECT_EQ(http_request(port, post_form("/control/v1/grants", malformed, secret))
                      .find("HTTP/1.1 400 Bad Request"), 0U);
        EXPECT_EQ(grants->size(), 0U);
    }
}

TEST_F(AccessEndpointTest, AC07SegmentedTruncatedAndCoalescedRequests) {
    const auto raw = post_form("/control/v1/grants", grant_body("fragmented"), secret);
    EXPECT_EQ(http_request(port, raw, 1).find("HTTP/1.1 200 OK"), 0U);
    EXPECT_TRUE(grants->verify("fragmented", "__defaultVhost__/live/demo", Purpose::kWatch));
    for (std::size_t cut : {10U, 80U, static_cast<unsigned>(raw.size() - 1)}) {
        SCOPED_TRACE(cut);
        EXPECT_EQ(http_request(port, raw.substr(0, cut), 1, true)
                      .find("HTTP/1.1 400 Bad Request"), 0U);
        EXPECT_EQ(grants->size(), 1U);
    }
    // Each control connection handles one request: never execute an appended command.
    const auto appended = raw + post_form("/control/v1/grants/revoke", "token=fragmented", secret);
    (void)http_request(port, appended, appended.size(), true);
    EXPECT_TRUE(grants->verify("fragmented", "__defaultVhost__/live/demo", Purpose::kWatch));
    EXPECT_EQ(http_request(port, raw).find("HTTP/1.1 200 OK"), 0U);
}

TEST_F(AccessEndpointTest, AC07RejectMalformedFormAndRequestFraming) {
    const std::string body = grant_body();
    const std::string raw = post_form("/control/v1/grants", body, secret);
    std::vector<std::string> malformed;
    malformed.push_back(post_form("/control/v1/grants", body + "&broken=%GG", secret));
    malformed.push_back(post_form("/control/v1/grants", body + "&missing_equals", secret));
    malformed.push_back(post_form("/control/v1/grants", body + "&purpose=publish", secret));
    auto duplicate_header = raw;
    duplicate_header.insert(raw.find("Content-Length:"), "Content-Length: 0\r\n");
    malformed.push_back(duplicate_header);
    auto bad_header = raw;
    bad_header.insert(raw.find("Content-Length:"), "invalid-header\r\n");
    malformed.push_back(bad_header);
    auto transfer_encoding = raw;
    transfer_encoding.insert(raw.find("Content-Length:"), "Transfer-Encoding: chunked\r\n");
    malformed.push_back(transfer_encoding);
    auto bad_version = raw;
    bad_version.replace(raw.find("HTTP/1.1"), 8, "HTTP/9.9");
    malformed.push_back(bad_version);
    for (std::size_t i = 0; i < malformed.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(http_request(port, malformed[i], 1024, true)
                      .find("HTTP/1.1 400 Bad Request"), 0U);
        EXPECT_EQ(grants->size(), 0U);
    }
}

TEST_F(AccessEndpointTest, AC07WrongMethodOnKnownEndpoint) {
    const auto get_grants = "GET /control/v1/grants HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                            "X-Control-Token: " + secret + "\r\n\r\n";
    EXPECT_EQ(http_request(port, get_grants).find("HTTP/1.1 405 Method Not Allowed"), 0U);
    EXPECT_EQ(http_request(port, post_form("/control/v1/streams", "stream_key=demo", secret))
                  .find("HTTP/1.1 405 Method Not Allowed"), 0U);
    EXPECT_EQ(grants->size(), 0U);
}

TEST_F(AccessEndpointTest, ACTicketRenewEndpointValidatesAndDoesNotEchoToken) {
    const auto initial = http_request(port, post_form("/control/v1/grants", grant_body(), secret));
    ASSERT_EQ(initial.find("HTTP/1.1 200 OK"), 0U);
    const auto renewed = http_request(
        port, post_form("/control/v1/grants/renew",
                        "token=boundary-ticket&expires_at_ms=" + std::to_string(now_ms() + 120000),
                        secret));
    EXPECT_EQ(renewed.find("HTTP/1.1 200 OK"), 0U);
    EXPECT_NE(renewed.find("\"ok\":true"), std::string::npos);
    EXPECT_EQ(renewed.find("boundary-ticket"), std::string::npos);

    const auto invalid = http_request(
        port, post_form("/control/v1/grants/renew",
                        "token=missing&expires_at_ms=" + std::to_string(now_ms() + 120000),
                        secret));
    EXPECT_EQ(invalid.find("HTTP/1.1 403 Forbidden"), 0U);

    ASSERT_EQ(grants->revoke("boundary-ticket"), 0U);
    const auto revoked = http_request(
        port, post_form("/control/v1/grants/renew",
                        "token=boundary-ticket&expires_at_ms=" + std::to_string(now_ms() + 180000),
                        secret));
    EXPECT_EQ(revoked.find("HTTP/1.1 403 Forbidden"), 0U);
}

TEST(AccessControlTest, AC07ConcurrentRegisterRevokeAndExpire) {
    GrantStore store;
    constexpr auto key = "__defaultVhost__/live/demo";
    constexpr int kThreads = 8;
    constexpr int kPerThread = 32;
    const auto future = now_ms() + 60000;
    std::promise<void> start;
    const auto ready = start.get_future().share();
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            ready.wait();
            for (int i = 0; i < kPerThread; ++i) {
                const auto token = "race-" + std::to_string(t) + "-" + std::to_string(i);
                EXPECT_TRUE(store.register_grant(token, key, Purpose::kWatch, future));
                EXPECT_TRUE(store.register_grant("shared", key, Purpose::kWatch, future));
                if (i % 2 == 0) {
                    EXPECT_EQ(store.revoke(token), 0U);
                }
                EXPECT_EQ(store.sweep_expired(), 0U);
            }
        });
    }
    start.set_value();
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(store.size(), 1U + kThreads * kPerThread);
    for (int t = 0; t < kThreads; ++t) {
        for (int i = 0; i < kPerThread; ++i) {
            const auto token = "race-" + std::to_string(t) + "-" + std::to_string(i);
            EXPECT_EQ(store.verify(token, key, Purpose::kWatch), i % 2 != 0);
            EXPECT_EQ(store.register_grant(token, key, Purpose::kWatch, future), i % 2 != 0);
        }
    }
    EXPECT_TRUE(store.verify("shared", key, Purpose::kWatch));
}

TEST(AccessControlTest, AC07RevokeWhileAuthorizingClosesOrRejects) {
    constexpr auto key = "__defaultVhost__/live/demo";
    for (int iter = 0; iter < 400; ++iter) {
        GrantStore store;
        ASSERT_TRUE(store.register_grant("ticket", key, Purpose::kWatch, now_ms() + 60000));
        std::size_t posts = 0;
        const streamrelay::SessionContext ctx{7, {}, [&](streamrelay::AsyncTaskFn) {
            ++posts;
            return true;
        }, {}};
        std::promise<void> start;
        const auto ready = start.get_future().share();
        bool admitted = false;
        std::size_t closed = 0;
        std::thread revoker([&] {
            ready.wait();
            closed = store.revoke("ticket");
        });
        std::thread authorizer([&] {
            ready.wait();
            admitted = store.authorize("ticket", key, Purpose::kWatch, ctx);
        });
        start.set_value();
        revoker.join();
        authorizer.join();
        // A rejected connection never entered the store. Its caller sends the error and closes it.
        EXPECT_EQ(posts, admitted ? 1U : 0U) << "iteration " << iter;
        EXPECT_EQ(closed, posts);
        EXPECT_FALSE(store.authorize("ticket", key, Purpose::kWatch, ctx));
        EXPECT_FALSE(store.verify("ticket", key, Purpose::kWatch));
        EXPECT_EQ(store.revoke("ticket"), 0U);
        EXPECT_EQ(posts, closed);
    }
}

TEST(AccessControlTest, AC04FullWorkerQueueStillClosesRevokedConnection) {
    using namespace streamrelay;
    GrantStore store;
    constexpr auto key = "__defaultVhost__/live/demo";
    ASSERT_TRUE(store.register_grant("ticket", key, Purpose::kWatch, now_ms() + 60000));
    std::promise<std::size_t> result;
    auto posted = result.get_future();
    // Fill the real inbox in one owner callback, before the worker can drain it.
    struct SaturateInbox final : Session {
        GrantStore& store;
        std::promise<std::size_t>& result;
        SaturateInbox(GrantStore& grants, std::promise<std::size_t>& completion)
            : store(grants), result(completion) {}
        void on_open(const SessionContext& ctx) override {
            EXPECT_TRUE(store.authorize("ticket", "__defaultVhost__/live/demo", Purpose::kWatch, ctx));
            for (std::size_t i = 0; i < kMaxWorkerTasks; ++i) {
                if (!ctx.post_task([](ConnectionWriter&) {})) {
                    ADD_FAILURE() << "unexpected full queue at " << i;
                    break;
                }
            }
            result.set_value(store.revoke("ticket"));
        }
        SessionAction on_data(std::string_view, ConnectionSink&) override {
            return SessionAction::kContinue;
        }
    };
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    Fd server(pair[0]), peer(pair[1]);
    const timeval timeout{3, 0};
    ASSERT_EQ(setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    Slots slots;
    Shutdown stop;
    Worker worker(Options{}, slots, stop, [&] {
        return std::make_unique<SaturateInbox>(store, result);
    });
    ASSERT_NE(worker.submit(std::move(server)), 0U);
    ASSERT_EQ(posted.wait_for(3s), std::future_status::ready);
    // The normal task was rejected; the separate close slot must still produce EOF.
    EXPECT_EQ(posted.get(), 0U);
    char byte;
    EXPECT_EQ(recv(peer.get(), &byte, 1, 0), 0);
    EXPECT_FALSE(store.verify("ticket", key, Purpose::kWatch));
    EXPECT_EQ(store.revoke("ticket"), 0U);
}

TEST(AccessControlTest, ACTicketPersistenceRestoresAllPurposesWithoutRawTokens) {
    TemporaryGrantState state;
    state.create_empty();
    const std::string key = "__defaultVhost__/live/persistent";
    const auto expiry = now_ms() + 60000;
    const std::vector<std::pair<std::string, Purpose>> tickets = {
        {"publish-secret", Purpose::kPublish}, {"watch-secret", Purpose::kWatch},
        {"relay-secret", Purpose::kRelay}, {"rtc-publish-secret", Purpose::kRtcPublish},
        {"rtc-listen-secret", Purpose::kRtcListen}};

    {
        GrantStore store(state.path().string());
        for (const auto& [token, purpose] : tickets) {
            ASSERT_TRUE(store.register_grant(token, key, purpose, expiry, "session-a"));
        }
        EXPECT_EQ(store.size(), tickets.size());
    }

    std::ifstream input(state.path());
    const std::string persisted((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
    ASSERT_TRUE(input.good() || input.eof());
    EXPECT_EQ(persisted.find("publish-secret"), std::string::npos);
    EXPECT_EQ(persisted.find("watch-secret"), std::string::npos);
    EXPECT_NE(persisted.find("STREAMRELAY_GRANTS_V1"), std::string::npos);
    struct stat state_stat {};
    ASSERT_EQ(stat(state.path().c_str(), &state_stat), 0);
    EXPECT_EQ(state_stat.st_mode & 0777, 0600);

    GrantStore restored(state.path().string());
    for (const auto& [token, purpose] : tickets) {
        EXPECT_TRUE(restored.verify(token, key, purpose));
    }
}

TEST(AccessControlTest, ACTicketCorruptStateFailsFast) {
    TemporaryGrantState state;
    const std::vector<std::string> corrupt = {
        "STREAMRELAY_GRANTS_V1\nCOUNT 1\ntruncated\nCHECKSUM 0000000000000000000000000000000000000000000000000000000000000000\n",
        "STREAMRELAY_GRANTS_V1\nCOUNT 1\nzzzz\t00\t\t9\t1\t0\nCHECKSUM 0000000000000000000000000000000000000000000000000000000000000000\n",
        "STREAMRELAY_GRANTS_V1\nCOUNT 1\n0000000000000000000000000000000000000000000000000000000000000000\t00\t\t0\tbad\t0\nCHECKSUM 0000000000000000000000000000000000000000000000000000000000000000\n",
    };
    for (const auto& content : corrupt) {
        std::ofstream output(state.path());
        output << content;
        output.close();
        ASSERT_EQ(chmod(state.path().c_str(), 0600), 0);
        EXPECT_THROW((GrantStore(state.path().string())), std::runtime_error);
    }
}

TEST(AccessControlTest, ACTicketMemoryModeDoesNotCreateStateFile) {
    TemporaryGrantState state;
    GrantStore store;
    ASSERT_TRUE(store.register_grant("memory-secret", "__defaultVhost__/live/memory",
                                     Purpose::kWatch, now_ms() + 60000));
    EXPECT_FALSE(std::filesystem::exists(state.path()));
}

TEST(AccessControlTest, ACTicketRenewalPreservesIdentityAndRejectsInvalidStates) {
    TemporaryGrantState state;
    state.create_empty();
    const std::string key = "__defaultVhost__/live/renew";
    GrantStore store(state.path().string());
    ASSERT_TRUE(store.register_grant("renew-secret", key, Purpose::kRelay,
                                     now_ms() + 1000, "group-a"));
    EXPECT_TRUE(store.renew_grant("renew-secret", now_ms() + 60000));
    EXPECT_TRUE(store.verify("renew-secret", key, Purpose::kRelay));
    EXPECT_FALSE(store.verify("renew-secret", key, Purpose::kWatch));
    EXPECT_FALSE(store.renew_grant("missing", now_ms() + 60000));
    EXPECT_TRUE(store.revoke("renew-secret") == 0);
    EXPECT_FALSE(store.renew_grant("renew-secret", now_ms() + 120000));
}

TEST(AccessControlTest, ACTicketConcurrentRevokeRenewAndSweepClosesOnce) {
    GrantStore store;
    const std::string key = "__defaultVhost__/live/concurrent";
    ASSERT_TRUE(store.register_grant("concurrent-secret", key, Purpose::kWatch,
                                     now_ms() + 60000, "group-concurrent"));
    std::atomic<int> closes{0};
    const streamrelay::SessionContext ctx{
        501, {}, [&closes](streamrelay::AsyncTaskFn task) {
            struct Writer final : streamrelay::ConnectionWriter {
                std::atomic<int>& closes;
                explicit Writer(std::atomic<int>& value) : closes(value) {}
                std::size_t queued_bytes() const override { return 0; }
                void push_unit(streamrelay::SendUnit) override {}
                streamrelay::DropResult drop_pending_droppable() override { return {}; }
                void close_after_flush() override {}
                void close_now(std::string_view) override { ++closes; }
            } writer(closes);
            task(writer);
            return true;
        }, {}};
    ASSERT_TRUE(store.authorize("concurrent-secret", key, Purpose::kWatch, ctx));
    std::promise<void> start;
    const auto ready = start.get_future().share();
    std::thread renewer([&] {
        ready.wait();
        for (int i = 0; i < 100; ++i) {
            (void)store.renew_grant("concurrent-secret", now_ms() + 60000 + i);
        }
    });
    std::thread sweeper([&] {
        ready.wait();
        for (int i = 0; i < 100; ++i) (void)store.sweep_expired();
    });
    std::thread revoker([&] {
        ready.wait();
        (void)store.revoke("concurrent-secret");
    });
    start.set_value();
    renewer.join();
    sweeper.join();
    revoker.join();
    EXPECT_EQ(closes.load(), 1);
    EXPECT_FALSE(store.renew_grant("concurrent-secret", now_ms() + 120000));
    EXPECT_FALSE(store.verify("concurrent-secret", key, Purpose::kWatch));
}

}  // namespace
