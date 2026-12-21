#include "chunk.hpp"

#include <algorithm>

namespace streamrelay::rtmp {

namespace {

std::uint32_t read_be24(const char* ptr) {
    return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[0])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[1])) << 8) |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[2]));
}

std::uint32_t read_be32(const char* ptr) {
    return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[2])) << 8) |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[3]));
}

std::uint32_t read_le32(const char* ptr) {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ptr[3])) << 24);
}

void write_be24(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void write_be32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void write_le32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
}

void write_basic_header(std::string& out, std::uint8_t fmt, std::uint32_t csid) {
    const auto fmt_bits = static_cast<std::uint8_t>((fmt & 0x03) << 6);
    if (csid < 64) {
        out.push_back(static_cast<char>(fmt_bits | static_cast<std::uint8_t>(csid)));
    } else if (csid < 320) {
        out.push_back(static_cast<char>(fmt_bits));
        out.push_back(static_cast<char>(csid - 64));
    } else {
        const std::uint32_t adjusted = csid - 64;
        out.push_back(static_cast<char>(fmt_bits | 1));
        out.push_back(static_cast<char>(adjusted & 0xFF));
        out.push_back(static_cast<char>((adjusted >> 8) & 0xFF));
    }
}

std::size_t message_size_limit(std::uint8_t type_id) {
    if (type_id == kMsgAudio || type_id == kMsgVideo) {
        return kMaxMediaMessageSize;
    }
    return kMaxControlMessageSize;
}

}  // namespace

