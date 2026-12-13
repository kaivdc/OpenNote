#include "LanDiscovery.h"
#include "AccessProtocol.h"
#include "Socket.h"

#include <tuple>
#ifndef _WIN32
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;
#endif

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

#ifdef _WIN32
bool DiscoveryProcess::start(const std::vector<std::string>&, bool) { return false; }
void DiscoveryProcess::stop() {}
bool DiscoveryProcess::reap() { return false; }
#else
bool DiscoveryProcess::start(const std::vector<std::string>& arguments, bool capture) {
    stop();
    int pipes[2] = {-1, -1};
    if (capture && ::pipe(pipes) != 0) return false;
    if (capture) {
        if (fcntl(pipes[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(pipes[0], F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(pipes[1], F_SETFD, FD_CLOEXEC) < 0) {
            close(pipes[0]);
            close(pipes[1]);
            return false;
        }
    }
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        if (capture) { close(pipes[0]); close(pipes[1]); }
        return false;
    }
    int result = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (result == 0 && capture) result = posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    if (result == 0 && capture) result = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
    if (result == 0) result = posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
#endif
#endif

    std::vector<char*> argv;
    for (const auto& value : arguments) argv.push_back(const_cast<char*>(value.c_str()));
    argv.push_back(nullptr);
    pid_t child = -1;
    if (result == 0) result = posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (capture) close(pipes[1]);
    if (result != 0) {
        if (capture) close(pipes[0]);
        return false;
    }
    child_ = child;
    pipe_ = pipes[0];
    return true;
}

void DiscoveryProcess::stop() {
    if (running() && !reap()) {
        kill(child_, SIGTERM);
        for (int tries = 0; tries < 10 && !reap(); ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (running()) {
            kill(child_, SIGKILL);
            while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
            child_ = -1;
        }
    }
    if (pipe_ >= 0) {
        close(pipe_);
        pipe_ = -1;
    }
}

bool DiscoveryProcess::reap() {
    if (!running()) return false;
    const auto result = waitpid(child_, nullptr, WNOHANG);
    if (result <= 0 && (result == 0 || errno != ECHILD)) return false;
    child_ = -1;
    if (pipe_ >= 0) close(pipe_);
    pipe_ = -1;
    return true;
}
#endif

void LanBrowser::show(bool visible) {
    if (visible == visible_) return;
    visible_ = visible;
    error_.clear();
    pending_.clear();
    records_.clear();
#ifdef _WIN32
    if (visible) error_ = "Use a host and port to connect manually on Windows.";
#else
    if (!visible) {
        process_.stop();
    } else if (!process_.start({"avahi-browse", "--parsable", "--resolve", std::string(Service)}, true)) {
        error_ = "Local discovery needs Avahi. Use a host and port to connect manually.";
    }
#endif
}

void LanBrowser::update() {
#ifndef _WIN32
    if (!process_.running()) return;
    char buffer[4096];
    // Limit work in one frame when a busy network returns many services.
    for (int i = 0; i < 4; ++i) {
        const auto count = read(process_.pipe(), buffer, sizeof(buffer));
        if (count <= 0) break;
        pending_.append(buffer, static_cast<std::size_t>(count));
        for (auto next = pending_.find('\n'); next != std::string::npos; next = pending_.find('\n')) {
            if (next < 4096) processRecord(std::string_view(pending_).substr(0, next));
            pending_.erase(0, next + 1);
        }
        if (pending_.size() > 4096) pending_.clear();
    }
    if (process_.reap()) {
        records_.clear();
        error_ = "The local discovery service is unavailable. Use a host and port to connect manually.";
    }
#endif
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

void LanBrowser::processRecord(std::string_view line) {
    const auto record = fields(line);
    if (record.size() < 6 || record[2] != "IPv4" || record[4] != Service || record[5] != "local") return;
    const auto key = std::string(record[1]) + ";" + std::string(record[3]);
    if (record[0] == "-") {
        records_.erase(key);
        return;
    }
    if (record[0] != "=" || record.size() < 10 || (records_.size() >= 128 && !records_.contains(key))) return;
    const auto port = parseServerPort(record[8]);
    const auto name = decodeName(record[3]);
    const auto protocol = txt(record[9], "protocol=");
    const auto transport = txt(record[9], "transport=");
    if (!port || name.empty() || protocol != std::to_string(AccessProtocolVersion) ||
        (transport != "tcp" && transport != "tls")) return;
    in_addr ipv4{};
    const std::string address(record[7]);
    if (inet_pton(AF_INET, address.c_str(), &ipv4) != 1 || address == "0.0.0.0") return;
    const auto bind = txt(record[9], "bind=");
    if (!bind.empty() && bind != address) return;
    const auto tlsHost = txt(record[9], "tls-host=");
    if (transport == "tls" && !tlsHost.empty() && !validServerHost(tlsHost)) return;
    const ServerEndpoint endpoint{transport == "tls" && !tlsHost.empty() ? std::string(tlsHost) : address,
                                  *port, transport == "tls"};
    if (!validServerHost(record[6])) return;
    records_[key] = {{name, endpoint}, std::string(record[6])};
}

bool announceLan(DiscoveryProcess& process, const std::string& name, const ServerEndpoint& listener,
                 const std::optional<ServerEndpoint>& advertised) {
    std::vector<std::string> command{"avahi-publish-service", "--", name, std::string(Service),
                                     std::to_string(listener.port), "protocol=" + std::to_string(AccessProtocolVersion),
                                     listener.tls ? "transport=tls" : "transport=tcp"};
    if (listener.host != "0.0.0.0") command.push_back("bind=" + listener.host);
    if (listener.tls && advertised) command.push_back("tls-host=" + advertised->host);
    return process.start(command, false);
}
