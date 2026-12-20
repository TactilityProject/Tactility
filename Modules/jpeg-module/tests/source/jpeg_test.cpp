#include "doctest.h"

#include <jpeg/jpeg.h>
#include <tactility/memory.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

static std::vector<uint8_t> readFile(const char* name) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", JPEG_TEST_DATA, name);
    std::vector<uint8_t> data;
    FILE* file = fopen(path, "rb");
    REQUIRE(file != nullptr);
    uint8_t buffer[512];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        data.insert(data.end(), buffer, buffer + count);
    }
    fclose(file);
    return data;
}

static void filePath(const char* name, char* path, size_t size) {
    snprintf(path, size, "%s/%s", JPEG_TEST_DATA, name);
}

static bool isNear(int actual, int expected, int tolerance) {
    return std::abs(actual - expected) <= tolerance;
}

static const uint8_t* pixelAt(PixelBuffer* buffer, int x, int y, size_t bytesPerPixel) {
    return static_cast<const uint8_t*>(pixel_buffer_get_row(buffer, y)) + x * bytesPerPixel;
}

TEST_CASE("jpeg_get_info reads the size and type") {
    auto color = readFile("color_37x23.jpg");
    JpegInfo info = {};
    CHECK_EQ(jpeg_get_info(color.data(), color.size(), &info), ERROR_NONE);
    CHECK_EQ(info.width, 37);
    CHECK_EQ(info.height, 23);
    CHECK_FALSE(info.progressive);

    auto progressive = readFile("progressive_32x32.jpg");
    CHECK_EQ(jpeg_get_info(progressive.data(), progressive.size(), &info), ERROR_NONE);
    CHECK_EQ(info.width, 32);
    CHECK(info.progressive);
}

TEST_CASE("jpeg_get_info rejects invalid data") {
    const uint8_t garbage[] = { 0x12, 0x34, 0x56, 0x78 };
    JpegInfo info = {};
    CHECK_EQ(jpeg_get_info(garbage, sizeof(garbage), &info), ERROR_INVALID_ARGUMENT);

    auto color = readFile("color_37x23.jpg");
    CHECK_EQ(jpeg_get_info(color.data(), 20, &info), ERROR_INVALID_ARGUMENT);
}

static size_t findMarker(const std::vector<uint8_t>& data, uint8_t marker) {
    for (size_t i = 0; i + 1 < data.size(); i++) {
        if (data[i] == 0xFF && data[i + 1] == marker) {
            return i;
        }
    }
    FAIL("Marker not found");
    return 0;
}

