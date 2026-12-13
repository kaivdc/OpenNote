#pragma once

#include "ServerEndpoint.h"

#include <functional>
#include <nlohmann/json.hpp>
#include <thread>

class AdminServer {
public:
    bool start(const ServerEndpoint& endpoint, std::function<nlohmann::json()> status, std::string& error);
    void stop();
    ~AdminServer() { stop(); }

private:
    int listener_ = -1;
    std::jthread worker_;
};
