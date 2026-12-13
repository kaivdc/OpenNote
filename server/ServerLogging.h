#ifndef SERVER_LOGGING_H
#define SERVER_LOGGING_H

#include <filesystem>
#include <string>

bool openServerLog(const std::filesystem::path& path);
void logServerMessage(const std::string& level, const std::string& message);

#endif
