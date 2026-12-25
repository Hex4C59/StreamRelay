#pragma once

#include "media/slow_reader.hpp"
#include "media/stream_hub.hpp"
#include "net/session.hpp"
#include "access/control.hpp"
#include "protocol/hls/hls_manager.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace streamrelay::flv {

constexpr std::size_t kMaxHttpHeaderBytes = 8 * 1024;

struct HttpRequest {
    std::string method;
    std::string target;
    std::string host;
    std::string relay_token;
    bool has_relay_token = false;
};

enum class HttpParseStatus : std::uint8_t {
    kNeedMore = 0,
    kOk = 1,
    kError = 2,
};

class HttpRequestParser {
public:
    HttpParseStatus feed(std::string_view data, HttpRequest& out);
    void reset();

private:
    std::string buffer_;
};

// Parses HTTP Host + path (e.g. "/live/demo.flv?token=x") into normalized StreamKey string.
bool normalize_http_stream_key(std::string_view host, std::string_view target,
                               std::string& out_key);

enum class RelayAcquireResult : std::uint8_t {
    kOk = 0,
    kLimited = 1,
    kUpstreamDenied = 2,
};

struct EdgeRelayHooks {
    std::function<RelayAcquireResult(const std::string& stream_key)> acquire_flv;
    std::function<void(const std::string& stream_key)> release_flv;
    std::function<RelayAcquireResult(const std::string& stream_key)> touch_hls;
    std::function<bool(const std::string& stream_key)> is_pulling;
};

class HttpFlvSession final : public Session {
public:
    explicit HttpFlvSession(std::shared_ptr<media::StreamHub> hub,
                            std::chrono::milliseconds wait_timeout = std::chrono::milliseconds(5000),
                            media::SlowReaderConfig slow_reader_config = {},
                            std::shared_ptr<hls::HlsManager> hls = nullptr,
                            EdgeRelayHooks relay_hooks = {},
                            std::shared_ptr<streamrelay::access::GrantStore> grants = {});
    ~HttpFlvSession() override;

    void on_open(const SessionContext& ctx) override;
    SessionAction on_data(std::string_view data, ConnectionSink& sink) override;
    void on_close() override;
    bool exempt_idle_timeout() const override { return streaming_->load(std::memory_order_acquire); }

private:
    void unsubscribe_if_needed();
    void release_relay_if_needed();
    bool authorize(const HttpRequest& req, std::string_view stream_key, bool allow_relay_header,
                   ConnectionSink& sink);
    SessionAction handle_hls_playlist(const HttpRequest& req, std::string_view path_only,
                                      ConnectionSink& sink);
    SessionAction handle_hls_segment(const HttpRequest& req, std::string_view path_only,
                                     ConnectionSink& sink);

    std::shared_ptr<media::StreamHub> hub_;
    std::chrono::milliseconds wait_timeout_;
    media::SlowReaderConfig slow_reader_config_;
    std::shared_ptr<hls::HlsManager> hls_;
    EdgeRelayHooks relay_hooks_;
    std::shared_ptr<streamrelay::access::GrantStore> grants_;
    SessionContext ctx_;
    HttpRequestParser parser_;

    std::atomic<bool> closed_{false};
    std::shared_ptr<std::atomic<bool>> streaming_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> subscribed_{false};
    std::atomic<bool> relay_acquired_{false};
    bool header_received_ = false;
    std::string stream_key_;
    std::string bound_token_;
    std::uint64_t subscriber_id_ = 0;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

SessionFactory make_http_flv_session_factory(
    std::shared_ptr<media::StreamHub> hub,
    std::chrono::milliseconds wait_timeout = std::chrono::milliseconds(5000),
    media::SlowReaderConfig slow_reader_config = {},
    std::shared_ptr<hls::HlsManager> hls = nullptr,
    EdgeRelayHooks relay_hooks = {},
    std::shared_ptr<streamrelay::access::GrantStore> grants = {});

}  // namespace streamrelay::flv
