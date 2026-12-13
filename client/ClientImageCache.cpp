#include "ClientImageCache.h"
#include "PlatformPaths.h"

#include "stb_image.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unordered_set>
#include <vector>

namespace {
constexpr std::size_t MaxTextureBytes = CardImage::MaxPixels * 4;
// The Windows OpenGL 1.1 header does not define this OpenGL 1.2 texture mode.
constexpr GLint ClampToEdge = 0x812F;

std::size_t textureBytes(int width, int height) {
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
}
} // namespace

bool ClientImageCache::initializeUploadIcon(const std::string& path) {
    CardImage::DecodedImage icon;
    icon.pixels.reset(stbi_load(path.c_str(), &icon.width, &icon.height, nullptr, 4));
    if (!icon.pixels) {
        std::cerr << "[WARNING] Could not load " << path << ": " << stbi_failure_reason() << '\n';
        return false;
    }
    uploadIconWidth_ = icon.width;
    uploadIconHeight_ = icon.height;
    uploadIconTexture_ = createTexture(icon.pixels.get(), icon.width, icon.height);
    return uploadIconTexture_ != 0;
}

void ClientImageCache::loadForBoard(const BoardState& board) {
    std::unordered_set<std::string_view> usedSources;
    for (const auto& [id, card] : board.cards) {
        if (CardImage::isEmbedded(card.mediaURL)) usedSources.insert(card.mediaURL);
    }
    for (auto it = images_.begin(); it != images_.end();) {
        if (usedSources.contains(it->first)) {
            ++it;
            continue;
        }
        if (it->second.texture != 0) {
            glDeleteTextures(1, &it->second.texture);
            cachedTextureBytes_ -= textureBytes(it->second.width, it->second.height);
        }
        it = images_.erase(it);
    }

    processLoadTask();
    if (loadTask_.valid()) return;
    for (const auto& [id, card] : board.cards) {
        if (CardImage::isEmbedded(card.mediaURL) && !images_.contains(card.mediaURL)) {
            scheduleLoad(card.mediaURL);
            break;
        }
    }
}

void ClientImageCache::shutdown() {
    if (loadTask_.valid()) loadTask_.wait();
    for (auto& [source, image] : images_) {
        if (image.texture != 0) glDeleteTextures(1, &image.texture);
    }
    images_.clear();
    cachedTextureBytes_ = 0;

    if (uploadIconTexture_ != 0) glDeleteTextures(1, &uploadIconTexture_);
    uploadIconTexture_ = 0;
    uploadIconWidth_ = 0;
    uploadIconHeight_ = 0;
}

const ClientImageCache::Image* ClientImageCache::find(const std::string& source) const {
    auto it = images_.find(source);
    return it == images_.end() ? nullptr : &it->second;
}

std::string ClientImageCache::sourceFromDrop(const std::string& source, std::string& error) {
    const auto path = pathFromUtf8(source);
    std::error_code statusError;
    if (!std::filesystem::is_regular_file(path, statusError)) {
        error = "Drop a local image file onto the card.";
        return {};
    }
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file ? file.tellg() : std::streampos(-1);
    if (length <= 0 || length > static_cast<std::streamoff>(CardImage::MaxFileBytes)) {
        error = "Choose a readable image up to 6 MiB.";
        return {};
    }

    std::vector<unsigned char> bytes(static_cast<std::size_t>(length));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), length)) {
        error = "The image file could not be read.";
        return {};
    }

    std::string extension = pathToUtf8(path.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    return CardImage::embed(bytes, extension, error);
}

void ClientImageCache::scheduleLoad(std::string source) {
    Image& image = images_[source];
    image.loading = true;
    try {
        loadTask_ = std::async(std::launch::async, [source = std::move(source)]() mutable {
            LoadResult result;
            result.source = std::move(source);
            try {
                result.image = CardImage::decodeEmbedded(result.source, result.error);
            } catch (const std::exception& error) {
                result.error = error.what();
            }
            return result;
        });
    } catch (const std::exception& error) {
        image.loading = false;
        image.failed = true;
        std::cerr << "[WARNING] Could not start image loader: " << error.what() << '\n';
    }
}

void ClientImageCache::processLoadTask() {
    if (!loadTask_.valid() || loadTask_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }

    LoadResult result = loadTask_.get();
    auto it = images_.find(result.source);
    if (it == images_.end()) return;

    Image& image = it->second;
    image.loading = false;
    const std::size_t bytes = textureBytes(result.image.width, result.image.height);
    if (result.image.pixels && bytes <= MaxTextureBytes - cachedTextureBytes_) {
        image.texture = createTexture(result.image.pixels.get(), result.image.width, result.image.height);
        if (image.texture != 0) {
            image.width = result.image.width;
            image.height = result.image.height;
            cachedTextureBytes_ += bytes;
        }
    }
    image.failed = image.texture == 0;
    if (!result.error.empty()) std::cerr << "[WARNING] Could not load card image: " << result.error << '\n';
}

GLuint ClientImageCache::createTexture(const unsigned char* pixels, int width, int height) {
    GLint maxDimension = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxDimension);
    if (!pixels || width <= 0 || height <= 0 || width > maxDimension || height > maxDimension) return 0;

    GLint previousTexture = 0;
    GLint previousUnpackAlignment = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousUnpackAlignment);

    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ClampToEdge);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, ClampToEdge);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_UNPACK_ALIGNMENT, previousUnpackAlignment);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
    return texture;
}