TEST_CASE("jpeg_get_info rejects an incomplete frame header") {
    auto color = readFile("color_37x23.jpg");
    // Marker (2), length (2), frame fields (6) and the first of three component descriptors (3)
    const size_t end = findMarker(color, 0xC0) + 2 + 2 + 6 + 3;
    JpegInfo info = {};
    CHECK_EQ(jpeg_get_info(color.data(), end, &info), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("jpeg_decode accepts fill bytes before a marker") {
    auto color = readFile("color_37x23.jpg");
    const size_t sof = findMarker(color, 0xC0);
    color.insert(color.begin() + static_cast<long>(sof), 0xFF);
    const JpegDecodeConfig config = { .format = DISPLAY_COLOR_FORMAT_RGB888, .scale = JPEG_SCALE_1_1 };
    PixelBuffer* buffer = nullptr;
    REQUIRE_EQ(jpeg_decode(color.data(), color.size(), &config, &buffer), ERROR_NONE);
    CHECK_EQ(pixel_buffer_get_width(buffer), 37);
    CHECK_EQ(pixel_buffer_get_height(buffer), 23);
    pixel_buffer_free(buffer);
}

TEST_CASE("jpeg_get_file_info reads a file") {
    char path[256];
    filePath("gray_16x16.jpg", path, sizeof(path));
    JpegInfo info = {};
    CHECK_EQ(jpeg_get_file_info(path, &info), ERROR_NONE);
    CHECK_EQ(info.width, 16);
    CHECK_EQ(info.height, 16);
    CHECK_EQ(jpeg_get_file_info("/nonexistent/file.jpg", &info), ERROR_NOT_FOUND);
}

TEST_CASE("jpeg_decode decodes to RGB888") {
    auto data = readFile("color_37x23.jpg");
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB888, JPEG_SCALE_1_1 };
    PixelBuffer* buffer = nullptr;
    REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
    CHECK_EQ(pixel_buffer_get_width(buffer), 37);
    CHECK_EQ(pixel_buffer_get_height(buffer), 23);
    CHECK_EQ(pixel_buffer_get_format(buffer), DISPLAY_COLOR_FORMAT_RGB888);

    const uint8_t* red = pixelAt(buffer, 4, 10, 3);
    CHECK(isNear(red[0], 255, 8));
    CHECK(isNear(red[1], 0, 8));
    CHECK(isNear(red[2], 0, 8));

    const uint8_t* blue = pixelAt(buffer, 30, 10, 3);
    CHECK(isNear(blue[0], 0, 8));
    CHECK(isNear(blue[1], 0, 8));
    CHECK(isNear(blue[2], 255, 8));
    pixel_buffer_free(buffer);
}

TEST_CASE("jpeg_decode converts to the RGB565 formats") {
    auto data = readFile("color_37x23.jpg");
    PixelBuffer* buffer = nullptr;

    JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB565, JPEG_SCALE_1_1 };
    REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
    uint16_t value = *reinterpret_cast<const uint16_t*>(pixelAt(buffer, 4, 10, 2));
    CHECK(isNear(value >> 11, 31, 1));
    CHECK(isNear(value & 0x1F, 0, 1));
    pixel_buffer_free(buffer);

    config.format = DISPLAY_COLOR_FORMAT_BGR565;
    REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
    value = *reinterpret_cast<const uint16_t*>(pixelAt(buffer, 4, 10, 2));
    CHECK(isNear(value >> 11, 0, 1));
    CHECK(isNear(value & 0x1F, 31, 1));
    pixel_buffer_free(buffer);

    config.format = DISPLAY_COLOR_FORMAT_RGB565_SWAPPED;
    REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
    const uint8_t* bytes = pixelAt(buffer, 4, 10, 2);
    // Big endian: the red bits are in the first byte
    CHECK(isNear(bytes[0] >> 3, 31, 1));
    pixel_buffer_free(buffer);
}

TEST_CASE("jpeg_decode decodes grayscale") {
    auto data = readFile("gray_16x16.jpg");
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_GRAYSCALE8, JPEG_SCALE_1_1 };
    PixelBuffer* buffer = nullptr;
    REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
    CHECK(isNear(*pixelAt(buffer, 8, 8, 1), 128, 4));
    pixel_buffer_free(buffer);
}

TEST_CASE("jpeg_decode scales down") {
    auto data = readFile("color_37x23.jpg");
    const int expected[][2] = { { 37, 23 }, { 18, 11 }, { 9, 5 }, { 4, 2 } };
    for (int scale = JPEG_SCALE_1_1; scale <= JPEG_SCALE_1_8; scale++) {
        const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB888, static_cast<JpegScale>(scale) };
        PixelBuffer* buffer = nullptr;
        REQUIRE_EQ(jpeg_decode(data.data(), data.size(), &config, &buffer), ERROR_NONE);
        CHECK_EQ(pixel_buffer_get_width(buffer), expected[scale][0]);
        CHECK_EQ(pixel_buffer_get_height(buffer), expected[scale][1]);
        const uint8_t* red = pixelAt(buffer, 0, 0, 3);
        CHECK(isNear(red[0], 255, 8));
        pixel_buffer_free(buffer);
    }
}

