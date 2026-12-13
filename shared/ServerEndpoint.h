#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

inline constexpr std::uint16_t DefaultServerPort = 5432;

struct ServerEndpoint {
    std::string host;
    std::uint16_t port = DefaultServerPort;
    bool tls = false;

    bool operator==(const ServerEndpoint&) const = default;
};

inline std::optional<std::uint16_t> parseServerPort(std::string_view value) {
    if (value.empty()) return std::nullopt;
    unsigned port = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), port);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || port == 0 || port > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(port);
}

inline bool validServerHost(std::string_view host) {
    return !host.empty() && host.size() <= 253 &&
           host.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") ==
               std::string_view::npos;
}

inline std::string endpointAddress(const ServerEndpoint& endpoint) {
    return endpoint.host + ":" + std::to_string(endpoint.port);
}
