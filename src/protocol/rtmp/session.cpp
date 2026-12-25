#include "session.hpp"

#include "amf0.hpp"

#include <cstdio>

namespace streamrelay::rtmp {

namespace {

constexpr std::uint32_t kCsidProtocolControl = 2;
constexpr std::uint32_t kCsidCommand = 3;
constexpr std::uint32_t kCsidStreamCommand = 5;
constexpr std::uint16_t kUserControlPingRequest = 6;
constexpr std::uint16_t kUserControlPingResponse = 7;

std::string make_be32_payload(std::uint32_t value) {
    std::string out(4, '\0');
    out[0] = static_cast<char>((value >> 24) & 0xFF);
    out[1] = static_cast<char>((value >> 16) & 0xFF);
    out[2] = static_cast<char>((value >> 8) & 0xFF);
    out[3] = static_cast<char>(value & 0xFF);
    return out;
}

std::uint16_t read_be16(const char* ptr) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(static_cast<std::uint8_t>(ptr[0])) << 8) |
        static_cast<std::uint16_t>(static_cast<std::uint8_t>(ptr[1])));
}

std::uint32_t read_be32(const char* ptr) {
    return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[2])) << 8) |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[3]));
}

}  // namespace

RtmpSession::RtmpSession(PublishRegistry& registry, MediaObserver observer,
                         PublishLifecycleObserver lifecycle_observer,
                         std::shared_ptr<streamrelay::access::GrantStore> grants)
    : registry_(registry),
      observer_(std::move(observer)),
      lifecycle_observer_(std::move(lifecycle_observer)),
      grants_(std::move(grants)) {}

RtmpSession::~RtmpSession() {
    release_publish();
}

void RtmpSession::release_publish() {
    if (!publishing_) {
        return;
    }
    publishing_ = false;
    if (grants_ && !publish_token_.empty()) {
        grants_->detach(publish_token_, ctx_.connection_id);
        publish_token_.clear();
    }
    registry_.release(stream_key_, generation_);
    if (lifecycle_observer_) {
        lifecycle_observer_(stream_key_, generation_, false);
    }
    std::fprintf(stderr,
                 "RTMP_PUBLISH_STOP key=%s gen=%llu audio=%llu video=%llu data=%llu bytes=%llu\n",
                 stream_key_.to_string().c_str(),
                 static_cast<unsigned long long>(generation_),
                 static_cast<unsigned long long>(stats_.audio_messages),
                 static_cast<unsigned long long>(stats_.video_messages),
                 static_cast<unsigned long long>(stats_.data_messages),
                 static_cast<unsigned long long>(stats_.media_bytes));
}

void RtmpSession::on_close() {
    state_ = State::kClosed;
    release_publish();
}

SessionAction RtmpSession::on_data(std::string_view data, ConnectionSink& sink) {
    if (state_ == State::kClosed) {
        return SessionAction::kClose;
    }

    bytes_received_ += data.size();

    if (state_ == State::kHandshake) {
        std::string response;
        std::size_t consumed = 0;
        const HandshakeStatus hs = handshake_.feed(data, response, consumed);
        if (hs == HandshakeStatus::kError) {
            std::fputs("RTMP_REJECT invalid_handshake\n", stderr);
            state_ = State::kClosed;
            return SessionAction::kClose;
        }
        if (!response.empty() && !sink.send(response)) {
            state_ = State::kClosed;
            return SessionAction::kClose;
        }
        if (hs == HandshakeStatus::kNeedMore) {
            return SessionAction::kContinue;
        }
        // Handshake complete; forward any trailing bytes in the same packet to ChunkDecoder.
        data.remove_prefix(consumed);
        state_ = State::kConnected;
        // Not yet received RTMP connect command; track via app_.empty() / stream_id_.
        // Reset state_ to a pre-connect marker? Use kHandshake only for handshake;
        // we distinguish pre-connect by checking connected_ via app_ or a dedicated state.
        // Wait: handle_connect checks state_ explicitly below.
    }

    if (!data.empty()) {
        bool ok = true;
        const DecodeStatus status = decoder_.feed(data, [&](RtmpMessage&& msg) {
            ok = handle_message(std::move(msg), sink);
            return ok;
        });
        if (status == DecodeStatus::kError || !ok) {
            state_ = State::kClosed;
            return SessionAction::kClose;
        }
    }

    if (!maybe_send_ack(sink)) {
        state_ = State::kClosed;
        return SessionAction::kClose;
    }
    return state_ == State::kClosed ? SessionAction::kClose : SessionAction::kContinue;
}

