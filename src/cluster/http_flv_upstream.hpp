#pragma once

#include "cluster/edge_relay.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace streamrelay::cluster {

struct OriginEndpoint {
    std::string host;
    std::uint16_t port = 0;
};

// Parses "<host>:<port>" (port 1..65535). Rejects empty host, control chars, or invalid port.
bool parse_origin_endpoint(std::string_view spec, OriginEndpoint& out);

class TcpHttpFlvUpstream final : public UpstreamTransport,
                                 public std::enable_shared_from_this<TcpHttpFlvUpstream> {
public:
    explicit TcpHttpFlvUpstream(OriginEndpoint origin, std::string relay_token = {});
    ~TcpHttpFlvUpstream() override;

    std::shared_ptr<UpstreamHandle> start_pull(const std::string& stream_key,
                                               std::uint64_t generation,
                                               UpstreamCallbacks callbacks) override;
    void shutdown() override;

private:
    struct PullSession;
    struct Command;
    class Handle;

    void cancel_session(std::uint64_t session_id);
    void wake_loop();
    void run_loop();
    void handle_start(Command& cmd);
    void handle_cancel(std::uint64_t session_id);
    void close_session(std::uint64_t session_id, bool notify, bool graceful_eof, int http_status);

    OriginEndpoint origin_;
    std::string relay_token_;
    int epoll_fd_ = -1;
    int wake_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> next_session_id_{1};

    std::mutex cmd_mutex_;
    std::vector<Command> pending_cmds_;

    std::unordered_map<std::uint64_t, std::unique_ptr<PullSession>> sessions_;
    std::thread io_thread_;
};

}  // namespace streamrelay::cluster
