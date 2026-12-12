#pragma once

#include <lvgl.h>

#include <graphics/pixel_buffer.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace tt::app::imageviewer {

enum class ImageType {
    Unknown,
    Png,
    Jpeg,
    Svg,
};

enum class LoadError {
    None,
    NotFound,
    Progressive,
    UnsupportedType,
    OutOfMemory,
    Invalid,
};

/**
 * A decoded image. The draw buffer can have a lower resolution than the image itself: `resolution` is the
 * number of buffer pixels per image pixel.
 */
struct Image {
    ImageType type = ImageType::Unknown;
    /** The size of the image in pixels, as stored in the file */
    int width = 0;
    int height = 0;
    /** Buffer pixels per image pixel */
    float resolution = 1.0f;
    /** The JPEG scale divisor, 1 for other types */
    int divisor = 1;
    long fileSize = 0;
    /** What LVGL shows: points to `wrapper` or `svgBuffer` */
    lv_draw_buf_t* drawBuffer = nullptr;

    lv_draw_buf_t wrapper {};
    PixelBuffer* pixels = nullptr;
    uint8_t* pngData = nullptr;
    lv_draw_buf_t* svgBuffer = nullptr;
};

ImageType getImageType(const std::string& path);

/**
 * Decodes an image with enough pixels to show it at `zoom` times the size that fits in maxWidth x maxHeight.
 * Reads the file, so it must not be called on the LVGL thread.
 * @param[out] out_image set to a new image on success, release it with freeImage()
 */
LoadError loadImage(const std::string& path, int maxWidth, int maxHeight, float zoom, Image** out_image);

/** The scale at which the image fits in maxWidth x maxHeight. Raster images are not enlarged. */
float getFitScale(const Image& image, int maxWidth, int maxHeight);

/** True when loadImage() with this zoom gives the image more pixels than it has */
bool canLoadSharper(const Image& image, int maxWidth, int maxHeight, float zoom);

/** Releases an image. Call lv_image_cache_drop() for its draw buffer first, under the LVGL lock. */
void freeImage(Image* image);

} // namespace tt::app::imageviewer
