#include "weva/image_decode.h"

#include <climits>
#include <memory>

// The decoder is private to this translation unit. All hosts consume the
// resulting core-owned RGBA bytes, including deferred ImageStore workers.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include <stb_image.h>

namespace weva {

namespace {

// Every scan of a progressive file visits every block of the picture, even
// when it carries no data: one megabyte of ten-byte scans kept a decode worker
// busy for minutes. Encoders write about ten. The marker cannot occur inside
// entropy-coded data, so counting its bytes misses none.
bool has_too_many_scans(const uint8_t* data, size_t size) {
    int scans = 0;
    for (size_t i = 1; i < size; ++i) {
        if (data[i] == 0xDA && data[i - 1] == 0xFF && ++scans > 100) return true;
    }
    return false;
}

} // namespace

DecodedImage decode_jpeg(const uint8_t* data, size_t size) {
    if (!data || size > INT_MAX || size < 3) return {};
    int width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(data, static_cast<int>(size), &width, &height, &channels) ||
        width <= 0 || height <= 0 ||
        static_cast<uint64_t>(width) * height > 64ull * 1024 * 1024 ||
        // Even one flat colour takes a bit for every 8x8 block. The decoder
        // allocates the whole picture on the header's word alone.
        static_cast<uint64_t>(width) * height / 512 > size ||
        has_too_many_scans(data, size)) return {};
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(data, static_cast<int>(size), &width, &height, &channels, 4),
        &stbi_image_free);
    if (!pixels) return {};
    DecodedImage image;
    image.width = width;
    image.height = height;
    image.rgba.assign(pixels.get(), pixels.get() + static_cast<size_t>(width) * height * 4);
    return image;
}

} // namespace weva
