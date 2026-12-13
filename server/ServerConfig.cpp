#include "ServerConfig.h"
#include "PlatformPaths.h"
#include "Socket.h"

#include <algorithm>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace {

using nlohmann::json;
namespace fs = std::filesystem;

bool isIpv4Address(const std::string& value) {
    in_addr parsed{};
    return inet_pton(AF_INET, value.c_str(), &parsed) == 1;
}

std::uint16_t readPort(const json& object, const char* key, std::uint16_t fallback) {
    if (!object.contains(key)) return fallback;
    const auto& number = object.at(key);
    if (number.is_number_integer()) {
        const auto value = number.get<std::uint64_t>();
        if (value > 0 && value <= 65535) return static_cast<std::uint16_t>(value);
    }
    throw std::runtime_error(std::string(key) + " must be an integer from 1 to 65535.");
}

fs::path readPath(const json& object, const char* key, const fs::path& base, bool optional) {
    const auto& value = object.at(key);
    if (optional && value.is_null()) return {};
    const auto path = pathFromUtf8(value.get<std::string>());
    if (path.empty()) throw std::runtime_error(std::string(key) + " must be a file path.");
    return fs::weakly_canonical(base / path);
}

void applyConfig(ServerConfig& config, const fs::path& filePath) {
    std::ifstream file(filePath);
    if (!file) throw std::runtime_error("Could not open server configuration " + pathToUtf8(filePath));
    const json data = json::parse(file);
    if (!data.is_object()) throw std::runtime_error("The server configuration must be a JSON object.");

    const auto base = fs::absolute(filePath).parent_path();
    config.listener.host = data.value("listen_address", config.listener.host);
    config.listener.port = readPort(data, "port", config.listener.port);
    config.trustedLan = data.value("trusted_lan", false);
    config.databasePath = data.contains("database_path") ? readPath(data, "database_path", base, false)
                                                        : base / config.databasePath;
    config.logPath = data.contains("log_path") ? readPath(data, "log_path", base, true)
                                              : base / config.logPath;
    if (data.contains("status_path")) config.statusPath = readPath(data, "status_path", base, true);

    if (data.contains("tls") && !data.at("tls").is_null()) {
        const auto& tls = data.at("tls");
        config.tlsCertificate = readPath(tls, "certificate", base, false);
        config.tlsPrivateKey = readPath(tls, "private_key", base, false);
        config.listener.tls = true;
    }
    config.legacyOwner = data.value("legacy_owner", std::string{});
    if (data.contains("session_seconds")) {
        const auto& seconds = data.at("session_seconds");
        if (!seconds.is_number_integer() || seconds.get<std::uint64_t>() < 5 ||
            seconds.get<std::uint64_t>() > 86400) {
            throw std::runtime_error("session_seconds must be an integer from 5 to 86400.");
        }
        config.sessionSeconds = seconds.get<unsigned>();
    }

    if (data.contains("advertised_host")) {
        const auto host = data.at("advertised_host").get<std::string>();
        if (!validServerHost(host) || host == "0.0.0.0") {
            throw std::runtime_error("advertised_host must be a hostname or reachable IPv4 address.");
        }
        // A zero port means the final board listener port, including any CLI override.
        config.advertisedEndpoint = ServerEndpoint{host, readPort(data, "advertised_port", 0), config.listener.tls};
    } else if (data.contains("advertised_port")) {
        throw std::runtime_error("advertised_port requires advertised_host.");
    }

    if (data.contains("admin") && !data.at("admin").is_null()) {
        const auto& admin = data.at("admin");
        const auto host = admin.value("listen_address", std::string("127.0.0.1"));
        if (!isLoopbackAddress(host)) throw std::runtime_error("The admin address must be IPv4 loopback.");
        config.adminListener = ServerEndpoint{host, readPort(admin, "port", 8090)};
    }

    if (data.contains("discovery") && !data.at("discovery").is_null()) {
        config.discoveryName = data.at("discovery").at("display_name").get<std::string>();
        if (config.discoveryName.empty() || config.discoveryName.size() > 63 ||
            std::any_of(config.discoveryName.begin(), config.discoveryName.end(),
                        [](unsigned char ch) { return ch < 32 || ch == 127; })) {
            throw std::runtime_error("The discovery display name must be 1 to 63 bytes of single-line text.");
        }
    }
}

void checkStatePaths(ServerConfig& config) {
    config.databasePath = fs::weakly_canonical(fs::absolute(config.databasePath));
    if (!config.logPath.empty()) config.logPath = fs::weakly_canonical(fs::absolute(config.logPath));
    if (!config.statusPath.empty()) config.statusPath = fs::weakly_canonical(fs::absolute(config.statusPath));

    std::set<fs::path> unique;
    const auto overlaps = [](const fs::path& path, const fs::path& other) {
        std::error_code error;
#ifdef _WIN32
        if (CompareStringOrdinal(path.c_str(), -1, other.c_str(), -1, TRUE) == CSTR_EQUAL) return true;
#endif
        return path == other || fs::equivalent(path, other, error);
    };
    for (const auto& path : config.statePaths()) {
        if (path.empty()) continue;
        const auto canonical = fs::weakly_canonical(path);
        if (overlaps(canonical, config.tlsCertificate) || overlaps(canonical, config.tlsPrivateKey)) {
            throw std::runtime_error("TLS credential files must be outside the server state, log and status paths.");
        }
        for (const auto& existing : unique) {
            if (overlaps(canonical, existing)) {
                throw std::runtime_error("Server state, log and status paths must be separate files.");
            }
        }
        unique.insert(canonical);
    }
}

} // namespace