TEST_CASE("jpeg_decode rejects unsupported images and formats") {
    PixelBuffer* buffer = nullptr;
    auto progressive = readFile("progressive_32x32.jpg");
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB565, JPEG_SCALE_1_1 };
    CHECK_EQ(jpeg_decode(progressive.data(), progressive.size(), &config, &buffer), ERROR_NOT_SUPPORTED);

    auto color = readFile("color_37x23.jpg");
    const JpegDecodeConfig monochrome = { DISPLAY_COLOR_FORMAT_MONOCHROME, JPEG_SCALE_1_1 };
    CHECK_EQ(jpeg_decode(color.data(), color.size(), &monochrome, &buffer), ERROR_NOT_SUPPORTED);

    // Truncated data
    CHECK_NE(jpeg_decode(color.data(), color.size() / 2, &config, &buffer), ERROR_NONE);
    CHECK_EQ(buffer, nullptr);
}

TEST_CASE("jpeg_decode_file decodes a file") {
    char path[256];
    filePath("color_37x23.jpg", path, sizeof(path));
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB888, JPEG_SCALE_1_2 };
    PixelBuffer* buffer = nullptr;
    REQUIRE_EQ(jpeg_decode_file(path, &config, &buffer), ERROR_NONE);
    CHECK_EQ(pixel_buffer_get_width(buffer), 18);
    pixel_buffer_free(buffer);
    CHECK_EQ(jpeg_decode_file("/nonexistent/file.jpg", &config, &buffer), ERROR_NOT_FOUND);
}

struct Coverage {
    int width;
    int height;
    std::vector<int> hits;
    int blocks = 0;
    int stopAfter = -1;
};

static bool countBlock(const JpegBlock* block, void* context) {
    auto* coverage = static_cast<Coverage*>(context);
    for (int y = block->y; y < block->y + block->height; y++) {
        for (int x = block->x; x < block->x + block->width; x++) {
            if (x < coverage->width && y < coverage->height) {
                coverage->hits[y * coverage->width + x]++;
            } else {
                coverage->hits.push_back(-1000); // Out of bounds
            }
        }
    }
    coverage->blocks++;
    return coverage->stopAfter < 0 || coverage->blocks < coverage->stopAfter;
}

TEST_CASE("jpeg_decode_blocks covers the image exactly once") {
    auto data = readFile("color_37x23.jpg");
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB565, JPEG_SCALE_1_1 };
    Coverage coverage { 37, 23, std::vector<int>(37 * 23, 0) };
    REQUIRE_EQ(jpeg_decode_blocks(data.data(), data.size(), &config, countBlock, &coverage), ERROR_NONE);
    CHECK_EQ(coverage.hits.size(), 37 * 23);
    for (int hit : coverage.hits) {
        CHECK_EQ(hit, 1);
    }
}

TEST_CASE("jpeg_decode_file_blocks stops when the callback returns false") {
    char path[256];
    filePath("color_37x23.jpg", path, sizeof(path));
    const JpegDecodeConfig config = { DISPLAY_COLOR_FORMAT_RGB565, JPEG_SCALE_1_1 };
    Coverage coverage { 37, 23, std::vector<int>(37 * 23, 0) };
    coverage.stopAfter = 2;
    CHECK_EQ(jpeg_decode_file_blocks(path, &config, countBlock, &coverage), ERROR_INVALID_STATE);
    CHECK_EQ(coverage.blocks, 2);
}

TEST_CASE("pixel_buffer_adopt frees the data with pixel_buffer_free") {
    void* data = memory_alloc(64);
    PixelBuffer* buffer = pixel_buffer_adopt(data, DISPLAY_COLOR_FORMAT_RGB565, 4, 4, 16);
    REQUIRE(buffer != nullptr);
    CHECK_EQ(pixel_buffer_get_stride_bytes(buffer), 16);
    CHECK_EQ(pixel_buffer_get_data(buffer), data);
    pixel_buffer_free(buffer);
}
