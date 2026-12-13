#pragma once

#include "ServerEndpoint.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

struct NearbyServer {
    std::string name;
    ServerEndpoint endpoint;
};

class LanAdvertisement {
public:
    LanAdvertisement();
    ~LanAdvertisement();
    bool start(const std::string& name, const ServerEndpoint& listener,
               const std::optional<ServerEndpoint>& advertised);
    void stop();
    bool stopped();

private:
    struct Provider;
    std::unique_ptr<Provider> provider_;
};

class LanBrowser {
public:
    LanBrowser();
    ~LanBrowser();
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

    bool setVisible(bool visible);
    bool remember(const std::string& key, std::string name, std::string_view serviceHost, std::string address,
                  std::uint16_t port, std::string_view version, std::string_view transport,
                  std::string_view bind, std::string_view tlsHost);

    std::map<std::string, Advertisement> records_;
    std::string error_;
    bool visible_ = false;
    struct Provider;
    std::unique_ptr<Provider> provider_;
};
