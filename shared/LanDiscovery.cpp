#include "LanDiscovery.h"
#include "AccessProtocol.h"
#include "Socket.h"

#include <tuple>
#include <algorithm>

namespace {
constexpr std::string_view Service = "_opennote._tcp";

std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> result;
    while (result.size() < 10) {
        const auto end = line.find(';');
        if (result.size() == 9 || end == std::string_view::npos) {
            result.push_back(line);
            break;
        }
        result.push_back(line.substr(0, end));
        line.remove_prefix(end + 1);
    }
    return result;
}

std::string decodeName(std::string_view name) {
    std::string result;
    for (std::size_t i = 0; i < name.size(); ++i) {
        unsigned char ch = name[i];
        if (ch == '\\' && i + 3 < name.size() && name[i+1] >= '0' && name[i+1] <= '9' &&
            name[i+2] >= '0' && name[i+2] <= '9' && name[i+3] >= '0' && name[i+3] <= '9') {
            const unsigned escaped = (name[i+1] - '0') * 100 + (name[i+2] - '0') * 10 + name[i+3] - '0';
            if (escaped > 255) return {};
            ch = static_cast<unsigned char>(escaped);
            i += 3;
        }
        if (ch < 32 || ch == 127) return {};
        result.push_back(static_cast<char>(ch));
    }
    return result;
}

std::string_view txt(std::string_view record, std::string_view property) {
    while (!record.empty()) {
        const auto begin = record.find('"');
        if (begin == std::string_view::npos) break;
        record.remove_prefix(begin + 1);
        const auto end = record.find('"');
        if (end == std::string_view::npos) break;
        const auto token = record.substr(0, end);
        if (token.starts_with(property)) return token.substr(property.size());
        record.remove_prefix(end + 1);
    }
    return {};
}
} // namespace

bool LanBrowser::setVisible(bool visible) {
    if (visible == visible_) return false;
    visible_ = visible;
    error_.clear();
    records_.clear();
    return true;
}

std::vector<NearbyServer> LanBrowser::servers() const {
    using ServiceKey = std::tuple<std::string_view, std::string_view, std::uint16_t, bool>;
    std::map<ServiceKey, const NearbyServer*> services;
    for (const auto& [interface, advertisement] : records_) {
        const auto& server = advertisement.server;
        services.try_emplace({server.name, advertisement.serviceHost, server.endpoint.port, server.endpoint.tls}, &server);
    }
    std::vector<NearbyServer> visible;
    for (const auto& [key, server] : services) visible.push_back(*server);
    return visible;
}

bool LanBrowser::remember(const std::string& key, std::string name, std::string_view serviceHost,
                          std::string address, std::uint16_t port, std::string_view version,
                          std::string_view transport, std::string_view bind, std::string_view tlsHost) {
    if (records_.size() >= 128 && !records_.contains(key)) return false;
    if (!port || name.empty() || name.size() > 255 || version != std::to_string(AccessProtocolVersion) ||
        (transport != "tcp" && transport != "tls") || !validServerHost(serviceHost)) return false;
    if (std::any_of(name.begin(), name.end(), [](unsigned char value) { return value < 32 || value == 127; })) {
        return false;
    }
    in_addr ipv4{};
    if (inet_pton(AF_INET, address.c_str(), &ipv4) != 1 || address == "0.0.0.0" ||
        (!bind.empty() && bind != address)) return false;

    const bool secure = transport == "tls";
    if (secure && !tlsHost.empty()) {
        if (!validServerHost(tlsHost)) return false;
        address = tlsHost;
    }
    records_.insert_or_assign(key, Advertisement{{std::move(name), {std::move(address), port, secure}},
                                                 std::string(serviceHost)});
    return true;
}

void LanBrowser::processRecord(std::string_view line) {
    const auto record = fields(line);
    if (record.size() < 6 || record[2] != "IPv4" || record[4] != Service || record[5] != "local") return;
    const auto key = std::string(record[1]) + ";" + std::string(record[3]);
    if (record[0] == "-") {
        records_.erase(key);
        return;
    }
    if (record[0] != "=" || record.size() < 10) return;
    const auto port = parseServerPort(record[8]);
    if (!port) return;
    remember(key, decodeName(record[3]), record[6], std::string(record[7]), *port, txt(record[9], "protocol="),
             txt(record[9], "transport="), txt(record[9], "bind="), txt(record[9], "tls-host="));
}
