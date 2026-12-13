#include "CardImage.h"

#ifdef _WIN32
#define STBI_WINDOWS_UTF8
#endif
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <openssl/evp.h>
#include <vector>

namespace CardImage {
namespace {

constexpr std::string_view Prefix = "data:image/";
constexpr std::string_view Encoding = ";base64,";
constexpr std::string_view Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::size_t MaxEncodedSize = ((MaxFileBytes + 2) / 3) * 4;

bool imageDimensions(std::span<const unsigned char> bytes, int& width, int& height, std::string& error) {
    if (bytes.empty() || bytes.size() > MaxFileBytes) {
        error = "Choose an image up to 6 MiB.";
        return false;
    }

    const int size = static_cast<int>(bytes.size());
    if (!stbi_info_from_memory(bytes.data(), size, &width, &height, nullptr)) {
        error = "The attachment is not a supported image.";
        return false;
    }
    if (width <= 0 || height <= 0 ||
        static_cast<std::size_t>(width) > MaxPixels / static_cast<std::size_t>(height)) {
        error = "The image dimensions exceed the limit.";
        return false;
    }
    return true;
}

DecodedImage decode(std::span<const unsigned char> bytes, std::string& error) {
    DecodedImage image;
    if (!imageDimensions(bytes, image.width, image.height, error)) return {};
    image.pixels.reset(stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()),
                                            &image.width, &image.height, nullptr, 4));
    if (!image.pixels) {
        error = "The image could not be decoded.";
        return {};
    }

    return image;
}

} // namespace

void PixelDeleter::operator()(unsigned char* pixels) const {
    stbi_image_free(pixels);
}

bool isEmbedded(std::string_view source) {
    return source.starts_with(Prefix);
}

DecodedImage decodeEmbedded(std::string_view source, std::string& error) {
    error.clear();
    if (!isEmbedded(source)) {
        error = "Attach a local image file to share it on a board.";
        return {};
    }

    const auto headerEnd = source.find(Encoding);
    const auto type = source.substr(Prefix.size(), headerEnd - Prefix.size());
    constexpr std::array supportedTypes{
        std::string_view{"png"}, std::string_view{"jpeg"}, std::string_view{"jpg"},
        std::string_view{"gif"}, std::string_view{"bmp"}, std::string_view{"x-tga"},
        std::string_view{"webp"}, std::string_view{"x-portable-pixmap"},
        std::string_view{"vnd.adobe.photoshop"}, std::string_view{"hdr"}
    };
    if (headerEnd == std::string_view::npos ||
        std::find(supportedTypes.begin(), supportedTypes.end(), type) == supportedTypes.end()) {
        error = "The attachment has an unsupported image type or encoding.";
        return {};
    }

    const auto encoded = source.substr(headerEnd + Encoding.size());
    if (encoded.empty() || encoded.size() % 4 != 0 || encoded.size() > MaxEncodedSize) {
        error = "The embedded image data is invalid or exceeds 6 MiB.";
        return {};
    }
    const std::size_t padding = encoded.ends_with("==") ? 2 : encoded.ends_with('=') ? 1 : 0;
    if (encoded.substr(0, encoded.size() - padding).find_first_not_of(Alphabet) != std::string_view::npos) {
        error = "The embedded image data is invalid.";
        return {};
    }

    std::vector<unsigned char> bytes((encoded.size() / 4) * 3);
    const int decodedSize = EVP_DecodeBlock(bytes.data(),
                                            reinterpret_cast<const unsigned char*>(encoded.data()),
                                            static_cast<int>(encoded.size()));
    if (decodedSize <= static_cast<int>(padding)) {
        error = "The embedded image data is invalid.";
        return {};
    }
    bytes.resize(static_cast<std::size_t>(decodedSize) - padding);
    return decode(bytes, error);
}

std::string embed(std::span<const unsigned char> bytes, std::string_view extension, std::string& error) {
    error.clear();
    int width = 0;
    int height = 0;
    if (!imageDimensions(bytes, width, height, error)) return {};

    std::string_view type = "png";
    if (extension == ".jpg" || extension == ".jpeg") type = "jpeg";
    else if (extension == ".gif") type = "gif";
    else if (extension == ".bmp") type = "bmp";
    else if (extension == ".tga") type = "x-tga";
    else if (extension == ".psd") type = "vnd.adobe.photoshop";
    else if (extension == ".hdr") type = "hdr";
    else if (extension == ".ppm" || extension == ".pgm") type = "x-portable-pixmap";

    std::string encoded(((bytes.size() + 2) / 3) * 4 + 1, '\0');
    const int length = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()),
                                      bytes.data(), static_cast<int>(bytes.size()));
    encoded.resize(static_cast<std::size_t>(length));
    return std::string(Prefix) + std::string(type) + std::string(Encoding) + encoded;
}

} // namespace CardImage
