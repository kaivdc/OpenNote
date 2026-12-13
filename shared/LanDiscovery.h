#pragma once

#include "ServerEndpoint.h"

#include <map>
#include <string>
#include <vector>

struct NearbyServer {
    std::string name;
    ServerEndpoint endpoint;
};

class DiscoveryProcess {
public:
    DiscoveryProcess() = default;
    ~DiscoveryProcess() { stop(); }
    DiscoveryProcess(const DiscoveryProcess&) = delete;
    DiscoveryProcess& operator=(const DiscoveryProcess&) = delete;
    bool start(const std::vector<std::string>& arguments, bool capture);
    void stop();
    bool reap();
    int pipe() const { return pipe_; }
    bool running() const { return child_ > 0; }

private:
    int child_ = -1;
    int pipe_ = -1;
};

class LanBrowser {
public:
    void show(bool visible);
    void update();
    std::vector<NearbyServer> servers() const;
    const std::string& error() const { return error_; }
    void processRecord(std::string_view line);

private:
    struct Advertisement {
        NearbyServer server;
        std::string serviceHost;
    };

    DiscoveryProcess process_;
    std::map<std::string, Advertisement> records_;
    std::string pending_;
    std::string error_;
    bool visible_ = false;
};

bool announceLan(DiscoveryProcess& process, const std::string& name, const ServerEndpoint& listener,
                 const std::optional<ServerEndpoint>& advertised);
