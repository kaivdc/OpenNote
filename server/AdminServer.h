#pragma once

#include "ServerEndpoint.h"
#include "Socket.h"

#include <functional>
#include <nlohmann/json.hpp>
#include <thread>

class AdminServer {
public:
    bool start(const ServerEndpoint& endpoint, std::function<nlohmann::json()> status, std::string& error);
    void stop();
    ~AdminServer() { stop(); }

private:
    Socket listener_;
    std::jthread worker_;
};
