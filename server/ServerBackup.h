#pragma once

#include "ServerConfig.h"

#include <nlohmann/json.hpp>

bool runServerBackup(const ServerConfig& config, const std::filesystem::path& destination);
nlohmann::json readBackupStatus(const ServerConfig& config);
