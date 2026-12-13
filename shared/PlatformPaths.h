#pragma once

#include <filesystem>
#include <string>
#include <string_view>

inline std::filesystem::path pathFromUtf8(std::string_view value) {
#ifdef _WIN32
    return std::filesystem::path(std::u8string(value.begin(), value.end()));
#else
    return std::filesystem::path(value);
#endif
}

inline std::string pathToUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}
