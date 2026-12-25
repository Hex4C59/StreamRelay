#pragma once

#include "chunk.hpp"
#include "handshake.hpp"
#include "access/control.hpp"
#include "net/session.hpp"
#include "registry.hpp"
#include "stream_key.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace streamrelay::rtmp {

struct IngestStats {
    std::uint64_t audio_messages = 0;
    std::uint64_t video_messages = 0;
    std::uint64_t data_messages = 0;
    std::uint64_t media_bytes = 0;
};

using MediaObserver =
    std::function<void(const StreamKey&, std::uint64_t generation, const RtmpMessage&)>;
using PublishLifecycleObserver =
    std::function<void(const StreamKey&, std::uint64_t generation, bool started)>;

class RtmpSession final : public Session {
public:
    explicit RtmpSession(PublishRegistry& registry, MediaObserver observer = {},
                         PublishLifecycleObserver lifecycle_observer = {},
                         std::shared_ptr<streamrelay::access::GrantStore> grants = {});
    ~RtmpSession() override;

    SessionAction on_data(std::string_view data, ConnectionSink& sink) override;
    void on_open(const SessionContext& ctx) override { ctx_ = ctx; }
    void on_close() override;

    const IngestStats& stats() const { return stats_; }
    bool publishing() const { return publishing_; }
    std::uint64_t generation() const { return generation_; }

private:
    enum class State {
        kHandshake,
        kConnected,
        kStreamCreated,
        kPublishing,
        kClosed,
    };

    bool handle_message(RtmpMessage&& msg, ConnectionSink& sink);
    bool handle_user_control(const RtmpMessage& msg, ConnectionSink& sink);
    bool handle_command(const RtmpMessage& msg, ConnectionSink& sink);
    bool handle_connect(double txn_id, const std::vector<struct Amf0Value>& args,
                        ConnectionSink& sink);
    bool handle_create_stream(double txn_id, ConnectionSink& sink);
    bool handle_publish(const RtmpMessage& msg, const std::vector<struct Amf0Value>& args,
                        ConnectionSink& sink);
    bool send_message(std::uint32_t csid, const RtmpMessage& msg, ConnectionSink& sink);
    bool send_status(std::uint32_t stream_id, std::string level, std::string code,
                     std::string description, ConnectionSink& sink);
    bool maybe_send_ack(ConnectionSink& sink);
    void release_publish();

    PublishRegistry& registry_;
    MediaObserver observer_;
    PublishLifecycleObserver lifecycle_observer_;
    State state_ = State::kHandshake;
    Handshake handshake_;
    ChunkDecoder decoder_;

    std::uint32_t out_chunk_size_ = kDefaultChunkSize;
    std::uint32_t window_ack_size_ = 2500000;
    std::uint64_t bytes_received_ = 0;
    std::uint64_t last_ack_sent_ = 0;

    std::string tc_url_;
    std::string app_;
    std::string publish_token_;
    std::shared_ptr<streamrelay::access::GrantStore> grants_;
    SessionContext ctx_;
    std::uint32_t stream_id_ = 0;
    bool publishing_ = false;
    StreamKey stream_key_;
    std::uint64_t generation_ = 0;
    IngestStats stats_;
};

SessionFactory make_rtmp_session_factory(std::shared_ptr<PublishRegistry> registry,
                                         MediaObserver observer = {},
                                         PublishLifecycleObserver lifecycle_observer = {},
                                         std::shared_ptr<streamrelay::access::GrantStore> grants = {});

}  // namespace streamrelay::rtmp
