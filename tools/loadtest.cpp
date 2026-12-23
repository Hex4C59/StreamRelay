// StreamRelay M3.2 C++17 Linux epoll load generator (synthetic RTMP publisher + HTTP-FLV readers).
// Standalone tool in tools/: zero dependency on server runtime or external media libraries.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Config {
    std::string rtmp_host = "127.0.0.1";
    uint16_t rtmp_port = 1935;
    std::string http_host = "127.0.0.1";
    uint16_t http_port = 8080;
    std::string app = "live";
    std::string stream_prefix = "bench_";
    int streams = 1;
    int viewers = 1000;
    int bitrate_kbps = 1000;
    int fps = 30;
    int gop_sec = 2;
    double connect_rate = 250.0;
    int duration_sec = 20;
    double slow_ratio = 0.0;
    int slow_rate_kbps = 64;
    int reader_threads = 4;
    bool dry_run = false;
    std::string json_out;
};

struct UniqueFd {
    int fd = -1;
    UniqueFd() = default;
    explicit UniqueFd(int f) : fd(f) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    void reset(int new_fd = -1) {
        if (fd >= 0) {
            ::close(fd);
        }
        fd = new_fd;
    }
};

bool parse_int(const char* s, int min_v, int max_v, int& out) {
    if (!s || *s == '\0') return false;
    char* end = nullptr;
    errno = 0;
    long v = std::strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    if (v < min_v || v > max_v) return false;
    out = static_cast<int>(v);
    return true;
}

bool parse_double(const char* s, double min_v, double max_v, double& out) {
    if (!s || *s == '\0') return false;
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !std::isfinite(v)) return false;
    if (v < min_v || v > max_v) return false;
    out = v;
    return true;
}

bool parse_args(int argc, char** argv, Config& cfg, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const char*& val) -> bool {
            if (i + 1 >= argc) {
                err = "missing value for " + arg;
                return false;
            }
            val = argv[++i];
            return true;
        };
        const char* val = nullptr;
        int iv = 0;
        double dv = 0.0;
        if (arg == "--dry-run") {
            cfg.dry_run = true;
        } else if (arg == "--rtmp-host") {
            if (!need_val(val) || *val == '\0') { err = "invalid --rtmp-host"; return false; }
            cfg.rtmp_host = val;
        } else if (arg == "--rtmp-port") {
            if (!need_val(val) || !parse_int(val, 1, 65535, iv)) { err = "invalid --rtmp-port"; return false; }
            cfg.rtmp_port = static_cast<uint16_t>(iv);
        } else if (arg == "--http-host") {
            if (!need_val(val) || *val == '\0') { err = "invalid --http-host"; return false; }
            cfg.http_host = val;
        } else if (arg == "--http-port") {
            if (!need_val(val) || !parse_int(val, 1, 65535, iv)) { err = "invalid --http-port"; return false; }
            cfg.http_port = static_cast<uint16_t>(iv);
        } else if (arg == "--app") {
            if (!need_val(val) || *val == '\0') { err = "invalid --app"; return false; }
            cfg.app = val;
        } else if (arg == "--stream-prefix") {
            if (!need_val(val) || *val == '\0') { err = "invalid --stream-prefix"; return false; }
            cfg.stream_prefix = val;
        } else if (arg == "--streams") {
            if (!need_val(val) || !parse_int(val, 1, 256, iv)) { err = "invalid --streams (1..256)"; return false; }
            cfg.streams = iv;
        } else if (arg == "--viewers") {
            if (!need_val(val) || !parse_int(val, 1, 50000, iv)) { err = "invalid --viewers (1..50000)"; return false; }
            cfg.viewers = iv;
        } else if (arg == "--bitrate-kbps") {
            if (!need_val(val) || !parse_int(val, 64, 50000, iv)) { err = "invalid --bitrate-kbps (64..50000)"; return false; }
            cfg.bitrate_kbps = iv;
        } else if (arg == "--fps") {
            if (!need_val(val) || !parse_int(val, 1, 120, iv)) { err = "invalid --fps (1..120)"; return false; }
            cfg.fps = iv;
        } else if (arg == "--gop-sec") {
            if (!need_val(val) || !parse_int(val, 1, 30, iv)) { err = "invalid --gop-sec (1..30)"; return false; }
            cfg.gop_sec = iv;
        } else if (arg == "--connect-rate") {
            if (!need_val(val) || !parse_double(val, 1.0, 50000.0, dv)) { err = "invalid --connect-rate (1..50000)"; return false; }
            cfg.connect_rate = dv;
        } else if (arg == "--duration-sec") {
            if (!need_val(val) || !parse_int(val, 1, 3600, iv)) { err = "invalid --duration-sec (1..3600)"; return false; }
            cfg.duration_sec = iv;
        } else if (arg == "--slow-ratio") {
            if (!need_val(val) || !parse_double(val, 0.0, 1.0, dv)) { err = "invalid --slow-ratio (0.0..1.0)"; return false; }
            cfg.slow_ratio = dv;
        } else if (arg == "--slow-rate-kbps") {
            if (!need_val(val) || !parse_int(val, 1, 100000, iv)) { err = "invalid --slow-rate-kbps (1..100000)"; return false; }
            cfg.slow_rate_kbps = iv;
        } else if (arg == "--reader-threads") {
            if (!need_val(val) || !parse_int(val, 1, 32, iv)) { err = "invalid --reader-threads (1..32)"; return false; }
            cfg.reader_threads = iv;
        } else if (arg == "--json-out") {
            if (!need_val(val) || *val == '\0') { err = "invalid --json-out"; return false; }
            cfg.json_out = val;
        } else {
            err = "unknown option: " + arg;
            return false;
        }
    }
    return true;
}

bool resolve_ipv4(const std::string& host, uint16_t port, sockaddr_in& out) {
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) {
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    out.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
    ::freeaddrinfo(res);
    return true;
}

// ---------- Synthetic RTMP Publisher ----------