DecodeStatus ChunkDecoder::feed(std::string_view input, const MessageCallback& on_message) {
    if (!input.empty()) {
        buffer_.append(input.data(), input.size());
    }

    for (;;) {
        const std::size_t avail = buffer_.size() - offset_;
        if (avail < 1) {
            break;
        }
        const char* base = buffer_.data() + offset_;
        const auto b0 = static_cast<std::uint8_t>(base[0]);
        const std::uint8_t fmt = (b0 >> 6) & 0x03;
        const std::uint8_t csid_low = b0 & 0x3F;

        std::size_t header_pos = 1;
        std::uint32_t csid = csid_low;
        if (csid_low == 0) {
            if (avail < 2) {
                break;
            }
            csid = 64u + static_cast<std::uint8_t>(base[1]);
            header_pos = 2;
        } else if (csid_low == 1) {
            if (avail < 3) {
                break;
            }
            csid = 64u + static_cast<std::uint8_t>(base[1]) +
                   256u * static_cast<std::uint8_t>(base[2]);
            header_pos = 3;
        }

        auto it = streams_.find(csid);
        if (it == streams_.end()) {
            if (fmt != 0 || streams_.size() >= kMaxActiveCsids) {
                return DecodeStatus::kError;
            }
            it = streams_.emplace(csid, CsState{}).first;
        }
        CsState& state = it->second;
        if (fmt != 0 && !state.initialized) {
            return DecodeStatus::kError;
        }

        std::size_t msg_header_len = 0;
        if (fmt == 0) {
            msg_header_len = 11;
        } else if (fmt == 1) {
            msg_header_len = 7;
        } else if (fmt == 2) {
            msg_header_len = 3;
        }
        if (avail < header_pos + msg_header_len) {
            break;
        }

        const char* mh = base + header_pos;
        std::uint32_t raw_ts = 0;
        std::uint32_t msg_len = state.message_length;
        std::uint8_t msg_type = state.message_type_id;
        std::uint32_t msg_stream_id = state.message_stream_id;
        bool need_ext_ts = false;

        if (fmt == 0) {
            raw_ts = read_be24(mh);
            msg_len = read_be24(mh + 3);
            msg_type = static_cast<std::uint8_t>(mh[6]);
            msg_stream_id = read_le32(mh + 7);
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else if (fmt == 1) {
            raw_ts = read_be24(mh);
            msg_len = read_be24(mh + 3);
            msg_type = static_cast<std::uint8_t>(mh[6]);
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else if (fmt == 2) {
            raw_ts = read_be24(mh);
            need_ext_ts = (raw_ts == 0xFFFFFFu);
        } else {
            need_ext_ts = state.has_extended_ts;
        }

        const std::size_t ext_len = need_ext_ts ? 4 : 0;
        if (avail < header_pos + msg_header_len + ext_len) {
            break;
        }

        if (msg_len > message_size_limit(msg_type)) {
            return DecodeStatus::kError;
        }

        const bool continuing = !state.payload.empty();
        if (continuing && fmt != 3) {
            return DecodeStatus::kError;
        }

        const std::size_t remaining_msg =
            continuing ? (state.message_length - state.payload.size()) : msg_len;
        const std::size_t chunk_bytes =
            std::min<std::size_t>(in_chunk_size_, remaining_msg);
        const std::size_t total_chunk_len = header_pos + msg_header_len + ext_len + chunk_bytes;
        if (avail < total_chunk_len) {
            break;
        }

        std::uint32_t ext_ts = 0;
        if (need_ext_ts) {
            ext_ts = read_be32(base + header_pos + msg_header_len);
        }

        // Header and chunk payload are completely available; commit state transition.
        if (!continuing) {
            state.initialized = true;
            state.message_length = msg_len;
            state.message_type_id = msg_type;
            state.message_stream_id = msg_stream_id;
            if (fmt == 0) {
                state.has_extended_ts = need_ext_ts;
                state.last_was_fmt0 = true;
                state.timestamp = need_ext_ts ? ext_ts : raw_ts;
                state.timestamp_delta = 0;
            } else if (fmt == 1 || fmt == 2) {
                state.has_extended_ts = need_ext_ts;
                state.last_was_fmt0 = false;
                state.timestamp_delta = need_ext_ts ? ext_ts : raw_ts;
                state.timestamp += state.timestamp_delta;
            } else {
                if (state.has_extended_ts) {
                    if (state.last_was_fmt0) {
                        state.timestamp = ext_ts;
                    } else {
                        state.timestamp_delta = ext_ts;
                        state.timestamp += state.timestamp_delta;
                    }
                } else {
                    state.timestamp += state.timestamp_delta;
                }
            }
            if (state.message_length > 0) {
                state.payload.reserve(state.message_length);
            }
        }

        if (chunk_bytes > 0) {
            const char* payload_ptr = base + header_pos + msg_header_len + ext_len;
            state.payload.append(payload_ptr, chunk_bytes);
        }
        offset_ += total_chunk_len;

        if (state.payload.size() == state.message_length) {
            RtmpMessage msg;
            msg.timestamp = state.timestamp;
            msg.type_id = state.message_type_id;
            msg.stream_id = state.message_stream_id;
            msg.payload = std::move(state.payload);
            state.payload.clear();

            if (msg.type_id == kMsgSetChunkSize) {
                if (msg.payload.size() != 4) {
                    return DecodeStatus::kError;
                }
                const std::uint32_t raw_size = read_be32(msg.payload.data());
                if ((raw_size & 0x80000000u) != 0 || raw_size == 0 || raw_size > kMaxInChunkSize) {
                    return DecodeStatus::kError;
                }
                in_chunk_size_ = raw_size;
            } else if (msg.type_id == kMsgAbort) {
                if (msg.payload.size() != 4) {
                    return DecodeStatus::kError;
                }
                const std::uint32_t target_csid = read_be32(msg.payload.data());
                auto target = streams_.find(target_csid);
                if (target != streams_.end()) {
                    target->second.payload.clear();
                }
            }

            if (on_message && !on_message(std::move(msg))) {
                return DecodeStatus::kError;
            }
        }
    }

    if (offset_ > 0) {
        if (offset_ == buffer_.size()) {
            buffer_.clear();
            offset_ = 0;
        } else if (offset_ >= 4096) {
            buffer_.erase(0, offset_);
            offset_ = 0;
        }
    }
    return DecodeStatus::kOk;
}

void encode_chunk(std::uint32_t csid, const RtmpMessage& message,
                  std::uint32_t chunk_size, std::string& out) {
    const std::uint32_t effective_chunk = chunk_size == 0 ? kDefaultChunkSize : chunk_size;
    const bool ext = message.timestamp >= 0xFFFFFFu;
    const std::uint32_t header_ts = ext ? 0xFFFFFFu : message.timestamp;
    const auto msg_len = static_cast<std::uint32_t>(message.payload.size());

    write_basic_header(out, 0, csid);
    write_be24(out, header_ts);
    write_be24(out, msg_len);
    out.push_back(static_cast<char>(message.type_id));
    write_le32(out, message.stream_id);
    if (ext) {
        write_be32(out, message.timestamp);
    }

    std::size_t pos = 0;
    while (pos < message.payload.size()) {
        if (pos > 0) {
            write_basic_header(out, 3, csid);
            if (ext) {
                write_be32(out, message.timestamp);
            }
        }
        const std::size_t take =
            std::min<std::size_t>(effective_chunk, message.payload.size() - pos);
        out.append(message.payload.data() + pos, take);
        pos += take;
    }
}

}  // namespace streamrelay::rtmp
