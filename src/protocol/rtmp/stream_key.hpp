#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace streamrelay::rtmp {

constexpr std::string_view kDefaultVhost = "__defaultVhost__";

struct StreamKey {
    std::string vhost;
    std::string app;
    std::string stream;

    bool operator==(const StreamKey& other) const {
        return vhost == other.vhost && app == other.app && stream == other.stream;
    }

    std::string to_string() const {
        return vhost + "/" + app + "/" + stream;
    }
};

struct StreamKeyHash {
    std::size_t operator()(const StreamKey& key) const noexcept {
        const std::size_t h1 = std::hash<std::string>{}(key.vhost);
        const std::size_t h2 = std::hash<std::string>{}(key.app);
        const std::size_t h3 = std::hash<std::string>{}(key.stream);
        return h1 ^ (h2 << 1) ^ (h3 << 2);
    }
};

// Parses an authority ("host", "host:port", "[ipv6]", "[ipv6]:port").
// On success returns true and sets host_out to the bare host (IPv6 without brackets)
// and is_ip_out to whether host_out is an IPv4/IPv6 literal. Rejects embedded whitespace,
// control characters, delimiters, multiple colons in bare hosts, and non-numeric or
// out-of-range ports.
bool parse_authority(std::string_view authority, std::string& host_out, bool& is_ip_out);

std::optional<StreamKey> normalize_stream_key(std::string_view tc_url,
                                              std::string_view app_param,
                                              std::string_view publish_name);

}  // namespace streamrelay::rtmp
