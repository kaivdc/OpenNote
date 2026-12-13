#pragma once

#include "ServerEndpoint.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct ServerConfig {
    ServerEndpoint listener{"127.0.0.1"};
    std::optional<ServerEndpoint> advertisedEndpoint;
    std::optional<ServerEndpoint> adminListener;
    std::string discoveryName;
    bool trustedLan = false;
    std::filesystem::path databasePath = "opennote.db";
    std::filesystem::path logPath = "opennote.log";
    std::filesystem::path statusPath;
    std::filesystem::path tlsCertificate;
    std::filesystem::path tlsPrivateKey;
    std::string legacyOwner;
    unsigned sessionSeconds = 8 * 60 * 60;

    std::filesystem::path backupStatusPath() const { return databaseSidecar(".backup.json"); }
    std::filesystem::path instanceLockPath() const { return databaseSidecar(".lock"); }
    std::vector<std::filesystem::path> statePaths() const;
    std::optional<ServerEndpoint> shareEndpoint() const;

private:
    std::filesystem::path databaseSidecar(const char* suffix) const {
        auto path = databasePath;
        path += suffix;
        return path;
    }
};

struct ServerLaunch {
    ServerConfig config;
    std::filesystem::path backupDestination;
    std::string addUser;
    bool help = false;
};

ServerLaunch parseServerLaunch(int argc, char* argv[]);
bool isLoopbackAddress(const std::string& address);
