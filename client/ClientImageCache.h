#ifndef CLIENT_IMAGE_CACHE_H
#define CLIENT_IMAGE_CACHE_H

#include "BoardStructs.h"
#include "CardImage.h"

#ifdef __APPLE__
#include <OpenGL/gl.h>
#else
#include <GL/gl.h>
#endif
#include <future>
#include <string>
#include <unordered_map>

// Owns decoded image data and GPU textures used by card rendering.
class ClientImageCache {
public:
    struct Image {
        GLuint texture = 0;
        int width = 0;
        int height = 0;
        bool loading = false;
        bool failed = false;
    };

    bool initializeUploadIcon(const std::string& path);
    void loadForBoard(const BoardState& board);
    void shutdown();

    const Image* find(const std::string& source) const;
    GLuint uploadIconTexture() const { return uploadIconTexture_; }
    int uploadIconWidth() const { return uploadIconWidth_; }
    int uploadIconHeight() const { return uploadIconHeight_; }

    // Reads only a file selected by the local user.
    static std::string sourceFromDrop(const std::string& source, std::string& error);

private:
    struct LoadResult {
        std::string source;
        CardImage::DecodedImage image;
        std::string error;
    };

    std::unordered_map<std::string, Image> images_;
    std::future<LoadResult> loadTask_;
    std::size_t cachedTextureBytes_ = 0;
    GLuint uploadIconTexture_ = 0;
    int uploadIconWidth_ = 0;
    int uploadIconHeight_ = 0;

    void scheduleLoad(std::string source);
    void processLoadTask();
    GLuint createTexture(const unsigned char* pixels, int width, int height);
};

#endif