bool RtmpSession::maybe_send_ack(ConnectionSink& sink) {
    if (window_ack_size_ == 0) {
        return true;
    }
    if (bytes_received_ - last_ack_sent_ >= window_ack_size_) {
        last_ack_sent_ = bytes_received_;
        RtmpMessage ack;
        ack.type_id = kMsgAcknowledgement;
        ack.stream_id = 0;
        ack.payload = make_be32_payload(static_cast<std::uint32_t>(bytes_received_ & 0xFFFFFFFFu));
        return send_message(kCsidProtocolControl, ack, sink);
    }
    return true;
}

bool RtmpSession::send_message(std::uint32_t csid, const RtmpMessage& msg, ConnectionSink& sink) {
    std::string wire;
    encode_chunk(csid, msg, out_chunk_size_, wire);
    return sink.send(wire);
}

bool RtmpSession::send_status(std::uint32_t stream_id, std::string level, std::string code,
                              std::string description, ConnectionSink& sink) {
    RtmpMessage reply;
    reply.type_id = kMsgCommandAmf0;
    reply.stream_id = stream_id;
    encode_amf0(Amf0Value::make_string("onStatus"), reply.payload);
    encode_amf0(Amf0Value::make_number(0.0), reply.payload);
    encode_amf0(Amf0Value::make_null(), reply.payload);
    encode_amf0(Amf0Value::make_object({
                    {"level", Amf0Value::make_string(std::move(level))},
                    {"code", Amf0Value::make_string(std::move(code))},
                    {"description", Amf0Value::make_string(std::move(description))},
                }),
                reply.payload);
    return send_message(kCsidStreamCommand, reply, sink);
}

bool RtmpSession::handle_message(RtmpMessage&& msg, ConnectionSink& sink) {
    switch (msg.type_id) {
        case kMsgSetChunkSize:
        case kMsgAbort:
        case kMsgAcknowledgement:
            return true;
        case kMsgWindowAckSize:
            if (msg.payload.size() != 4) {
                return false;
            }
            window_ack_size_ = read_be32(msg.payload.data());
            return true;
        case kMsgSetPeerBandwidth:
            return msg.payload.size() == 5;
        case kMsgUserControl:
            return handle_user_control(msg, sink);
        case kMsgCommandAmf0:
            return handle_command(msg, sink);
        case kMsgDataAmf0:
        case kMsgAudio:
        case kMsgVideo:
            if (state_ != State::kPublishing || msg.stream_id != stream_id_) {
                std::fputs("RTMP_REJECT unexpected_media\n", stderr);
                return false;
            }
            if (msg.type_id == kMsgAudio) {
                ++stats_.audio_messages;
            } else if (msg.type_id == kMsgVideo) {
                ++stats_.video_messages;
            } else {
                ++stats_.data_messages;
            }
            stats_.media_bytes += msg.payload.size();
            if (observer_) {
                observer_(stream_key_, generation_, msg);
            }
            return true;
        default:
            return true;
    }
}

bool RtmpSession::handle_user_control(const RtmpMessage& msg, ConnectionSink& sink) {
    if (msg.payload.size() < 2) {
        return false;
    }
    const std::uint16_t event_type = read_be16(msg.payload.data());
    if (event_type == kUserControlPingRequest) {
        if (msg.payload.size() < 6) {
            return false;
        }
        RtmpMessage pong;
        pong.type_id = kMsgUserControl;
        pong.stream_id = 0;
        pong.payload.resize(6);
        pong.payload[0] = static_cast<char>((kUserControlPingResponse >> 8) & 0xFF);
        pong.payload[1] = static_cast<char>(kUserControlPingResponse & 0xFF);
        for (std::size_t i = 2; i < 6; ++i) {
            pong.payload[i] = msg.payload[i];
        }
        return send_message(kCsidProtocolControl, pong, sink);
    }
    return true;
}

