#include "stream_key.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cstdint>

namespace streamrelay::rtmp {

namespace {

bool is_valid_port_text(std::string_view text) {
    if (text.empty() || text.size() > 5) {
        return false;
    }
    std::uint32_t value = 0;
    for (unsigned char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10U + static_cast<std::uint32_t>(c - '0');
    }
    return value <= 65535U;
}

bool has_forbidden_chars(std::string_view text) {
    for (unsigned char ch : text) {
        if (ch < 0x20 || ch == 0x7F || ch == '\\') {
            return true;
        }
    }
    return false;
}

std::string to_lower_ascii(std::string_view text) {
    std::string result(text);
    for (char& ch : result) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return result;
}

std::string_view strip_query(std::string_view text) {
    const std::size_t qpos = text.find('?');
    return qpos == std::string_view::npos ? text : text.substr(0, qpos);
}

std::string_view trim_slashes(std::string_view text) {
    while (!text.empty() && text.front() == '/') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == '/') {
        text.remove_suffix(1);
    }
    return text;
}

bool valid_path_segments(std::string_view path) {
    if (path.empty() || has_forbidden_chars(path)) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::string_view seg =
            slash == std::string_view::npos ? path.substr(start) : path.substr(start, slash - start);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

std::string strip_protocol_suffix(std::string_view stream) {
    const std::string lower = to_lower_ascii(stream);
    for (std::string_view suffix : {".flv", ".m3u8", ".ts"}) {
        if (lower.size() > suffix.size() &&
            lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return std::string(stream.substr(0, stream.size() - suffix.size()));
        }
    }
    return std::string(stream);
}

}  // namespace

bool parse_authority(std::string_view authority, std::string& host_out, bool& is_ip_out) {
    host_out.clear();
    is_ip_out = false;
    if (authority.empty()) {
        return false;
    }
    for (unsigned char c : authority) {
        if (c <= 0x20 || c >= 0x7F || c == '@' || c == '/' || c == '\\' || c == '?' ||
            c == '#' || c == ',') {
            return false;
        }
    }

    unsigned char addr_buf[16];
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return false;
        }
        const std::string_view inside = authority.substr(1, close - 1);
        if (inet_pton(AF_INET6, std::string(inside).c_str(), addr_buf) != 1) {
            return false;
        }
        const std::string_view tail = authority.substr(close + 1);
        if (!tail.empty() && (tail.front() != ':' || !is_valid_port_text(tail.substr(1)))) {
            return false;
        }
        host_out.assign(inside.data(), inside.size());
        is_ip_out = true;
        return true;
    }

    const std::size_t first_colon = authority.find(':');
    const std::string_view bare =
        first_colon == std::string_view::npos ? authority : authority.substr(0, first_colon);
    if (bare.empty()) {
        return false;
    }
    if (first_colon != std::string_view::npos) {
        const std::string_view port_text = authority.substr(first_colon + 1);
        if (port_text.find(':') != std::string_view::npos || !is_valid_port_text(port_text)) {
            return false;
        }
    }

    host_out.assign(bare.data(), bare.size());
    if (inet_pton(AF_INET, host_out.c_str(), addr_buf) == 1) {
        is_ip_out = true;
    } else if (host_out.find(':') != std::string::npos) {
        return false;
    }
    return true;
}

std::optional<StreamKey> normalize_stream_key(std::string_view tc_url,
                                              std::string_view app_param,
                                              std::string_view publish_name) {
    if (has_forbidden_chars(tc_url) || has_forbidden_chars(app_param) ||
        has_forbidden_chars(publish_name)) {
        return std::nullopt;
    }

    std::string vhost(kDefaultVhost);
    std::string_view app_from_url;

    if (!tc_url.empty()) {
        std::string_view rest = tc_url;
        const std::size_t scheme_pos = rest.find("://");
        if (scheme_pos != std::string_view::npos) {
            const std::string scheme = to_lower_ascii(rest.substr(0, scheme_pos));
            if (scheme != "rtmp") {
                return std::nullopt;
            }
            rest.remove_prefix(scheme_pos + 3);
        }
        const std::size_t slash = rest.find('/');
        const std::string_view authority =
            slash == std::string_view::npos ? rest : rest.substr(0, slash);
        if (slash != std::string_view::npos) {
            app_from_url = rest.substr(slash + 1);
        }
        if (!authority.empty()) {
            std::string host_only;
            bool is_ip = false;
            if (!parse_authority(authority, host_only, is_ip)) {
                return std::nullopt;
            }
            const std::string lower_host = to_lower_ascii(host_only);
            // IP literals (IPv4/IPv6) and localhost all refer to this server, so they
            // share the default vhost; DNS names keep an explicit virtual host.
            if (!is_ip && lower_host != "localhost") {
                if (has_forbidden_chars(lower_host) || lower_host.find("..") != std::string::npos) {
                    return std::nullopt;
                }
                vhost = lower_host;
            }
        }
    }

    std::string_view raw_app = app_param.empty() ? app_from_url : app_param;
    raw_app = trim_slashes(strip_query(raw_app));
    if (!valid_path_segments(raw_app)) {
        return std::nullopt;
    }

    std::string_view raw_stream = trim_slashes(strip_query(publish_name));
    if (!valid_path_segments(raw_stream)) {
        return std::nullopt;
    }
    std::string stream = strip_protocol_suffix(raw_stream);
    if (!valid_path_segments(stream)) {
        return std::nullopt;
    }

    return StreamKey{std::move(vhost), std::string(raw_app), std::move(stream)};
}

}  // namespace streamrelay::rtmp
