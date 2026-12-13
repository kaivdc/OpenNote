#include "LanDiscovery.h"
#include "AccessProtocol.h"

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace {
constexpr auto Service = "_opennote._tcp";

class DiscoveryProcess {
public:
    ~DiscoveryProcess() { stop(); }
    bool start(const std::vector<std::string>& arguments, bool capture);
    void stop();
    bool reap();
    int pipe() const { return pipe_; }
    bool running() const { return child_ > 0; }

private:
    int child_ = -1;
    int pipe_ = -1;
};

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
} // namespace

struct LanAdvertisement::Provider {
    DiscoveryProcess process;
};

LanAdvertisement::LanAdvertisement() = default;
LanAdvertisement::~LanAdvertisement() = default;

bool LanAdvertisement::start(const std::string& name, const ServerEndpoint& listener,
                             const std::optional<ServerEndpoint>& advertised) {
    stop();
    std::vector<std::string> command{"avahi-publish-service", "--", name, Service,
                                    std::to_string(listener.port), "protocol=" + std::to_string(AccessProtocolVersion),
                                    listener.tls ? "transport=tls" : "transport=tcp"};
    if (listener.host != "0.0.0.0") command.push_back("bind=" + listener.host);
    if (listener.tls && advertised) command.push_back("tls-host=" + advertised->host);
    auto provider = std::make_unique<Provider>();
    if (!provider->process.start(command, false)) return false;
    provider_ = std::move(provider);
    return true;
}

bool LanAdvertisement::stopped() {
    if (!provider_ || !provider_->process.reap()) return false;
    stop();
    return true;
}

void LanAdvertisement::stop() { provider_.reset(); }

struct LanBrowser::Provider {
    DiscoveryProcess process;
    std::string pending;
};

LanBrowser::LanBrowser() = default;
LanBrowser::~LanBrowser() = default;

void LanBrowser::show(bool visible) {
    if (!setVisible(visible)) return;
    provider_.reset();
    if (!visible) return;
    auto provider = std::make_unique<Provider>();
    if (!provider->process.start({"avahi-browse", "--parsable", "--resolve", Service}, true)) {
        error_ = "Local discovery needs Avahi. Use a host and port to connect manually.";
        return;
    }
    provider_ = std::move(provider);
}

void LanBrowser::update() {
    if (!provider_) return;
    auto& pending = provider_->pending;
    char buffer[4096];
    // Limit work in one frame when a busy network returns many services.
    for (int i = 0; i < 4; ++i) {
        const auto count = read(provider_->process.pipe(), buffer, sizeof(buffer));
        if (count <= 0) break;
        pending.append(buffer, static_cast<std::size_t>(count));
        for (auto next = pending.find('\n'); next != std::string::npos; next = pending.find('\n')) {
            if (next < 4096) processRecord(std::string_view(pending).substr(0, next));
            pending.erase(0, next + 1);
        }
        if (pending.size() > 4096) pending.clear();
    }
    if (provider_->process.reap()) {
        provider_.reset();
        records_.clear();
        error_ = "The local discovery service is unavailable. Use a host and port to connect manually.";
    }
}
