#include "ImageLoader.h"

#include <Tactility/StringUtils.h>

#include <jpeg/jpeg.h>
#include <lodepng/lodepng.h>
#include <lvgl/svg.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <cmath>
#include <sys/stat.h>

namespace tt::app::imageviewer {

// SVGs are rasterized at most this many pixels (8 MB as ARGB8888)
constexpr float SVG_MAX_PIXELS = 2'000'000.0f;
// A sharper SVG is only worth rasterizing when it gains this much
constexpr float SVG_SHARPER_FACTOR = 1.25f;

ImageType getImageType(const std::string& path) {
    const auto lower = string::lowercase(path);
    if (lower.ends_with(".png")) return ImageType::Png;
    if (lower.ends_with(".jpg") || lower.ends_with(".jpeg")) return ImageType::Jpeg;
    if (lower.ends_with(".svg")) return ImageType::Svg;
    return ImageType::Unknown;
}

float getFitScale(const Image& image, int maxWidth, int maxHeight) {
    const float scale = std::min(static_cast<float>(maxWidth) / static_cast<float>(image.width), static_cast<float>(maxHeight) / static_cast<float>(image.height));
    return image.type == ImageType::Svg ? scale : std::min(scale, 1.0f);
}

static LoadError toLoadError(error_t error, bool progressive) {
    switch (error) {
        case ERROR_NOT_FOUND:
            return LoadError::NotFound;
        case ERROR_NOT_SUPPORTED:
            return progressive ? LoadError::Progressive : LoadError::UnsupportedType;
        case ERROR_OUT_OF_MEMORY:
            return LoadError::OutOfMemory;
        default:
            return LoadError::Invalid;
    }
}

static LoadError loadJpeg(const std::string& path, int maxWidth, int maxHeight, float zoom, Image& image) {
    JpegInfo info {};
    const error_t infoError = jpeg_get_file_info(path.c_str(), &info);
    if (infoError != ERROR_NONE) {
        return toLoadError(infoError, false);
    }
    if (info.progressive) {
        return LoadError::Progressive;
    }
    image.width = info.width;
    image.height = info.height;

    // The largest divisor that still has the pixels to show the image at this zoom
    const float needed = std::min(1.0f, getFitScale(image, maxWidth, maxHeight) * zoom);
    int scale = JPEG_SCALE_1_8;
    while (scale > JPEG_SCALE_1_1 && needed > 1.0f / static_cast<float>(1 << scale)) {
        scale--;
    }

    // Without the memory for this resolution, a lower one is better than nothing
    error_t error = ERROR_OUT_OF_MEMORY;
    for (; scale <= JPEG_SCALE_1_8 && error == ERROR_OUT_OF_MEMORY; scale++) {
        const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB565, static_cast<JpegScale>(scale) };
        error = jpeg_decode_file(path.c_str(), &config, &image.pixels);
        if (error == ERROR_NONE) {
            image.divisor = 1 << scale;
        }
    }
    if (error != ERROR_NONE) {
        return toLoadError(error, false);
    }

    const auto width = static_cast<uint32_t>(pixel_buffer_get_width(image.pixels));
    const auto height = static_cast<uint32_t>(pixel_buffer_get_height(image.pixels));
    const auto stride = static_cast<uint32_t>(pixel_buffer_get_stride_bytes(image.pixels));
    if (lv_draw_buf_init(&image.wrapper, width, height, LV_COLOR_FORMAT_RGB565, stride, pixel_buffer_get_data(image.pixels), stride * height) != LV_RESULT_OK) {
        return LoadError::Invalid;
    }
    image.drawBuffer = &image.wrapper;
    image.resolution = static_cast<float>(width) / static_cast<float>(image.width);
    return LoadError::None;
}

static LoadError loadPng(const std::string& path, Image& image) {
    unsigned width = 0;
    unsigned height = 0;
    const unsigned error = lodepng_decode32_file(&image.pngData, &width, &height, path.c_str());
    if (error != 0) {
        // 83 is lodepng's allocation error, 78 means the file can't be read
        return error == 83 ? LoadError::OutOfMemory : (error == 78 ? LoadError::NotFound : LoadError::Invalid);
    }

    // lodepng outputs RGBA bytes, LVGL's ARGB8888 is BGRA in memory
    uint8_t* pixel = image.pngData;
    for (size_t i = 0; i < static_cast<size_t>(width) * height; i++, pixel += 4) {
        std::swap(pixel[0], pixel[2]);
    }

    if (lv_draw_buf_init(&image.wrapper, width, height, LV_COLOR_FORMAT_ARGB8888, width * 4, image.pngData, width * height * 4) != LV_RESULT_OK) {
        return LoadError::Invalid;
    }
    image.drawBuffer = &image.wrapper;
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);
    return LoadError::None;
}