bool RtmpSession::handle_command(const RtmpMessage& msg, ConnectionSink& sink) {
    std::vector<Amf0Value> args;
    if (!decode_amf0(msg.payload, args) || args.size() < 2 ||
        args[0].type != Amf0Type::kString || args[1].type != Amf0Type::kNumber) {
        std::fputs("RTMP_REJECT invalid_amf0_command\n", stderr);
        return false;
    }
    const std::string& cmd = args[0].string;
    const double txn_id = args[1].number;

    if (cmd == "connect") {
        return handle_connect(txn_id, args, sink);
    }
    if (app_.empty()) {
        std::fputs("RTMP_REJECT command_before_connect\n", stderr);
        return false;
    }
    if (cmd == "releaseStream" || cmd == "FCPublish") {
        if (txn_id != 0.0) {
            RtmpMessage reply;
            reply.type_id = kMsgCommandAmf0;
            reply.stream_id = 0;
            encode_amf0(Amf0Value::make_string("_result"), reply.payload);
            encode_amf0(Amf0Value::make_number(txn_id), reply.payload);
            encode_amf0(Amf0Value::make_null(), reply.payload);
            encode_amf0(Amf0Value::make_null(), reply.payload);
            return send_message(kCsidCommand, reply, sink);
        }
        return true;
    }
    if (cmd == "createStream") {
        return handle_create_stream(txn_id, sink);
    }
    if (cmd == "publish") {
        return handle_publish(msg, args, sink);
    }
    if (cmd == "FCUnpublish" || cmd == "deleteStream") {
        release_publish();
        if (state_ == State::kPublishing) {
            state_ = State::kStreamCreated;
        }
        return true;
    }
    if (cmd == "play") {
        std::fputs("RTMP_REJECT play_unsupported\n", stderr);
        send_status(msg.stream_id, "error", "NetStream.Play.Failed",
                    "Playback is not supported", sink);
        state_ = State::kClosed;
        return true;
    }
    return true;
}

bool RtmpSession::handle_connect(double txn_id, const std::vector<Amf0Value>& args,
                                 ConnectionSink& sink) {
    if (!app_.empty() || args.size() < 3 || args[2].type != Amf0Type::kObject) {
        std::fputs("RTMP_REJECT invalid_connect\n", stderr);
        return false;
    }
    const Amf0Value& obj = args[2];
    if (const auto* app = obj.find("app"); app && app->type == Amf0Type::kString) {
        app_ = app->string;
    }
    if (const auto* tc_url = obj.find("tcUrl"); tc_url && tc_url->type == Amf0Type::kString) {
        tc_url_ = tc_url->string;
    }
    if (app_.empty() && tc_url_.empty()) {
        std::fputs("RTMP_REJECT missing_app\n", stderr);
        return false;
    }
    if (app_.empty()) {
        // Allow deriving app from tcUrl later; set non-empty marker so connect is recorded.
        app_ = "/";
    }

    // 1. Window Acknowledgement Size
    RtmpMessage win_ack;
    win_ack.type_id = kMsgWindowAckSize;
    win_ack.stream_id = 0;
    win_ack.payload = make_be32_payload(window_ack_size_);
    if (!send_message(kCsidProtocolControl, win_ack, sink)) {
        return false;
    }

    // 2. Set Peer Bandwidth (Dynamic = 2)
    RtmpMessage peer_bw;
    peer_bw.type_id = kMsgSetPeerBandwidth;
    peer_bw.stream_id = 0;
    peer_bw.payload = make_be32_payload(window_ack_size_);
    peer_bw.payload.push_back(2);
    if (!send_message(kCsidProtocolControl, peer_bw, sink)) {
        return false;
    }

    // 3. Set Chunk Size (4096)
    RtmpMessage chunk_sz;
    chunk_sz.type_id = kMsgSetChunkSize;
    chunk_sz.stream_id = 0;
    chunk_sz.payload = make_be32_payload(kServerOutChunkSize);
    if (!send_message(kCsidProtocolControl, chunk_sz, sink)) {
        return false;
    }
    out_chunk_size_ = kServerOutChunkSize;

    // 4. _result for connect
    RtmpMessage result;
    result.type_id = kMsgCommandAmf0;
    result.stream_id = 0;
    encode_amf0(Amf0Value::make_string("_result"), result.payload);
    encode_amf0(Amf0Value::make_number(txn_id), result.payload);
    encode_amf0(Amf0Value::make_object({
                    {"fmsVer", Amf0Value::make_string("FMS/3,0,1,123")},
                    {"capabilities", Amf0Value::make_number(31.0)},
                }),
                result.payload);
    encode_amf0(Amf0Value::make_object({
                    {"level", Amf0Value::make_string("status")},
                    {"code", Amf0Value::make_string("NetConnection.Connect.Success")},
                    {"description", Amf0Value::make_string("Connection succeeded.")},
                    {"objectEncoding", Amf0Value::make_number(0.0)},
                }),
                result.payload);
    return send_message(kCsidCommand, result, sink);
}