bool isLoopbackAddress(const std::string& address) {
    in_addr parsed{};
    return inet_pton(AF_INET, address.c_str(), &parsed) == 1 && (ntohl(parsed.s_addr) >> 24) == 127;
}

std::vector<fs::path> ServerConfig::statePaths() const {
    return {databasePath, logPath, statusPath, instanceLockPath(), backupStatusPath(),
            databaseSidecar("-wal"), databaseSidecar("-shm"), databaseSidecar("-journal")};
}

std::optional<ServerEndpoint> ServerConfig::shareEndpoint() const {
    if (advertisedEndpoint) return advertisedEndpoint;
    if (listener.host != "0.0.0.0") return listener;

    const auto endpointFor = [&](const sockaddr* address) -> std::optional<ServerEndpoint> {
        if (!address || address->sa_family != AF_INET) return std::nullopt;
        const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(address);
        const auto bits = ntohl(ipv4->sin_addr.s_addr);
        if (bits == 0 || bits >> 24 == 127) return std::nullopt;
        char host[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &ipv4->sin_addr, host, sizeof(host))) return std::nullopt;
        return ServerEndpoint{host, listener.port, listener.tls};
    };

#ifdef _WIN32
    ULONG capacity = 15 * 1024;
    std::vector<unsigned char> buffer(capacity);
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    PIP_ADAPTER_ADDRESSES interfaces = nullptr;
    for (int attempts = 0; attempts < 3; ++attempts) {
        interfaces = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        const auto result = GetAdaptersAddresses(AF_INET, flags, nullptr, interfaces, &capacity);
        if (result == NO_ERROR) break;
        if (result != ERROR_BUFFER_OVERFLOW || attempts == 2) return std::nullopt;
        buffer.resize(capacity);
    }
    for (const auto* adapter = interfaces; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (const auto* ip = adapter->FirstUnicastAddress; ip; ip = ip->Next) {
            if (auto found = endpointFor(ip->Address.lpSockaddr)) return found;
        }
    }
#else
    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) return std::nullopt;
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owned(interfaces, freeifaddrs);
    for (const ifaddrs* current = interfaces; current; current = current->ifa_next) {
        if (!(current->ifa_flags & IFF_UP) || (current->ifa_flags & IFF_LOOPBACK)) continue;
        if (auto found = endpointFor(current->ifa_addr)) return found;
    }
#endif
    return std::nullopt;
}

ServerLaunch parseServerLaunch(int argc, char* argv[]) {
    ServerLaunch launch;
    fs::path configPath;
    std::vector<std::string_view> positional;
    bool trustedLanFlag = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        if (argument == "--help" || argument == "-h") {
            launch.help = true;
            return launch;
        }
        if (argument == "--trusted-lan") {
            trustedLanFlag = true;
        } else if (argument == "--add-user") {
            if (++i == argc || std::string_view(argv[i]).starts_with("--") || *argv[i] == '\0' ||
                !launch.addUser.empty()) {
                throw std::runtime_error("--add-user requires one account name.");
            }
            launch.addUser = argv[i];
        } else if (argument == "--config" || argument == "--backup") {
            if (++i == argc || std::string_view(argv[i]).starts_with("--") || *argv[i] == '\0') {
                throw std::runtime_error(std::string(argument) + " requires a file path.");
            }
            auto& path = argument == "--config" ? configPath : launch.backupDestination;
            if (!path.empty()) throw std::runtime_error(std::string(argument) + " can be specified once.");
            path = pathFromUtf8(argv[i]);
        } else if (argument.starts_with('-')) {
            throw std::runtime_error("Unknown server option " + std::string(argument));
        } else {
            positional.push_back(argument);
        }
    }

    auto& config = launch.config;
    if (!launch.addUser.empty() && !launch.backupDestination.empty()) {
        throw std::runtime_error("Choose either an account operation or a backup.");
    }
    if (!configPath.empty()) applyConfig(config, configPath);
    if (positional.size() > 2) throw std::runtime_error("Supply at most a port and listen address.");
    if (!positional.empty()) {
        const auto port = parseServerPort(positional[0]);
        if (!port) throw std::runtime_error("Port must be a number between 1 and 65535.");
        config.listener.port = *port;
    }
    if (positional.size() == 2) config.listener.host = positional[1];
    if (!isIpv4Address(config.listener.host)) {
        throw std::runtime_error("Listen address must be a valid IPv4 address.");
    }
    if (config.advertisedEndpoint && config.advertisedEndpoint->port == 0) {
        config.advertisedEndpoint->port = config.listener.port;
    }
    config.trustedLan = config.trustedLan || trustedLanFlag;
    if (launch.backupDestination.empty() && launch.addUser.empty() && !config.listener.tls &&
        !isLoopbackAddress(config.listener.host) && !config.trustedLan) {
        throw std::runtime_error("Set --trusted-lan or trusted_lan in the configuration to listen off loopback.");
    }
    checkStatePaths(config);
    return launch;
}