static LoadError loadSvg(const std::string& path, int maxWidth, int maxHeight, float zoom, Image& image) {
    float width = static_cast<float>(maxWidth) * zoom;
    float height = static_cast<float>(maxHeight) * zoom;
    const float pixels = width * height;
    if (pixels > SVG_MAX_PIXELS) {
        const float factor = std::sqrt(SVG_MAX_PIXELS / pixels);
        width *= factor;
        height *= factor;
    }

    // Without the memory for this size, a smaller one is better than nothing
    float documentWidth = 0.0f;
    float documentHeight = 0.0f;
    while (image.svgBuffer == nullptr && width >= 16.0f && height >= 16.0f) {
        image.svgBuffer = lvgl_svg_rasterize_file_fit(path.c_str(), static_cast<uint32_t>(width), static_cast<uint32_t>(height), &documentWidth, &documentHeight);
        if (image.svgBuffer == nullptr) {
            // A 1x1 pixel try tells a file that can't be read or parsed from a lack of memory
            if (documentWidth == 0.0f) {
                lv_draw_buf_t* probe = lvgl_svg_rasterize_file_fit(path.c_str(), 1, 1, &documentWidth, &documentHeight);
                if (probe == nullptr) {
                    return LoadError::Invalid;
                }
                lv_draw_buf_destroy(probe);
            }
            width /= 2.0f;
            height /= 2.0f;
        }
    }
    if (image.svgBuffer == nullptr) {
        return LoadError::OutOfMemory;
    }

    image.drawBuffer = image.svgBuffer;
    image.width = std::max(1, static_cast<int>(std::lround(documentWidth)));
    image.height = std::max(1, static_cast<int>(std::lround(documentHeight)));
    image.resolution = static_cast<float>(image.svgBuffer->header.w) / documentWidth;
    return LoadError::None;
}

LoadError loadImage(const std::string& path, int maxWidth, int maxHeight, float zoom, Image** out_image) {
    auto* image = newObject<Image>();
    if (image == nullptr) {
        return LoadError::OutOfMemory;
    }
    image->type = getImageType(path);

    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        deleteObject(image);
        return LoadError::NotFound;
    }
    image->fileSize = static_cast<long>(info.st_size);

    LoadError error;
    switch (image->type) {
        case ImageType::Jpeg:
            error = loadJpeg(path, maxWidth, maxHeight, zoom, *image);
            break;
        case ImageType::Png:
            error = loadPng(path, *image);
            break;
        case ImageType::Svg:
            error = loadSvg(path, maxWidth, maxHeight, zoom, *image);
            break;
        default:
            error = LoadError::UnsupportedType;
            break;
    }

    if (error != LoadError::None) {
        freeImage(image);
        return error;
    }
    *out_image = image;
    return LoadError::None;
}

bool canLoadSharper(const Image& image, int maxWidth, int maxHeight, float zoom) {
    const float needed = getFitScale(image, maxWidth, maxHeight) * zoom;
    switch (image.type) {
        case ImageType::Jpeg:
            return image.divisor > 1 && image.resolution < std::min(1.0f, needed) * 0.99f;
        case ImageType::Svg: {
            const auto pixels = static_cast<float>(image.svgBuffer->header.w) * static_cast<float>(image.svgBuffer->header.h);
            return image.resolution * SVG_SHARPER_FACTOR < needed && pixels * SVG_SHARPER_FACTOR < SVG_MAX_PIXELS;
        }
        default:
            return false;
    }
}

void freeImage(Image* image) {
    if (image == nullptr) {
        return;
    }
    if (image->pixels != nullptr) {
        pixel_buffer_free(image->pixels);
    }
    if (image->pngData != nullptr) {
        lodepng_free(image->pngData);
    }
    if (image->svgBuffer != nullptr) {
        lv_draw_buf_destroy(image->svgBuffer);
    }
    deleteObject(image);
}

} // namespace tt::app::imageviewer