void append_be16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_be24(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_be32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_le32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void append_amf0_str(std::vector<uint8_t>& buf, const std::string& s) {
    buf.push_back(0x02);
    append_be16(buf, static_cast<uint16_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

void append_amf0_num(std::vector<uint8_t>& buf, double d) {
    buf.push_back(0x00);
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    for (int i = 7; i >= 0; --i) {
        buf.push_back(static_cast<uint8_t>((bits >> (i * 8)) & 0xFF));
    }
}

void append_amf0_null(std::vector<uint8_t>& buf) {
    buf.push_back(0x05);
}

void append_amf0_obj(std::vector<uint8_t>& buf,
                     const std::vector<std::pair<std::string, std::string>>& kvs) {
    buf.push_back(0x03);
    for (const auto& kv : kvs) {
        append_be16(buf, static_cast<uint16_t>(kv.first.size()));
        buf.insert(buf.end(), kv.first.begin(), kv.first.end());
        append_amf0_str(buf, kv.second);
    }
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x09);
}

std::vector<uint8_t> build_rtmp_chunks(uint8_t csid, uint8_t msg_type, uint32_t stream_id,
                                       const std::vector<uint8_t>& payload, uint32_t ts,
                                       size_t chunk_size) {
    std::vector<uint8_t> out;
    out.reserve(payload.size() + 32);
    uint32_t hdr_ts = ts < 0xFFFFFFu ? ts : 0xFFFFFFu;
    out.push_back(csid & 0x3F);
    append_be24(out, hdr_ts);
    append_be24(out, static_cast<uint32_t>(payload.size()));
    out.push_back(msg_type);
    append_le32(out, stream_id);
    if (ts >= 0xFFFFFFu) {
        append_be32(out, ts);
    }
    for (size_t off = 0; off < payload.size(); off += chunk_size) {
        if (off > 0) {
            out.push_back(static_cast<uint8_t>(0xC0 | (csid & 0x3F)));
            if (ts >= 0xFFFFFFu) {
                append_be32(out, ts);
            }
        }
        size_t n = std::min(chunk_size, payload.size() - off);
        out.insert(out.end(), payload.begin() + static_cast<std::ptrdiff_t>(off),
                   payload.begin() + static_cast<std::ptrdiff_t>(off + n));
    }
    return out;
}

bool send_all(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_exact(int fd, uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::recv(fd, data + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool recv_until_contains(int fd, const std::string& needle) {
    std::string acc;
    uint8_t tmp[4096];
    auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline) {
        ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        acc.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(n));
        if (acc.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<uint8_t> make_avc_seq_header() {
    const uint8_t sps[] = {0x67, 0x64, 0x00, 0x1f};
    const uint8_t pps[] = {0x68, 0xeb, 0xe3};
    std::vector<uint8_t> out = {
        0x17, 0x00, 0x00, 0x00, 0x00, 0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1
    };
    append_be16(out, static_cast<uint16_t>(sizeof(sps)));
    out.insert(out.end(), std::begin(sps), std::end(sps));
    out.push_back(0x01);
    append_be16(out, static_cast<uint16_t>(sizeof(pps)));
    out.insert(out.end(), std::begin(pps), std::end(pps));
    return out;
}

std::vector<uint8_t> make_aac_seq_header() {
    return {0xaf, 0x00, 0x11, 0x90};
}

std::vector<uint8_t> make_aac_frame(size_t raw_size) {
    std::vector<uint8_t> out(2 + raw_size, 0x21);
    out[0] = 0xaf;
    out[1] = 0x01;
    return out;
}

std::vector<uint8_t> make_avc_frame(bool is_idr, size_t payload_size) {
    size_t nalu_size = std::max<size_t>(payload_size, 32);
    std::vector<uint8_t> out;
    out.reserve(9 + nalu_size);
    out.push_back(is_idr ? 0x17 : 0x27);
    out.push_back(0x01);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    append_be32(out, static_cast<uint32_t>(nalu_size));
    out.push_back(is_idr ? 0x65 : 0x41);
    out.resize(9 + nalu_size, is_idr ? 0x42 : 0x55);
    return out;
}

void run_publisher(const Config& cfg, const sockaddr_in& rtmp_addr, int stream_idx,
                   std::atomic<int>& ready_count, std::atomic<int>& failed_count,
                   std::mutex& ready_mu, std::condition_variable& ready_cv,
                   std::atomic<bool>& stop_flag) {
    auto signal_fail = [&]() {
        failed_count.fetch_add(1);
        ready_cv.notify_all();
    };

    UniqueFd sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (sock.fd < 0) { signal_fail(); return; }
    int one = 1;
    ::setsockopt(sock.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    timeval tv{5, 0};
    ::setsockopt(sock.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(sock.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (::connect(sock.fd, reinterpret_cast<const sockaddr*>(&rtmp_addr), sizeof(rtmp_addr)) != 0) {
        signal_fail();
        return;
    }

    // RTMP handshake C0+C1
    std::vector<uint8_t> c0c1(1 + 1536);
    c0c1[0] = 0x03;
    for (size_t i = 0; i < 1536; ++i) c0c1[1 + i] = static_cast<uint8_t>(i % 251);
    if (!send_all(sock.fd, c0c1.data(), c0c1.size())) { signal_fail(); return; }

    std::vector<uint8_t> s0s1s2(1 + 1536 + 1536);
    if (!recv_exact(sock.fd, s0s1s2.data(), s0s1s2.size()) || s0s1s2[0] != 0x03) {
        signal_fail();
        return;
    }
    if (!send_all(sock.fd, s0s1s2.data() + 1, 1536)) { signal_fail(); return; }

    // SetChunkSize = 4096
    constexpr size_t kChunkSize = 4096;
    std::vector<uint8_t> set_cs;
    append_be32(set_cs, static_cast<uint32_t>(kChunkSize));
    auto cs_pkt = build_rtmp_chunks(2, 1, 0, set_cs, 0, 128);
    if (!send_all(sock.fd, cs_pkt.data(), cs_pkt.size())) { signal_fail(); return; }

    // connect
    std::vector<uint8_t> connect_body;
    append_amf0_str(connect_body, "connect");
    append_amf0_num(connect_body, 1.0);
    std::string tc_url = "rtmp://" + cfg.rtmp_host + ":" + std::to_string(cfg.rtmp_port) + "/" + cfg.app;
    append_amf0_obj(connect_body, {{"app", cfg.app}, {"tcUrl", tc_url}});
    auto c_pkt = build_rtmp_chunks(3, 20, 0, connect_body, 0, kChunkSize);
    if (!send_all(sock.fd, c_pkt.data(), c_pkt.size()) ||
        !recv_until_contains(sock.fd, "NetConnection.Connect.Success")) {
        signal_fail();
        return;
    }

    // createStream
    std::vector<uint8_t> create_body;
    append_amf0_str(create_body, "createStream");
    append_amf0_num(create_body, 2.0);
    append_amf0_null(create_body);
    auto cs_cmd = build_rtmp_chunks(3, 20, 0, create_body, 0, kChunkSize);
    if (!send_all(sock.fd, cs_cmd.data(), cs_cmd.size()) ||
        !recv_until_contains(sock.fd, "_result")) {
        signal_fail();
        return;
    }

    // publish
    std::string stream_name = cfg.stream_prefix + std::to_string(stream_idx);
    std::vector<uint8_t> pub_body;
    append_amf0_str(pub_body, "publish");
    append_amf0_num(pub_body, 3.0);
    append_amf0_null(pub_body);
    append_amf0_str(pub_body, stream_name);
    append_amf0_str(pub_body, "live");
    auto p_pkt = build_rtmp_chunks(8, 20, 1, pub_body, 0, kChunkSize);
    if (!send_all(sock.fd, p_pkt.data(), p_pkt.size()) ||
        !recv_until_contains(sock.fd, "NetStream.Publish.Start")) {
        signal_fail();
        return;
    }

    // Sequence headers + initial IDR so GOP cache is immediately hot
    const size_t bytes_per_sec = static_cast<size_t>(cfg.bitrate_kbps) * 1000 / 8;
    const size_t frame_bytes = std::max<size_t>(128, bytes_per_sec / static_cast<size_t>(cfg.fps));
    const size_t audio_raw = 64;
    const size_t video_payload = frame_bytes > (audio_raw + 32) ? (frame_bytes - audio_raw - 20) : 64;

    auto avc_seq = build_rtmp_chunks(6, 9, 1, make_avc_seq_header(), 0, kChunkSize);
    auto aac_seq = build_rtmp_chunks(4, 8, 1, make_aac_seq_header(), 0, kChunkSize);
    auto idr_payload = make_avc_frame(true, video_payload);
    auto p_payload = make_avc_frame(false, video_payload);
    auto aac_payload = make_aac_frame(audio_raw);

    auto first_idr = build_rtmp_chunks(6, 9, 1, idr_payload, 0, kChunkSize);
    if (!send_all(sock.fd, avc_seq.data(), avc_seq.size()) ||
        !send_all(sock.fd, aac_seq.data(), aac_seq.size()) ||
        !send_all(sock.fd, first_idr.data(), first_idr.size())) {
        signal_fail();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready_count.fetch_add(1);
    }
    ready_cv.notify_all();

    const int gop_frames = std::max(1, cfg.fps * cfg.gop_sec);
    const auto frame_interval = std::chrono::microseconds(1000000 / cfg.fps);
    auto next_tick = Clock::now() + frame_interval;
    uint64_t frame_idx = 1;
    uint8_t drain_buf[1024];

    while (!stop_flag.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_until(next_tick);
        next_tick += frame_interval;
        if (stop_flag.load(std::memory_order_relaxed)) break;

        uint32_t ts = static_cast<uint32_t>((frame_idx * 1000u) / static_cast<uint64_t>(cfg.fps));
        bool is_idr = (frame_idx % static_cast<uint64_t>(gop_frames)) == 0;
        auto v_pkt = build_rtmp_chunks(6, 9, 1, is_idr ? idr_payload : p_payload, ts, kChunkSize);
        auto a_pkt = build_rtmp_chunks(4, 8, 1, aac_payload, ts, kChunkSize);
        if (!send_all(sock.fd, v_pkt.data(), v_pkt.size()) ||
            !send_all(sock.fd, a_pkt.data(), a_pkt.size())) {
            break;
        }
        // Drain any RTMP server control messages without blocking.
        while (::recv(sock.fd, drain_buf, sizeof(drain_buf), MSG_DONTWAIT) > 0) {}
        ++frame_idx;
    }
}

// ---------- Multi-threaded epoll HTTP-FLV Reader ----------

enum class ViewerState {
    kPending,
    kConnecting,
    kSendingReq,
    kReadingHeaders,
    kReadingBody,
    kClosed,
};

enum class ChunkState {
    kSizeLine,
    kData,
    kDataCr,
    kDataLf,
    kDone,
};

enum class FlvState {
    kHeader,
    kTagHeader,
    kTagBody,
    kPrevSize,
};

struct DisconnectCounters {
    uint64_t connect_error = 0;
    uint64_t http_non_200 = 0;
    uint64_t protocol_error = 0;
    uint64_t eof_early = 0;
    uint64_t read_error = 0;
    uint64_t slow_evicted = 0;

    void add(const DisconnectCounters& o) {
        connect_error += o.connect_error;
        http_non_200 += o.http_non_200;
        protocol_error += o.protocol_error;
        eof_early += o.eof_early;
        read_error += o.read_error;
        slow_evicted += o.slow_evicted;
    }
};

struct ViewerConn {
    int id = 0;
    int stream_idx = 0;
    bool is_slow = false;
    int fd = -1;
    uint32_t epoll_events = 0;
    ViewerState state = ViewerState::kPending;

    Clock::time_point scheduled_start;
    Clock::time_point connect_start;
    bool active_counted = false;
    bool got_ttfb = false;
    bool got_ttff = false;
    double ttfb_ms = 0.0;
    double ttff_ms = 0.0;

    // Request buffer
    std::string req_buf;
    size_t req_sent = 0;

    // HTTP header accumulation
    std::string hdr_buf;
    bool chunked = true;

    // Chunked decoder state
    ChunkState chunk_state = ChunkState::kSizeLine;
    std::string chunk_line;
    size_t chunk_remaining = 0;

    // FLV streaming parser state (zero payload copy)
    FlvState flv_state = FlvState::kHeader;
    uint8_t flv_hdr_buf[13]{};
    size_t flv_hdr_pos = 0;
    uint8_t tag_type = 0;
    size_t tag_data_size = 0;
    size_t tag_body_pos = 0;
    uint8_t video_b0 = 0;
    uint8_t video_b1 = 0;
    size_t prev_size_pos = 0;

    // Slow-reader token bucket
    double tokens = 0.0;
    Clock::time_point last_refill;
    bool read_paused = false;

    ~ViewerConn() {
        if (fd >= 0) ::close(fd);
    }
};

struct WorkerStats {
    uint64_t steady_bytes_normal = 0;
    uint64_t steady_bytes_slow = 0;
    uint64_t total_bytes = 0;
    uint64_t connected = 0;
    uint64_t completed_cleanly = 0;
    uint64_t normal_early_disconnects = 0;
    uint64_t slow_early_disconnects = 0;
    DisconnectCounters reasons;
    std::vector<double> ttfb_all;
    std::vector<double> ttff_all;
    std::vector<double> ttff_normal;
};

bool feed_flv_bytes(ViewerConn& c, const uint8_t* data, size_t len, Clock::time_point now) {
    size_t i = 0;
    while (i < len) {
        switch (c.flv_state) {
            case FlvState::kHeader: {
                size_t take = std::min(13 - c.flv_hdr_pos, len - i);
                std::memcpy(c.flv_hdr_buf + c.flv_hdr_pos, data + i, take);
                c.flv_hdr_pos += take;
                i += take;
                if (c.flv_hdr_pos == 13) {
                    if (c.flv_hdr_buf[0] != 'F' || c.flv_hdr_buf[1] != 'L' || c.flv_hdr_buf[2] != 'V') {
                        return false;
                    }
                    c.flv_hdr_pos = 0;
                    c.flv_state = FlvState::kTagHeader;
                }
                break;
            }
            case FlvState::kTagHeader: {
                size_t take = std::min(11 - c.flv_hdr_pos, len - i);
                std::memcpy(c.flv_hdr_buf + c.flv_hdr_pos, data + i, take);
                c.flv_hdr_pos += take;
                i += take;
                if (c.flv_hdr_pos == 11) {
                    c.tag_type = c.flv_hdr_buf[0] & 0x1F;
                    c.tag_data_size = (static_cast<size_t>(c.flv_hdr_buf[1]) << 16) |
                                      (static_cast<size_t>(c.flv_hdr_buf[2]) << 8) |
                                      static_cast<size_t>(c.flv_hdr_buf[3]);
                    c.flv_hdr_pos = 0;
                    c.tag_body_pos = 0;
                    c.video_b0 = 0;
                    c.video_b1 = 0;
                    c.flv_state = (c.tag_data_size == 0) ? FlvState::kPrevSize : FlvState::kTagBody;
                }
                break;
            }
            case FlvState::kTagBody: {
                size_t rem = c.tag_data_size - c.tag_body_pos;
                size_t take = std::min(rem, len - i);
                if (c.tag_type == 9 && !c.got_ttff) {
                    if (c.tag_body_pos == 0 && take >= 1) c.video_b0 = data[i];
                    if (c.tag_body_pos <= 1 && c.tag_body_pos + take >= 2) {
                        c.video_b1 = data[i + (1 - c.tag_body_pos)];
                        uint8_t frame_type = static_cast<uint8_t>(c.video_b0 >> 4);
                        uint8_t codec_id = static_cast<uint8_t>(c.video_b0 & 0x0F);
                        if (frame_type == 1 && codec_id == 7 && c.video_b1 == 1) {
                            c.got_ttff = true;
                            c.ttff_ms = std::chrono::duration<double, std::milli>(now - c.connect_start).count();
                        }
                    }
                }
                c.tag_body_pos += take;
                i += take;
                if (c.tag_body_pos == c.tag_data_size) {
                    c.prev_size_pos = 0;
                    c.flv_state = FlvState::kPrevSize;
                }
                break;
            }
            case FlvState::kPrevSize: {
                size_t take = std::min(4 - c.prev_size_pos, len - i);
                c.prev_size_pos += take;
                i += take;
                if (c.prev_size_pos == 4) {
                    c.prev_size_pos = 0;
                    c.flv_hdr_pos = 0;
                    c.flv_state = FlvState::kTagHeader;
                }
                break;
            }
        }
    }
    return true;
}

// Returns: 1 = ok, 0 = clean chunk EOF, -1 = protocol error.
int feed_chunked_bytes(ViewerConn& c, const uint8_t* data, size_t len, Clock::time_point now) {
    if (!c.chunked) {
        return feed_flv_bytes(c, data, len, now) ? 1 : -1;
    }
    size_t i = 0;
    while (i < len) {
        switch (c.chunk_state) {
            case ChunkState::kSizeLine: {
                char ch = static_cast<char>(data[i++]);
                c.chunk_line.push_back(ch);
                if (c.chunk_line.size() > 64) return -1;
                if (c.chunk_line.size() >= 2 &&
                    c.chunk_line[c.chunk_line.size() - 2] == '\r' &&
                    c.chunk_line[c.chunk_line.size() - 1] == '\n') {
                    std::string line = c.chunk_line.substr(0, c.chunk_line.size() - 2);
                    c.chunk_line.clear();
                    auto semi = line.find(';');
                    if (semi != std::string::npos) line.resize(semi);
                    if (line.empty()) return -1;
                    char* end = nullptr;
                    unsigned long sz = std::strtoul(line.c_str(), &end, 16);
                    if (end == line.c_str() || *end != '\0') return -1;
                    if (sz == 0) {
                        c.chunk_state = ChunkState::kDone;
                        return 0;
                    }
                    c.chunk_remaining = static_cast<size_t>(sz);
                    c.chunk_state = ChunkState::kData;
                }
                break;
            }
            case ChunkState::kData: {
                size_t take = std::min(c.chunk_remaining, len - i);
                if (!feed_flv_bytes(c, data + i, take, now)) return -1;
                i += take;
                c.chunk_remaining -= take;
                if (c.chunk_remaining == 0) c.chunk_state = ChunkState::kDataCr;
                break;
            }
            case ChunkState::kDataCr: {
                if (data[i++] != '\r') return -1;
                c.chunk_state = ChunkState::kDataLf;
                break;
            }
            case ChunkState::kDataLf: {
                if (data[i++] != '\n') return -1;
                c.chunk_state = ChunkState::kSizeLine;
                break;
            }
            case ChunkState::kDone:
                return 0;
        }
    }
    return 1;
}

void run_reader_worker(const Config& cfg, const sockaddr_in& http_addr,
                       std::vector<std::unique_ptr<ViewerConn>> conns,
                       Clock::time_point steady_start, Clock::time_point end_time,
                       std::atomic<int>& active_viewers, WorkerStats& stats) {
    UniqueFd ep(::epoll_create1(EPOLL_CLOEXEC));
    if (ep.fd < 0) return;

    const double slow_bytes_per_sec = static_cast<double>(cfg.slow_rate_kbps) * 1000.0 / 8.0;
    const double slow_burst = std::max(1024.0, slow_bytes_per_sec * 0.25);

    auto mod_epoll = [&](ViewerConn* c, uint32_t events) {
        if (c->fd < 0 || c->epoll_events == events) return;
        epoll_event ev{};
        ev.events = events;
        ev.data.ptr = c;
        if (::epoll_ctl(ep.fd, EPOLL_CTL_MOD, c->fd, &ev) == 0) {
            c->epoll_events = events;
        }
    };

    auto close_conn = [&](ViewerConn* c, bool is_clean, std::string_view reason) {
        if (c->state == ViewerState::kClosed) return;
        if (c->fd >= 0) {
            ::epoll_ctl(ep.fd, EPOLL_CTL_DEL, c->fd, nullptr);
            ::close(c->fd);
            c->fd = -1;
        }
        c->state = ViewerState::kClosed;
        if (c->active_counted) {
            active_viewers.fetch_sub(1, std::memory_order_relaxed);
            c->active_counted = false;
        }
        if (is_clean) {
            ++stats.completed_cleanly;
        } else {
            if (c->is_slow) {
                ++stats.slow_early_disconnects;
            } else {
                ++stats.normal_early_disconnects;
            }
            if (reason == "connect_error") ++stats.reasons.connect_error;
            else if (reason == "http_non_200") ++stats.reasons.http_non_200;
            else if (reason == "protocol_error") ++stats.reasons.protocol_error;
            else if (reason == "slow_evicted") ++stats.reasons.slow_evicted;
            else if (reason == "eof_early") ++stats.reasons.eof_early;
            else ++stats.reasons.read_error;
        }
    };

    auto start_conn = [&](ViewerConn* c, Clock::time_point now) {
        int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            close_conn(c, false, "connect_error");
            return;
        }
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (c->is_slow) {
            int rcvbuf = 16384;
            ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            c->tokens = slow_burst;
            c->last_refill = now;
        }
        c->fd = fd;
        c->connect_start = now;
        c->req_buf = "GET /" + cfg.app + "/" + cfg.stream_prefix + std::to_string(c->stream_idx) +
                     ".flv HTTP/1.1\r\nHost: " + cfg.http_host + ":" + std::to_string(cfg.http_port) +
                     "\r\nConnection: close\r\n\r\n";

        int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&http_addr), sizeof(http_addr));
        if (rc == 0) {
            c->state = ViewerState::kSendingReq;
        } else if (errno == EINPROGRESS) {
            c->state = ViewerState::kConnecting;
        } else {
            close_conn(c, false, "connect_error");
            return;
        }
        epoll_event ev{};
        ev.events = EPOLLOUT | EPOLLERR | EPOLLHUP;
        ev.data.ptr = c;
        if (::epoll_ctl(ep.fd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            close_conn(c, false, "connect_error");
            return;
        }
        c->epoll_events = ev.events;
    };

    size_t next_pending = 0;
    std::vector<epoll_event> events(256);
    uint8_t read_buf[65536];

    while (true) {
        auto now = Clock::now();
        if (now >= end_time) break;

        // Launch due connections
        while (next_pending < conns.size() && conns[next_pending]->scheduled_start <= now) {
            start_conn(conns[next_pending].get(), now);
            ++next_pending;
        }

        // Refill slow-reader token buckets and re-arm EPOLLIN if paused
        if (cfg.slow_ratio > 0.0) {
            for (size_t i = 0; i < next_pending; ++i) {
                ViewerConn* c = conns[i].get();
                if (!c->is_slow || c->state != ViewerState::kReadingBody) continue;
                double dt = std::chrono::duration<double>(now - c->last_refill).count();
                if (dt > 0.0) {
                    c->tokens = std::min(slow_burst, c->tokens + dt * slow_bytes_per_sec);
                    c->last_refill = now;
                }
                if (c->read_paused && c->tokens >= 256.0) {
                    c->read_paused = false;
                    mod_epoll(c, EPOLLIN | EPOLLERR | EPOLLHUP);
                }
            }
        }

        int timeout_ms = 20;
        if (next_pending < conns.size()) {
            auto until_next = std::chrono::duration_cast<std::chrono::milliseconds>(
                conns[next_pending]->scheduled_start - now).count();
            if (until_next >= 0 && until_next < timeout_ms) {
                timeout_ms = static_cast<int>(until_next);
            }
        }
        auto until_end = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - now).count();
        if (until_end >= 0 && until_end < timeout_ms) {
            timeout_ms = static_cast<int>(until_end);
        }

        int n = ::epoll_wait(ep.fd, events.data(), static_cast<int>(events.size()), timeout_ms);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        now = Clock::now();

        for (int i = 0; i < n; ++i) {
            auto* c = static_cast<ViewerConn*>(events[i].data.ptr);
            uint32_t ev = events[i].events;
            if (c->state == ViewerState::kClosed) continue;

            if (c->state == ViewerState::kConnecting) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 || so_err != 0) {
                    close_conn(c, false, "connect_error");
                    continue;
                }
                c->state = ViewerState::kSendingReq;
            }

            if (c->state == ViewerState::kSendingReq && (ev & EPOLLOUT)) {
                while (c->req_sent < c->req_buf.size()) {
                    ssize_t w = ::send(c->fd, c->req_buf.data() + c->req_sent,
                                       c->req_buf.size() - c->req_sent, MSG_NOSIGNAL);
                    if (w > 0) {
                        c->req_sent += static_cast<size_t>(w);
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        close_conn(c, false, "connect_error");
                        break;
                    }
                }
                if (c->state == ViewerState::kSendingReq && c->req_sent == c->req_buf.size()) {
                    c->state = ViewerState::kReadingHeaders;
                    mod_epoll(c, EPOLLIN | EPOLLERR | EPOLLHUP);
                }
                continue;
            }

            if ((c->state == ViewerState::kReadingHeaders || c->state == ViewerState::kReadingBody) &&
                (ev & (EPOLLIN | EPOLLERR | EPOLLHUP))) {
                bool in_steady = (now >= steady_start && now < end_time);
                for (int reads = 0; reads < 8; ++reads) {
                    size_t max_read = sizeof(read_buf);
                    if (c->is_slow && c->state == ViewerState::kReadingBody) {
                        if (c->tokens < 256.0) {
                            c->read_paused = true;
                            mod_epoll(c, EPOLLERR | EPOLLHUP);
                            break;
                        }
                        max_read = std::min(max_read, static_cast<size_t>(c->tokens));
                    }
                    ssize_t r = ::recv(c->fd, read_buf, max_read, 0);
                    if (r > 0) {
                        size_t got = static_cast<size_t>(r);
                        stats.total_bytes += got;
                        if (in_steady) {
                            if (c->is_slow) stats.steady_bytes_slow += got;
                            else stats.steady_bytes_normal += got;
                        }
                        if (c->is_slow && c->state == ViewerState::kReadingBody) {
                            c->tokens = std::max(0.0, c->tokens - static_cast<double>(got));
                        }

                        const uint8_t* ptr = read_buf;
                        size_t rem = got;
                        if (c->state == ViewerState::kReadingHeaders) {
                            c->hdr_buf.append(reinterpret_cast<const char*>(ptr), rem);
                            auto pos = c->hdr_buf.find("\r\n\r\n");
                            if (pos == std::string::npos) {
                                if (c->hdr_buf.size() > 8192) {
                                    close_conn(c, false, "protocol_error");
                                    break;
                                }
                                continue;
                            }
                            std::string headers = c->hdr_buf.substr(0, pos);
                            if (headers.find(" 200 ") == std::string::npos) {
                                close_conn(c, false, "http_non_200");
                                break;
                            }
                            c->chunked = (headers.find("chunked") != std::string::npos ||
                                          headers.find("Chunked") != std::string::npos);
                            c->got_ttfb = true;
                            c->ttfb_ms = std::chrono::duration<double, std::milli>(now - c->connect_start).count();
                            ++stats.connected;
                            c->active_counted = true;
                            active_viewers.fetch_add(1, std::memory_order_relaxed);
                            c->state = ViewerState::kReadingBody;

                            std::string body_left = c->hdr_buf.substr(pos + 4);
                            c->hdr_buf.clear();
                            if (!body_left.empty()) {
                                int frc = feed_chunked_bytes(
                                    *c, reinterpret_cast<const uint8_t*>(body_left.data()),
                                    body_left.size(), now);
                                if (frc < 0) { close_conn(c, false, "protocol_error"); break; }
                                if (frc == 0) {
                                    close_conn(c, false, c->is_slow ? "slow_evicted" : "eof_early");
                                    break;
                                }
                            }
                        } else {
                            int frc = feed_chunked_bytes(*c, ptr, rem, now);
                            if (frc < 0) { close_conn(c, false, "protocol_error"); break; }
                            if (frc == 0) {
                                close_conn(c, false, c->is_slow ? "slow_evicted" : "eof_early");
                                break;
                            }
                        }
                    } else if (r == 0) {
                        close_conn(c, false, c->is_slow ? "slow_evicted" : "eof_early");
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        if (errno == EINTR) continue;
                        close_conn(c, false, c->is_slow ? "slow_evicted" : "read_error");
                        break;
                    }
                }
            }
        }
    }

    // Collect latency samples and close remaining active connections cleanly
    for (auto& cp : conns) {
        if (cp->got_ttfb) stats.ttfb_all.push_back(cp->ttfb_ms);
        if (cp->got_ttff) {
            stats.ttff_all.push_back(cp->ttff_ms);
            if (!cp->is_slow) stats.ttff_normal.push_back(cp->ttff_ms);
        }
        if (cp->state != ViewerState::kClosed && cp->state != ViewerState::kPending) {
            close_conn(cp.get(), true, "");
        }
    }
}

struct Percentiles {
    size_t count = 0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;
};

Percentiles compute_percentiles(std::vector<double>& vals) {
    Percentiles p;
    p.count = vals.size();
    if (vals.empty()) return p;
    std::sort(vals.begin(), vals.end());
    auto at = [&](double q) -> double {
        double idx = q * static_cast<double>(vals.size() - 1);
        size_t lo = static_cast<size_t>(std::floor(idx));
        size_t hi = std::min(vals.size() - 1, lo + 1);
        double frac = idx - static_cast<double>(lo);
        return vals[lo] * (1.0 - frac) + vals[hi] * frac;
    };
    p.p50 = at(0.50);
    p.p95 = at(0.95);
    p.p99 = at(0.99);
    p.max = vals.back();
    return p;
}

std::string format_percentiles_json(const Percentiles& p) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(2)
       << "{\"count\": " << p.count
       << ", \"p50\": " << p.p50
       << ", \"p95\": " << p.p95
       << ", \"p99\": " << p.p99
       << ", \"max\": " << p.max << "}";
    return os.str();
}

}  // namespace

int main(int argc, char** argv) {
    ::signal(SIGPIPE, SIG_IGN);

    Config cfg;
    std::string err;
    if (!parse_args(argc, argv, cfg, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 2;
    }

    const double theo_mbps = static_cast<double>(cfg.viewers) * static_cast<double>(cfg.bitrate_kbps) / 1000.0;
    const double theo_mbytes_s = theo_mbps / 8.0;
    const int slow_target = static_cast<int>(std::llround(static_cast<double>(cfg.viewers) * cfg.slow_ratio));
    const int normal_target = cfg.viewers - slow_target;

    if (cfg.dry_run) {
        std::ostringstream js;
        js << std::fixed << std::setprecision(3)
           << "{\n"
           << "  \"dry_run\": true,\n"
           << "  \"theoretical_egress_mbps\": " << theo_mbps << ",\n"
           << "  \"theoretical_egress_mbytes_s\": " << theo_mbytes_s << ",\n"
           << "  \"config\": {\n"
           << "    \"streams\": " << cfg.streams << ",\n"
           << "    \"viewers\": " << cfg.viewers << ",\n"
           << "    \"normal_target\": " << normal_target << ",\n"
           << "    \"slow_target\": " << slow_target << ",\n"
           << "    \"bitrate_kbps\": " << cfg.bitrate_kbps << ",\n"
           << "    \"fps\": " << cfg.fps << ",\n"
           << "    \"gop_sec\": " << cfg.gop_sec << ",\n"
           << "    \"connect_rate\": " << cfg.connect_rate << ",\n"
           << "    \"duration_sec\": " << cfg.duration_sec << ",\n"
           << "    \"slow_ratio\": " << cfg.slow_ratio << ",\n"
           << "    \"slow_rate_kbps\": " << cfg.slow_rate_kbps << ",\n"
           << "    \"reader_threads\": " << cfg.reader_threads << "\n"
           << "  }\n"
           << "}\n";
        std::cout << js.str();
        if (!cfg.json_out.empty()) {
            std::ofstream ofs(cfg.json_out);
            if (!ofs) {
                std::cerr << "ERROR: cannot write " << cfg.json_out << "\n";
                return 1;
            }
            ofs << js.str();
        }
        return 0;
    }

    sockaddr_in rtmp_addr{};
    sockaddr_in http_addr{};
    if (!resolve_ipv4(cfg.rtmp_host, cfg.rtmp_port, rtmp_addr)) {
        std::cerr << "ERROR: cannot resolve rtmp host " << cfg.rtmp_host << "\n";
        return 1;
    }
    if (!resolve_ipv4(cfg.http_host, cfg.http_port, http_addr)) {
        std::cerr << "ERROR: cannot resolve http host " << cfg.http_host << "\n";
        return 1;
    }

    // 1. Start synthetic RTMP publishers and wait until all are live with hot GOP cache.
    std::atomic<int> pubs_ready{0};
    std::atomic<int> pubs_failed{0};
    std::atomic<bool> stop_pubs{false};
    std::mutex ready_mu;
    std::condition_variable ready_cv;

    std::vector<std::thread> pub_threads;
    pub_threads.reserve(static_cast<size_t>(cfg.streams));
    for (int s = 0; s < cfg.streams; ++s) {
        pub_threads.emplace_back(run_publisher, std::cref(cfg), std::cref(rtmp_addr), s,
                                 std::ref(pubs_ready), std::ref(pubs_failed),
                                 std::ref(ready_mu), std::ref(ready_cv), std::ref(stop_pubs));
    }

    {
        std::unique_lock<std::mutex> lk(ready_mu);
        ready_cv.wait_for(lk, std::chrono::seconds(10), [&]() {
            return (pubs_ready.load() + pubs_failed.load()) >= cfg.streams;
        });
    }

    if (pubs_ready.load() < cfg.streams) {
        stop_pubs.store(true);
        for (auto& t : pub_threads) t.join();
        std::cerr << "ERROR: publishers ready " << pubs_ready.load() << "/" << cfg.streams << "\n";
        return 1;
    }

    // Brief settle so server finishes indexing initial IDR into GOP cache.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // 2. Partition viewers across reader threads with uniform ramp-up schedule.
    const int num_workers = std::min(cfg.reader_threads, cfg.viewers);
    const auto ramp_start = Clock::now();
    const double ramp_sec = static_cast<double>(cfg.viewers) / cfg.connect_rate;
    const auto steady_start = ramp_start +
        std::chrono::milliseconds(static_cast<int64_t>(ramp_sec * 1000.0) + 300);
    const auto end_time = steady_start + std::chrono::seconds(cfg.duration_sec);

    std::vector<std::vector<std::unique_ptr<ViewerConn>>> buckets(static_cast<size_t>(num_workers));
    for (int i = 0; i < cfg.viewers; ++i) {
        auto c = std::make_unique<ViewerConn>();
        c->id = i;
        c->stream_idx = i % cfg.streams;
        c->is_slow = (i < slow_target);
        auto delay_us = static_cast<int64_t>((static_cast<double>(i) / cfg.connect_rate) * 1e6);
        c->scheduled_start = ramp_start + std::chrono::microseconds(delay_us);
        buckets[static_cast<size_t>(i % num_workers)].push_back(std::move(c));
    }

    std::atomic<int> active_viewers{0};
    std::vector<WorkerStats> wstats(static_cast<size_t>(num_workers));
    std::vector<std::thread> reader_threads;
    reader_threads.reserve(static_cast<size_t>(num_workers));
    for (int w = 0; w < num_workers; ++w) {
        reader_threads.emplace_back(run_reader_worker, std::cref(cfg), std::cref(http_addr),
                                    std::move(buckets[static_cast<size_t>(w)]),
                                    steady_start, end_time,
                                    std::ref(active_viewers), std::ref(wstats[static_cast<size_t>(w)]));
    }

    // Sample active viewers during steady-state window.
    int steady_min = std::numeric_limits<int>::max();
    int steady_max = 0;
    int64_t steady_sum = 0;
    int steady_samples = 0;
    while (Clock::now() < end_time) {
        auto now = Clock::now();
        if (now >= steady_start) {
            int cur = active_viewers.load(std::memory_order_relaxed);
            steady_min = std::min(steady_min, cur);
            steady_max = std::max(steady_max, cur);
            steady_sum += cur;
            ++steady_samples;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    for (auto& t : reader_threads) t.join();
    stop_pubs.store(true);
    for (auto& t : pub_threads) t.join();

    if (steady_samples == 0) steady_min = 0;
    double steady_avg = steady_samples > 0
        ? static_cast<double>(steady_sum) / static_cast<double>(steady_samples) : 0.0;

    // Aggregate worker stats.
    WorkerStats agg;
    for (auto& ws : wstats) {
        agg.steady_bytes_normal += ws.steady_bytes_normal;
        agg.steady_bytes_slow += ws.steady_bytes_slow;
        agg.total_bytes += ws.total_bytes;
        agg.connected += ws.connected;
        agg.completed_cleanly += ws.completed_cleanly;
        agg.normal_early_disconnects += ws.normal_early_disconnects;
        agg.slow_early_disconnects += ws.slow_early_disconnects;
        agg.reasons.add(ws.reasons);
        agg.ttfb_all.insert(agg.ttfb_all.end(), ws.ttfb_all.begin(), ws.ttfb_all.end());
        agg.ttff_all.insert(agg.ttff_all.end(), ws.ttff_all.begin(), ws.ttff_all.end());
        agg.ttff_normal.insert(agg.ttff_normal.end(), ws.ttff_normal.begin(), ws.ttff_normal.end());
    }

    const uint64_t steady_total_bytes = agg.steady_bytes_normal + agg.steady_bytes_slow;
    const double actual_mbps = static_cast<double>(steady_total_bytes) * 8.0 /
                               (static_cast<double>(cfg.duration_sec) * 1e6);
    const double normal_mbps = static_cast<double>(agg.steady_bytes_normal) * 8.0 /
                               (static_cast<double>(cfg.duration_sec) * 1e6);

    auto p_ttfb = compute_percentiles(agg.ttfb_all);
    auto p_ttff = compute_percentiles(agg.ttff_all);
    auto p_ttff_normal = compute_percentiles(agg.ttff_normal);

    std::ostringstream js;
    js << std::fixed << std::setprecision(2)
       << "{\n"
       << "  \"theoretical_egress_mbps\": " << theo_mbps << ",\n"
       << "  \"theoretical_egress_mbytes_s\": " << theo_mbytes_s << ",\n"
       << "  \"actual_egress_mbps\": " << actual_mbps << ",\n"
       << "  \"actual_egress_mbytes_s\": " << (actual_mbps / 8.0) << ",\n"
       << "  \"normal_actual_egress_mbps\": " << normal_mbps << ",\n"
       << "  \"streams_published\": " << pubs_ready.load() << ",\n"
       << "  \"steady_bytes\": " << steady_total_bytes << ",\n"
       << "  \"total_bytes\": " << agg.total_bytes << ",\n"
       << "  \"config\": {\n"
       << "    \"streams\": " << cfg.streams << ",\n"
       << "    \"viewers\": " << cfg.viewers << ",\n"
       << "    \"bitrate_kbps\": " << cfg.bitrate_kbps << ",\n"
       << "    \"fps\": " << cfg.fps << ",\n"
       << "    \"gop_sec\": " << cfg.gop_sec << ",\n"
       << "    \"connect_rate\": " << cfg.connect_rate << ",\n"
       << "    \"duration_sec\": " << cfg.duration_sec << ",\n"
       << "    \"slow_ratio\": " << cfg.slow_ratio << ",\n"
       << "    \"slow_rate_kbps\": " << cfg.slow_rate_kbps << ",\n"
       << "    \"reader_threads\": " << num_workers << "\n"
       << "  },\n"
       << "  \"connections\": {\n"
       << "    \"target\": " << cfg.viewers << ",\n"
       << "    \"normal_target\": " << normal_target << ",\n"
       << "    \"slow_target\": " << slow_target << ",\n"
       << "    \"connected\": " << agg.connected << ",\n"
       << "    \"steady_active_min\": " << steady_min << ",\n"
       << "    \"steady_active_avg\": " << steady_avg << ",\n"
       << "    \"steady_active_max\": " << steady_max << ",\n"
       << "    \"completed_cleanly\": " << agg.completed_cleanly << ",\n"
       << "    \"normal_early_disconnects\": " << agg.normal_early_disconnects << ",\n"
       << "    \"slow_early_disconnects\": " << agg.slow_early_disconnects << "\n"
       << "  },\n"
       << "  \"disconnect_reasons\": {\n"
       << "    \"connect_error\": " << agg.reasons.connect_error << ",\n"
       << "    \"http_non_200\": " << agg.reasons.http_non_200 << ",\n"
       << "    \"protocol_error\": " << agg.reasons.protocol_error << ",\n"
       << "    \"eof_early\": " << agg.reasons.eof_early << ",\n"
       << "    \"read_error\": " << agg.reasons.read_error << ",\n"
       << "    \"slow_evicted\": " << agg.reasons.slow_evicted << "\n"
       << "  },\n"
       << "  \"latency_ms\": {\n"
       << "    \"ttfb\": " << format_percentiles_json(p_ttfb) << ",\n"
       << "    \"ttff\": " << format_percentiles_json(p_ttff) << ",\n"
       << "    \"normal_ttff\": " << format_percentiles_json(p_ttff_normal) << "\n"
       << "  }\n"
       << "}\n";

    std::cout << js.str();
    if (!cfg.json_out.empty()) {
        std::ofstream ofs(cfg.json_out);
        if (!ofs) {
            std::cerr << "ERROR: cannot write " << cfg.json_out << "\n";
            return 1;
        }
        ofs << js.str();
    }
    return 0;
}
