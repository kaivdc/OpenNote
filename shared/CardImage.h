#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace CardImage {

inline constexpr std::size_t MaxFileBytes = 6 * 1024 * 1024;
inline constexpr std::size_t MaxPixels = 64 * 1024 * 1024;

struct PixelDeleter {
    void operator()(unsigned char* pixels) const;
};

struct DecodedImage {
    std::unique_ptr<unsigned char, PixelDeleter> pixels;
    int width = 0;
    int height = 0;
};

bool isEmbedded(std::string_view source);
DecodedImage decodeEmbedded(std::string_view source, std::string& error);
std::string embed(std::span<const unsigned char> bytes, std::string_view extension, std::string& error);

} // namespace CardImage
