#include "protocol/flv/demuxer.hpp"

#include "protocol/flv/muxer.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace streamrelay::flv {
namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool parse_hex_size(std::string_view line, std::size_t& out_size) {
    const std::size_t semi = line.find(';');
    const std::string_view hex = trim_ascii(semi == std::string_view::npos ? line : line.substr(0, semi));
    if (hex.empty() || hex.size() > 16) {
        return false;
    }
    std::size_t value = 0;
    for (unsigned char c : hex) {
        std::size_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::size_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::size_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<std::size_t>(c - 'A' + 10);
        } else {
            return false;
        }
        if (value > (kMaxHttpChunkSizeBytes >> 4)) {
            return false;
        }
        value = (value << 4) | digit;
    }
    if (value > kMaxHttpChunkSizeBytes) {
        return false;
    }
    out_size = value;
    return true;
}

}  // namespace

void HttpFlvClientDemuxer::reset() {
    http_stage_ = HttpStage::kStatusAndHeaders;
    flv_stage_ = FlvStage::kHeader;
    http_status_ = 0;
    header_parsed_ = false;
    chunked_ = false;
    flv_header_parsed_ = false;
    http_buf_.clear();
    chunk_remaining_ = 0;
    flv_buf_.clear();
    flv_extra_skip_ = 0;
    cur_tag_type_ = 0;
    cur_tag_ts_ = 0;
    cur_tag_size_ = 0;
}

