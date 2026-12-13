#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

// Publishes a complete file in one rename. Readers see either the old data or the new data.
inline bool writeAtomicFile(const std::filesystem::path& path, std::string_view text, std::string& error) {
    const auto pattern = path.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int file = mkstemp(temporary.data());
    if (file < 0) {
        error = std::strerror(errno);
        return false;
    }

    int failure = 0;
    while (!text.empty()) {
        const auto count = write(file, text.data(), text.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            failure = count == 0 ? EIO : errno;
            break;
        }
        text.remove_prefix(static_cast<std::size_t>(count));
    }
    if (close(file) < 0 && failure == 0) failure = errno;
    if (failure == 0 && rename(temporary.data(), path.c_str()) == 0) return true;
    if (failure == 0) failure = errno;

    unlink(temporary.data());
    error = std::strerror(failure);
    return false;
}