bool RtmpSession::handle_create_stream(double txn_id, ConnectionSink& sink) {
    if (state_ != State::kConnected) {
        std::fputs("RTMP_REJECT invalid_create_stream\n", stderr);
        return false;
    }
    stream_id_ = 1;
    state_ = State::kStreamCreated;

    RtmpMessage result;
    result.type_id = kMsgCommandAmf0;
    result.stream_id = 0;
    encode_amf0(Amf0Value::make_string("_result"), result.payload);
    encode_amf0(Amf0Value::make_number(txn_id), result.payload);
    encode_amf0(Amf0Value::make_null(), result.payload);
    encode_amf0(Amf0Value::make_number(static_cast<double>(stream_id_)), result.payload);
    return send_message(kCsidCommand, result, sink);
}

bool RtmpSession::handle_publish(const RtmpMessage& msg, const std::vector<Amf0Value>& args,
                                 ConnectionSink& sink) {
    if (state_ != State::kStreamCreated || msg.stream_id != stream_id_ ||
        args.size() < 4 || args[3].type != Amf0Type::kString) {
        std::fputs("RTMP_REJECT invalid_publish\n", stderr);
        return false;
    }

    const std::string_view app_arg = (app_ == "/") ? std::string_view{} : std::string_view{app_};
    const auto normalized = normalize_stream_key(tc_url_, app_arg, args[3].string);
    if (!normalized) {
        std::fputs("RTMP_REJECT invalid_stream_key\n", stderr);
        send_status(stream_id_, "error", "NetStream.Publish.BadName", "Invalid stream key", sink);
        state_ = State::kClosed;
        return true;
    }

    std::string_view token;
    if (grants_) {
        token = streamrelay::access::token_from_query(args[3].string);
        if (!grants_->authorize(token, normalized->to_string(), access::Purpose::kPublish, ctx_)) {
            std::fprintf(stderr, "RTMP_REJECT unauthorized key=%s\n",
                         normalized->to_string().c_str());
            send_status(stream_id_, "error", "NetStream.Publish.Unauthorized",
                        "Invalid publish token", sink);
            state_ = State::kClosed;
            return true;
        }
    }

    const auto gen = registry_.try_acquire(*normalized);
    if (!gen) {
        if (grants_) grants_->detach(token, ctx_.connection_id);
        std::fprintf(stderr, "RTMP_REJECT duplicate_publisher key=%s\n",
                     normalized->to_string().c_str());
        send_status(stream_id_, "error", "NetStream.Publish.BadName",
                    "Stream is already being published", sink);
        state_ = State::kClosed;
        return true;
    }

    stream_key_ = *normalized;
    generation_ = *gen;
    publishing_ = true;
    state_ = State::kPublishing;
    if (grants_) publish_token_.assign(token);
    if (lifecycle_observer_) {
        lifecycle_observer_(stream_key_, generation_, true);
    }

    std::fprintf(stderr, "RTMP_PUBLISH_START key=%s gen=%llu\n",
                 stream_key_.to_string().c_str(),
                 static_cast<unsigned long long>(generation_));

    return send_status(stream_id_, "status", "NetStream.Publish.Start", "Start publishing", sink);
}

SessionFactory make_rtmp_session_factory(std::shared_ptr<PublishRegistry> registry,
                                         MediaObserver observer,
                                         PublishLifecycleObserver lifecycle_observer,
                                         std::shared_ptr<streamrelay::access::GrantStore> grants) {
    return [registry = std::move(registry), observer = std::move(observer),
            lifecycle_observer = std::move(lifecycle_observer), grants = std::move(grants)] {
        return std::make_unique<RtmpSession>(*registry, observer, lifecycle_observer, grants);
    };
}

}  // namespace streamrelay::rtmp
