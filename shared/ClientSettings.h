#pragma once
#include "AtomicFile.h"
#include "ServerEndpoint.h"
#include <algorithm>
#include <string>
#include <fstream>
#include <iostream>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include <vector>

#ifdef _WIN32
#include <shlobj.h>
#endif

using json = nlohmann::json;

struct Settings {
    std::string clientName = "User";
    std::array<uint8_t, 4> selectionColor = {255, 128, 64, 255};
    std::vector<ServerEndpoint> recentServers;

    // Default Card Dimensions
    float defaultCardWidth = 250.0f;
    float defaultCardHeight = 250.0f;

    // Default Connector width
    float defaultConnectorThickness = 10.0f;

    static std::filesystem::path directory() {
#ifdef _WIN32
        if (const auto* dir = _wgetenv(L"OPENNOTE_CONFIG_DIR"); dir && *dir) return std::filesystem::path(dir);
        PWSTR folder = nullptr;
        const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder);
        if (FAILED(result)) throw std::runtime_error("Could not locate the Windows OpenNote settings directory.");
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(folder, CoTaskMemFree);
        return std::filesystem::path(owned.get()) / "OpenNote";
#else
        const char* dir = std::getenv("OPENNOTE_CONFIG_DIR");
        return dir && *dir ? std::filesystem::path(dir) : std::filesystem::path{};
#endif
    }

    void rememberServer(const ServerEndpoint& endpoint) {
        std::erase(recentServers, endpoint);
        recentServers.insert(recentServers.begin(), endpoint);
        if (recentServers.size() > RecentServerLimit) recentServers.resize(RecentServerLimit);
    }

    bool saveToFile(const std::filesystem::path& filepath = directory() / "settings.json") const {
        try {
            json j;
            j["defaultCardWidth"] = defaultCardWidth;
            j["defaultCardHeight"] = defaultCardHeight;
            j["defaultConnectorThickness"] = defaultConnectorThickness;
            j["clientName"] = clientName;
            j["selectionColor"] = selectionColor;
            j["recentServers"] = json::array();
            for (const auto& endpoint : recentServers) {
                j["recentServers"].push_back({{"host", endpoint.host}, {"port", endpoint.port}, {"tls", endpoint.tls}});
            }

            if (filepath.has_parent_path()) std::filesystem::create_directories(filepath.parent_path());
            std::string error;
            if (writeAtomicFile(filepath, j.dump(4) + "\n", error)) return true;
            std::cerr << "[ERROR] : Could not write " << filepath << ": " << error << '\n';
            return false;
        } catch (const std::exception& e) {
            std::cerr << "[ERROR] : Exception while saving settings: " << e.what() << "\n";
            return false;
        }
    }

    // Load settings from file, fallbac to default if no file exists
    bool loadFromFile(const std::filesystem::path& filepath = directory() / "settings.json") {
        std::ifstream file(filepath);
        if (!file.is_open()) {
            std::cout << "[INFO] : No settings file found. Generating default settings.json...\n";
            // Create default file if doesn't exist
            saveToFile(filepath);
            return false;
        }

        try {
            json j;
            file >> j;

            // Safe parsing with fallback to existing defaults if a key is missing
            if (j.contains("defaultCardWidth")) j["defaultCardWidth"].get_to(defaultCardWidth);
            if (j.contains("defaultCardHeight")) j["defaultCardHeight"].get_to(defaultCardHeight);
            if (j.contains("defaultConnectorThickness")) j["defaultConnectorThickness"].get_to(defaultConnectorThickness);
            if (j.contains("clientName") && j["clientName"].is_string()) {
                clientName = j["clientName"].get<std::string>();
            }
            if (j.contains("selectionColor") && j["selectionColor"].is_array() &&
                j["selectionColor"].size() == selectionColor.size()) {
                selectionColor = j["selectionColor"].get<std::array<uint8_t, 4>>();
            }
            recentServers.clear();
            if (j.contains("recentServers") && j["recentServers"].is_array()) {
                for (const auto& item : j["recentServers"]) {
                    if (recentServers.size() == RecentServerLimit) break;
                    if (!item.is_object() || !item.contains("host") || !item["host"].is_string() ||
                        !item.contains("port") || !item["port"].is_number_unsigned()) {
                        continue;
                    }
                    const auto port = item["port"].get<std::uint64_t>();
                    const auto host = item["host"].get<std::string>();
                    if (!validServerHost(host) || port == 0 || port > 65535) continue;
                    const bool tls = item.contains("tls") && item["tls"].is_boolean() && item["tls"].get<bool>();
                    const ServerEndpoint endpoint{host, static_cast<std::uint16_t>(port), tls};
                    if (std::find(recentServers.begin(), recentServers.end(), endpoint) == recentServers.end()) {
                        recentServers.push_back(endpoint);
                    }
                }
            }

            return true;
        } catch (const std::exception& e) {
            std::cerr << "[ERROR] : Failed to parse settings.json: " << e.what() << ". Using defaults.\n";
            return false;
        }
    }

private:
    static constexpr std::size_t RecentServerLimit = 8;
};