FlvDemuxStatus HttpFlvClientDemuxer::feed_flv_bytes(const std::uint8_t* data, std::size_t size,
                                                    const FlvTagCallback& on_tag) {
    if (size > 0) {
        flv_buf_.insert(flv_buf_.end(), data, data + size);
    }

    std::size_t offset = 0;
    while (true) {
        const std::size_t avail = flv_buf_.size() - offset;
        if (flv_stage_ == FlvStage::kHeader) {
            if (avail < 9) {
                break;
            }
            const std::uint8_t* p = flv_buf_.data() + offset;
            if (p[0] != 'F' || p[1] != 'L' || p[2] != 'V' || p[3] != 1) {
                return FlvDemuxStatus::kFormatError;
            }
            const std::uint32_t data_offset =
                (static_cast<std::uint32_t>(p[5]) << 24) |
                (static_cast<std::uint32_t>(p[6]) << 16) |
                (static_cast<std::uint32_t>(p[7]) << 8) |
                static_cast<std::uint32_t>(p[8]);
            if (data_offset < 9 || data_offset > 64) {
                return FlvDemuxStatus::kFormatError;
            }
            flv_extra_skip_ = static_cast<std::size_t>(data_offset - 9) + 4;
            offset += 9;
            flv_stage_ = FlvStage::kHeaderExtraAndPrev0;
            continue;
        }

        if (flv_stage_ == FlvStage::kHeaderExtraAndPrev0) {
            if (avail < flv_extra_skip_) {
                break;
            }
            offset += flv_extra_skip_;
            flv_extra_skip_ = 0;
            flv_header_parsed_ = true;
            flv_stage_ = FlvStage::kTagHeader;
            continue;
        }

        if (flv_stage_ == FlvStage::kTagHeader) {
            if (avail < 11) {
                break;
            }
            const std::uint8_t* p = flv_buf_.data() + offset;
            const std::uint8_t tag_type = p[0] & 0x1F;
            if (tag_type != kFlvTagAudio && tag_type != kFlvTagVideo && tag_type != kFlvTagScript) {
                return FlvDemuxStatus::kFormatError;
            }
            const std::size_t body_size =
                (static_cast<std::size_t>(p[1]) << 16) |
                (static_cast<std::size_t>(p[2]) << 8) |
                static_cast<std::size_t>(p[3]);
            if (body_size > kMaxFlvTagPayloadBytes) {
                return FlvDemuxStatus::kFormatError;
            }
            const std::uint32_t ts_low =
                (static_cast<std::uint32_t>(p[4]) << 16) |
                (static_cast<std::uint32_t>(p[5]) << 8) |
                static_cast<std::uint32_t>(p[6]);
            const std::uint32_t ts_ext = static_cast<std::uint32_t>(p[7]) << 24;

            cur_tag_type_ = tag_type;
            cur_tag_size_ = body_size;
            cur_tag_ts_ = ts_ext | ts_low;
            offset += 11;
            flv_stage_ = FlvStage::kTagBodyAndPrev;
            continue;
        }

        if (flv_stage_ == FlvStage::kTagBodyAndPrev) {
            const std::size_t needed = cur_tag_size_ + 4;
            if (avail < needed) {
                break;
            }
            const std::uint8_t* p = flv_buf_.data() + offset;
            const std::uint32_t prev_tag_size =
                (static_cast<std::uint32_t>(p[cur_tag_size_]) << 24) |
                (static_cast<std::uint32_t>(p[cur_tag_size_ + 1]) << 16) |
                (static_cast<std::uint32_t>(p[cur_tag_size_ + 2]) << 8) |
                static_cast<std::uint32_t>(p[cur_tag_size_ + 3]);
            if (prev_tag_size != static_cast<std::uint32_t>(cur_tag_size_ + 11)) {
                return FlvDemuxStatus::kFormatError;
            }

            FlvTag tag;
            tag.type = cur_tag_type_;
            tag.timestamp = cur_tag_ts_;
            tag.payload.assign(p, p + cur_tag_size_);
            offset += needed;
            flv_stage_ = FlvStage::kTagHeader;
            if (on_tag) {
                on_tag(tag);
            }
            continue;
        }
    }

    if (offset > 0) {
        flv_buf_.erase(flv_buf_.begin(), flv_buf_.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    return FlvDemuxStatus::kOk;
}

FlvDemuxStatus HttpFlvClientDemuxer::feed(std::string_view data, const FlvTagCallback& on_tag) {
    if (http_stage_ == HttpStage::kDone) {
        return FlvDemuxStatus::kEof;
    }
    if (http_stage_ == HttpStage::kFailed) {
        return http_status_ != 0 && http_status_ != 200 ? FlvDemuxStatus::kHttpError
                                                        : FlvDemuxStatus::kFormatError;
    }

    std::size_t pos = 0;
    while (pos < data.size()) {
        if (http_stage_ == HttpStage::kStatusAndHeaders) {
            const std::size_t remain_cap = kMaxFlvDemuxHeaderBytes - http_buf_.size();
            const std::size_t take = std::min(remain_cap, data.size() - pos);
            http_buf_.append(data.data() + pos, take);
            pos += take;

            const std::size_t end_pos = http_buf_.find("\r\n\r\n");
            if (end_pos == std::string::npos) {
                if (http_buf_.size() >= kMaxFlvDemuxHeaderBytes) {
                    http_stage_ = HttpStage::kFailed;
                    return FlvDemuxStatus::kFormatError;
                }
                return FlvDemuxStatus::kOk;
            }

            const std::string_view head(http_buf_.data(), end_pos);
            const std::size_t first_nl = head.find("\r\n");
            const std::string_view status_line =
                first_nl == std::string_view::npos ? head : head.substr(0, first_nl);
            const std::size_t sp1 = status_line.find(' ');
            if (sp1 == std::string_view::npos) {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            const std::string_view version = status_line.substr(0, sp1);
            if (version != "HTTP/1.1" && version != "HTTP/1.0") {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            const std::size_t sp2 = status_line.find(' ', sp1 + 1);
            const std::string_view code_str = sp2 == std::string_view::npos
                                                  ? status_line.substr(sp1 + 1)
                                                  : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
            int status_code = 0;
            const auto parsed = std::from_chars(code_str.data(), code_str.data() + code_str.size(),
                                                status_code);
            if (parsed.ec != std::errc{} || parsed.ptr != code_str.data() + code_str.size() ||
                status_code < 100 || status_code > 599) {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            http_status_ = status_code;
            header_parsed_ = true;

            if (first_nl != std::string_view::npos) {
                std::size_t hpos = first_nl + 2;
                while (hpos < head.size()) {
                    const std::size_t nl = head.find("\r\n", hpos);
                    const std::string_view line =
                        nl == std::string_view::npos ? head.substr(hpos) : head.substr(hpos, nl - hpos);
                    hpos = nl == std::string_view::npos ? head.size() : nl + 2;
                    const std::size_t colon = line.find(':');
                    if (colon == std::string_view::npos || colon == 0) {
                        http_stage_ = HttpStage::kFailed;
                        return FlvDemuxStatus::kFormatError;
                    }
                    const std::string name = to_lower_ascii(trim_ascii(line.substr(0, colon)));
                    if (name == "transfer-encoding") {
                        const std::string val = to_lower_ascii(trim_ascii(line.substr(colon + 1)));
                        if (val.find("chunked") != std::string::npos) {
                            chunked_ = true;
                        }
                    }
                }
            }

            if (http_status_ != 200) {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kHttpError;
            }

            // Preserve any body bytes already appended to http_buf_ after "\r\n\r\n".
            std::string leftover = http_buf_.substr(end_pos + 4);
            http_buf_.clear();
            http_stage_ = chunked_ ? HttpStage::kChunkSize : HttpStage::kRawBody;
            if (!leftover.empty()) {
                const auto st = feed(leftover, on_tag);
                if (st != FlvDemuxStatus::kOk) {
                    return st;
                }
            }
            continue;
        }

        if (http_stage_ == HttpStage::kRawBody) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data() + pos);
            const std::size_t len = data.size() - pos;
            pos = data.size();
            const auto st = feed_flv_bytes(bytes, len, on_tag);
            if (st != FlvDemuxStatus::kOk) {
                http_stage_ = HttpStage::kFailed;
                return st;
            }
            continue;
        }

        if (http_stage_ == HttpStage::kChunkSize) {
            http_buf_.push_back(data[pos++]);
            if (http_buf_.size() > 128) {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            if (http_buf_.size() >= 2 && http_buf_[http_buf_.size() - 2] == '\r' &&
                http_buf_[http_buf_.size() - 1] == '\n') {
                const std::string_view line(http_buf_.data(), http_buf_.size() - 2);
                std::size_t chunk_sz = 0;
                if (!parse_hex_size(line, chunk_sz)) {
                    http_stage_ = HttpStage::kFailed;
                    return FlvDemuxStatus::kFormatError;
                }
                http_buf_.clear();
                if (chunk_sz == 0) {
                    http_stage_ = HttpStage::kChunkTrailer;
                } else {
                    chunk_remaining_ = chunk_sz;
                    http_stage_ = HttpStage::kChunkData;
                }
            }
            continue;
        }

        if (http_stage_ == HttpStage::kChunkData) {
            const std::size_t take = std::min(chunk_remaining_, data.size() - pos);
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data() + pos);
            pos += take;
            chunk_remaining_ -= take;
            const auto st = feed_flv_bytes(bytes, take, on_tag);
            if (st != FlvDemuxStatus::kOk) {
                http_stage_ = HttpStage::kFailed;
                return st;
            }
            if (chunk_remaining_ == 0) {
                http_stage_ = HttpStage::kChunkDataCr;
            }
            continue;
        }

        if (http_stage_ == HttpStage::kChunkDataCr) {
            if (data[pos++] != '\r') {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            http_stage_ = HttpStage::kChunkDataLf;
            continue;
        }

        if (http_stage_ == HttpStage::kChunkDataLf) {
            if (data[pos++] != '\n') {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            http_stage_ = HttpStage::kChunkSize;
            continue;
        }

        if (http_stage_ == HttpStage::kChunkTrailer) {
            http_buf_.push_back(data[pos++]);
            if (http_buf_.size() > kMaxFlvDemuxHeaderBytes) {
                http_stage_ = HttpStage::kFailed;
                return FlvDemuxStatus::kFormatError;
            }
            if (http_buf_ == "\r\n" ||
                (http_buf_.size() >= 4 &&
                 http_buf_.compare(http_buf_.size() - 4, 4, "\r\n\r\n") == 0)) {
                http_buf_.clear();
                http_stage_ = HttpStage::kDone;
                return FlvDemuxStatus::kEof;
            }
            continue;
        }
    }

    return FlvDemuxStatus::kOk;
}

}  // namespace streamrelay::flv
