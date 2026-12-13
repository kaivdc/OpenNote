#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <algorithm>
#include <atomic>
#include <system_error>
#include <windows.h>

inline HANDLE openTemporaryFileNear(const std::filesystem::path& destination, std::filesystem::path& temporary) {
    static std::atomic_uint suffix{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        temporary = destination;
        temporary += L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(suffix++);
        HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) return file;
    }
    return INVALID_HANDLE_VALUE;
}

inline bool writeAtomicFile(const std::filesystem::path& path, std::string_view text, std::string& error) {
    std::filesystem::path temporary;
    HANDLE file = openTemporaryFileNear(path, temporary);
    if (file == INVALID_HANDLE_VALUE) {
        error = std::system_category().message(static_cast<int>(GetLastError()));
        return false;
    }
    DWORD failure = ERROR_SUCCESS;
    while (!text.empty()) {
        DWORD written = 0;
        if (!WriteFile(file, text.data(), static_cast<DWORD>(std::min<std::size_t>(text.size(), MAXDWORD)),
                       &written, nullptr)) {
            failure = GetLastError();
            break;
        }
        if (written == 0) {
            failure = ERROR_WRITE_FAULT;
            break;
        }
        text.remove_prefix(written);
    }
    if (!CloseHandle(file) && failure == ERROR_SUCCESS) failure = GetLastError();
    if (failure == ERROR_SUCCESS) {
        if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        failure = GetLastError();
    }
    DeleteFileW(temporary.c_str());
    error = std::system_category().message(static_cast<int>(failure));
    return false;
}
#else
#include <unistd.h>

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
#endif
