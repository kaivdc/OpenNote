#ifndef SERVER_LOGGING_H
#define SERVER_LOGGING_H

#include <string>

bool openServerLog(const std::string& path);
void logServerMessage(const std::string& level, const std::string& message);

#endif
