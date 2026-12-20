#include <Tactility/app/boot/BootScreen.h>

#include <Tactility/settings/DisplaySettings.h>

#include <Tactility/lvgl/Fonts.h>

#include <binfont/binfont.h>
#include <graphics/pixel_buffer.h>
#include <jpeg/jpeg.h>
#include <lodepng/lodepng.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/touch.h>
#include <tactility/log.h>
#include <tactility/utf8.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

#include <localisation/tr.h>
#include <lvgl/svg.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>

namespace tt::app::boot {

constexpr auto* TAG = "BootScreen";
constexpr int BAND_HEIGHT = 16;
constexpr uint32_t RIPPLE_DURATION_MS = 1000;
/** How long the muted logo is shown before the ripple starts */
constexpr uint32_t RIPPLE_START_DELAY_MS = 500;
/** How much the crest of the ripple blends the logo towards white, in percent */
constexpr int RIPPLE_PEAK_PERCENT = 75;
/** Colour saturation and brightness of the logo before the ripple reveals it, in percent */
constexpr int MUTED_SATURATION_PERCENT = 30;
constexpr int MUTED_BRIGHTNESS_PERCENT = 45;

namespace {

/** Blends towards white, in percent */
uint32_t brighten(uint32_t value, int percent) {
    return value + (255 - value) * percent / 100;
}

/** Blends the muted and the regular value of a colour channel, with reveal in percent */
uint32_t reveal(uint32_t value, uint32_t luma, int percent) {
    const uint32_t muted = (luma * (100 - MUTED_SATURATION_PERCENT) + value * MUTED_SATURATION_PERCENT) / 100 * MUTED_BRIGHTNESS_PERCENT / 100;
    return (muted * (100 - percent) + value * percent) / 100;
}

/** Decodes UTF-8, with U+FFFD for invalid sequences */
std::u32string decodeUtf8(const std::string& text) {
    std::u32string output;
    const char* position = text.data();
    const char* end = text.data() + text.size();
    while (position < end) {
        uint32_t codepoint;
        utf8_next(&position, end, &codepoint);
        output.push_back(codepoint);
    }
    return output;
}

/** Splits text into lines of at most maxWidth, breaking at spaces where possible */
void wrapLine(const std::u32string& text, int maxWidth, const std::function<int(char32_t)>& getWidth, std::vector<std::u32string>& output) {
    if (text.empty()) {
        output.emplace_back();
        return;
    }
    size_t start = 0;
    while (start < text.size()) {
        int width = 0;
        size_t end = start;
        while (end < text.size() && (end == start || width + getWidth(text[end]) <= maxWidth)) {
            width += getWidth(text[end]);
            end++;
        }
        if (end == text.size()) {
            output.push_back(text.substr(start));
            return;
        }
        const size_t space = text.rfind(U' ', end);
        if (space != std::u32string::npos && space > start) {
            output.push_back(text.substr(start, space - start));
            start = space + 1;
        } else {
            output.push_back(text.substr(start, end - start));
            start = end;
        }
    }
}

uint16_t toRgb565(uint32_t red, uint32_t green, uint32_t blue) {
    return static_cast<uint16_t>(((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3));
}

bool collectReadyDevice(Device* device, void* context) {
    if (device_is_ready(device) && device_get(device) == ERROR_NONE) {
        static_cast<std::vector<Device*>*>(context)->push_back(device);
    }
    return true;
}

std::vector<Device*> getReadyKeyboards() {
    std::vector<Device*> keyboards;
    device_for_each_of_type(&KEYBOARD_TYPE, &keyboards, collectReadyDevice);
    return keyboards;
}

} // namespace

BootLogo decodePngLogo(const uint8_t* data, size_t size) {
    unsigned char* rgba = nullptr;
    unsigned width = 0;
    unsigned height = 0;
    const unsigned error = lodepng_decode32(&rgba, &width, &height, data, size);
    if (error != 0) {
        LOG_E(TAG, "Failed to decode logo: %s", lodepng_error_text(error));
        lodepng_free(rgba);
        return {};
    }
    return { std::shared_ptr<uint8_t>(rgba, lodepng_free), width, height };
}

BootLogo decodeJpegLogo(const uint8_t* data, size_t size) {
    JpegInfo info {};
    if (jpeg_get_info(data, size, &info) != ERROR_NONE || info.width <= 0 || info.height <= 0) {
        LOG_E(TAG, "Failed to decode logo: not a JPEG image");
        return {};
    }
    if (static_cast<size_t>(info.width) > SIZE_MAX / 4 / static_cast<size_t>(info.height)) {
        LOG_E(TAG, "Failed to decode logo: image too large");
        return {};
    }
    BootLogo logo {
        .rgba = std::shared_ptr<uint8_t>(static_cast<uint8_t*>(malloc(static_cast<size_t>(info.width) * info.height * 4)), free),
        .width = static_cast<unsigned>(info.width),
        .height = static_cast<unsigned>(info.height)
    };
    if (logo.rgba == nullptr) {
        LOG_E(TAG, "Failed to decode logo: out of memory");
        return {};
    }
    const JpegDecodeConfig config { .format = DISPLAY_COLOR_FORMAT_RGB888, .scale = JPEG_SCALE_1_1 };
    const auto copy_block = [](const JpegBlock* block, void* context) {
        auto* target = static_cast<BootLogo*>(context);
        // A later frame header can describe a larger image than the first one
        if (block->x < 0 || block->y < 0 || block->width < 0 || block->height < 0 ||
            static_cast<unsigned>(block->x + block->width) > target->width ||
            static_cast<unsigned>(block->y + block->height) > target->height) {
            return false;
        }
        for (int y = 0; y < block->height; y++) {
            const auto* source = static_cast<const uint8_t*>(block->pixels) + y * block->stride_bytes;
            uint8_t* row = target->rgba.get() + (static_cast<size_t>(block->y + y) * target->width + block->x) * 4;
            for (int x = 0; x < block->width; x++) {
                row[x * 4] = source[x * 3];
                row[x * 4 + 1] = source[x * 3 + 1];
                row[x * 4 + 2] = source[x * 3 + 2];
                row[x * 4 + 3] = 255;
            }
        }
        return true;
    };
    const error_t error = jpeg_decode_blocks(data, size, &config, copy_block, &logo);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to decode logo: %s", error_to_string(error));
        return {};
    }
    return logo;
}

BootLogo rasterizeSvgLogo(const BootScreen& screen, const char* data, size_t size, int areaDivisor) {
    struct Room {
        float area;
        float side;
    };
    // The largest side fits the smallest dimension of the display with room for the text, so both orientations show the same size
    const Room room {
        .area = static_cast<float>(screen.getLogicalWidth()) * static_cast<float>(screen.getLogicalHeight()) / static_cast<float>(areaDivisor),
        .side = static_cast<float>(screen.getSmallestDimension()) * 0.6f
    };
    const auto choose_size = [](float documentWidth, float documentHeight, void* context, uint32_t* outWidth, uint32_t* outHeight) {
        const auto* room = static_cast<const Room*>(context);
        const float area_scale = std::sqrt(room->area / (documentWidth * documentHeight));
        const float side_scale = room->side / std::max(documentWidth, documentHeight);
        const float scale = std::max(std::min(area_scale, side_scale), 1.0f / std::max(documentWidth, documentHeight));
        *outWidth = static_cast<uint32_t>(std::lround(documentWidth * scale));
        *outHeight = static_cast<uint32_t>(std::lround(documentHeight * scale));
    };
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t* rgba = lvgl_svg_rasterize_rgba(data, size, choose_size, const_cast<Room*>(&room), &width, &height);
    if (rgba == nullptr) {
        LOG_E(TAG, "Failed to rasterize logo");
        return {};
    }
    return { std::shared_ptr<uint8_t>(rgba, free), width, height };
}

struct BootScreen::Ripple {
    BootLogo logo;
    std::atomic<bool> cancel = false;
    std::atomic<bool> firstFrameDrawn = false;
};

BootScreen::~BootScreen() {
    end();
}

bool BootScreen::startLogoRipple(const BootLogo& bootLogo) {
    stopRipple(true);
    if (target == nullptr || bootLogo.rgba == nullptr) {
        return false;
    }
    // Every frame of the animation would be a visible refresh on these displays, so they show the logo as it is
    if (display_has_capability(display, DISPLAY_CAPABILITY_SLOW_REFRESH) || display_get_color_format(display) == DISPLAY_COLOR_FORMAT_MONOCHROME) {
        show(bootLogo, {});
        return true;
    }

    ripple = new Ripple();
    ripple->logo = bootLogo;
    rippleThread = thread_alloc_full("boot_ripple", 6144, rippleMain, this, tskNO_AFFINITY);
    if (rippleThread == nullptr || thread_start(rippleThread) != ERROR_NONE) {
        if (rippleThread != nullptr) {
            thread_free(rippleThread);
            rippleThread = nullptr;
        }
        delete ripple;
        ripple = nullptr;
        // Without the thread the logo is shown without animation
        show(bootLogo, {});
        return true;
    }
    // The backlight turns on after this returns, so the panel must not show stale content
    while (!ripple->firstFrameDrawn) {
        delay_millis(1);
    }
    return true;
}

int32_t BootScreen::rippleMain(void* context) {
    auto* screen = static_cast<BootScreen*>(context);
    auto& logo = screen->ripple->logo;
    const int height = static_cast<int>(logo.height);
    // Length of the sine wave in rows
    const int wavelength = std::max(8, height / 2);
    // From below the logo to above it, so the wave enters and leaves completely
    const int travel = height + 2 * wavelength;
    constexpr float PI = 3.14159265f;
    std::vector<int> row_gain(height);
    std::vector<int> row_reveal(height);
    auto start = get_millis();
    bool first_frame = true;
    bool last_frame = false;

    while (!last_frame && !screen->ripple->cancel) {
        const auto elapsed = std::min(static_cast<uint32_t>(get_millis() - start), RIPPLE_DURATION_MS);
        last_frame = elapsed >= RIPPLE_DURATION_MS;
        const float front = static_cast<float>(height + wavelength) - static_cast<float>(travel) * elapsed / RIPPLE_DURATION_MS;

        for (int y = 0; y < height; y++) {
            const float distance = (static_cast<float>(y) - front) / wavelength;
            // The rows the wave has passed show their regular colours
            row_reveal[y] = static_cast<int>(std::clamp(0.5f + distance, 0.0f, 1.0f) * 100.0f);
            // One period of a sine, so the crest is a raised cosine
            row_gain[y] = (distance <= -1.0f || distance >= 1.0f) ? 0 : static_cast<int>(0.5f * (1.0f + cosf(PI * distance)) * RIPPLE_PEAK_PERCENT);
        }

        screen->draw(static_cast<int>(logo.width), height, [&logo, &row_gain, &row_reveal](int x, int y, uint16_t& color) {
            const unsigned char* pixel = logo.rgba.get() + (static_cast<size_t>(y) * logo.width + x) * 4;
            const uint32_t alpha = pixel[3];
            if (alpha == 0) {
                return false;
            }
            const uint32_t red = pixel[0];
            const uint32_t green = pixel[1];
            const uint32_t blue = pixel[2];
            const uint32_t luma = (red * 77 + green * 150 + blue * 29) >> 8;
            const int percent = row_reveal[y];
            const int gain = row_gain[y];
            // Blended onto the black background after the effects, so a transparent pixel stays dark
            color = toRgb565(
                brighten(reveal(red, luma, percent), gain) * alpha / 255,
                brighten(reveal(green, luma, percent), gain) * alpha / 255,
                brighten(reveal(blue, luma, percent), gain) * alpha / 255
            );
            return true;
        }, {}, !first_frame, last_frame);
        if (first_frame) {
            screen->ripple->firstFrameDrawn = true;
            const auto hold_start = get_millis();
            while (!screen->ripple->cancel && get_millis() - hold_start < RIPPLE_START_DELAY_MS) {
                delay_millis(10);
            }
            start = get_millis();
        }
        first_frame = false;
    }
    return 0;
}

void BootScreen::stopRipple(bool cancel) {
    if (rippleThread == nullptr) {
        return;
    }
    if (cancel) {
        ripple->cancel = true;
    }
    thread_join(rippleThread, portMAX_DELAY, 10);
    thread_free(rippleThread);
    rippleThread = nullptr;
    delete ripple;
    ripple = nullptr;
}

bool BootScreen::begin() {
    if (device_get_first_by_type(&DISPLAY_TYPE, &display) != ERROR_NONE) {
        LOG_I(TAG, "No display");
        display = nullptr;
        return false;
    }

    panelWidth = display_get_resolution_x(display);
    panelHeight = display_get_resolution_y(display);
    const auto orientation = settings::display::loadOrGetDefault().orientation;
    rotation = static_cast<int>(settings::display::toLvglDisplayRotation(orientation));

    const auto color_format = display_get_color_format(display);
    if (display_get_frame_buffer_count(display) > 0) {
        // Drawing into the hardware frame buffer avoids a copy, and a partial update to a
        // double-buffered panel would flip to a half-drawn frame
        void* frame_buffers[2] = { nullptr, nullptr };
        display_get_frame_buffer(display, 0, &frame_buffers[0]);
        if (display_get_frame_buffer_count(display) > 1) {
            display_get_frame_buffer(display, 1, &frame_buffers[1]);
        }
        if (frame_buffers[0] != nullptr) {
            target = pixel_buffer_wrap(frame_buffers[0], color_format, panelWidth, panelHeight, 0);
            targetIsFrameBuffer = target != nullptr;
        }
        if (target != nullptr && frame_buffers[1] != nullptr) {
            secondFrameBuffer = pixel_buffer_wrap(frame_buffers[1], color_format, panelWidth, panelHeight, 0);
        }
        bandHeight = panelHeight;
    }

    if (target == nullptr) {
        const bool full_frame = color_format == DISPLAY_COLOR_FORMAT_MONOCHROME || display_has_capability(display, DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME);
        bandHeight = full_frame ? panelHeight : std::min(BAND_HEIGHT, panelHeight);
        target = pixel_buffer_create(color_format, panelWidth, bandHeight);
    }

    if (target == nullptr) {
        LOG_E(TAG, "Failed to allocate buffer");
        end();
        return false;
    }

    return true;
}

void BootScreen::end() {
    stopRipple(false);
    if (textFont != nullptr) {
        binfont_close(textFont);
        textFont = nullptr;
    }
    if (languageFont != nullptr) {
        binfont_close(languageFont);
        languageFont = nullptr;
    }
    languageFontLoaded = false;
    pixel_buffer_free(target);
    pixel_buffer_free(secondFrameBuffer);
    target = nullptr;
    secondFrameBuffer = nullptr;
    targetIsFrameBuffer = false;
    if (display != nullptr) {
        device_put(display);
        display = nullptr;
    }
    panelWidth = 0;
    panelHeight = 0;
}

int BootScreen::getSmallestDimension() const {
    return std::min(panelWidth, panelHeight);
}

void BootScreen::show(const BootLogo& logo, const std::vector<std::string>& lines) {
    stopRipple(true);
    if (target == nullptr) {
        return;
    }

    draw(static_cast<int>(logo.width), static_cast<int>(logo.height), [&logo](int x, int y, uint16_t& color) {
        const unsigned char* pixel = logo.rgba.get() + (static_cast<size_t>(y) * logo.width + x) * 4;
        const uint32_t alpha = pixel[3];
        if (alpha == 0) {
            return false;
        }
        // Blended onto the black background
        color = toRgb565(pixel[0] * alpha / 255, pixel[1] * alpha / 255, pixel[2] * alpha / 255);
        return true;
    }, lines);
}

void BootScreen::showQrCode(int moduleCount, const std::function<bool(int x, int y)>& isModuleSet, const std::vector<std::string>& lines) {
    stopRipple(true);
    if (target == nullptr || moduleCount <= 0) {
        return;
    }

    // About 60% of the display, which leaves room for the text
    const int module_size = std::max(1, getSmallestDimension() * 6 / 10 / moduleCount);
    const int size = module_size * moduleCount;
    draw(size, size, [&isModuleSet, module_size](int x, int y, uint16_t& color) {
        if (!isModuleSet(x / module_size, y / module_size)) {
            return false;
        }
        color = 0xFFFF;
        return true;
    }, lines);
}

BinFont* BootScreen::findGlyph(uint32_t codepoint, BinFontGlyph& glyph) const {
    if (textFont != nullptr && binfont_get_glyph(textFont, codepoint, &glyph)) {
        return textFont;
    }
    if (languageFont != nullptr && binfont_get_glyph(languageFont, codepoint, &glyph)) {
        return languageFont;
    }
    return nullptr;
}

void BootScreen::draw(int imageWidth, int imageHeight, const ImagePixel& imagePixel, const std::vector<std::string>& lines, bool keepContent, bool syncSecondFrameBuffer) {
    if (target == nullptr) {
        return;
    }

    // Clearing a frame buffer that is on screen shows a black frame, so a new frame is composed off screen first
    PixelBuffer* composed = nullptr;
    if (targetIsFrameBuffer && !keepContent) {
        composed = pixel_buffer_create(pixel_buffer_get_format(target), panelWidth, panelHeight);
    }
    PixelBuffer* canvas = composed != nullptr ? composed : target;

    // Layout in logical (rotated) coordinates: the image with text below it, centered as a whole
    if (!lines.empty() && textFont == nullptr) {
        textFont = lvgl::loadBootTextFont();
        if (textFont == nullptr) {
            LOG_E(TAG, "Failed to load font, text is not shown");
        }
    }
    BinFontMetrics metrics = {};
    BinFontGlyph reference = {};
    const bool has_font = textFont != nullptr && binfont_get_glyph(textFont, 'M', &reference);
    if (has_font) {
        binfont_get_metrics(textFont, &metrics);
    }
    const auto has_non_ascii = [](const std::string& line) {
        return std::ranges::any_of(line, [](char c) { return static_cast<uint8_t>(c) >= 0x80; });
    };
    if (has_font && !languageFontLoaded && std::ranges::any_of(lines, has_non_ascii)) {
        languageFontLoaded = true;
        languageFont = lvgl::loadLanguageFont();
    }
    if (languageFont != nullptr) {
        BinFontMetrics language_metrics;
        binfont_get_metrics(languageFont, &language_metrics);
        const int descent = std::max(metrics.line_height - metrics.ascent, language_metrics.line_height - language_metrics.ascent);
        metrics.ascent = std::max(metrics.ascent, language_metrics.ascent);
        metrics.line_height = static_cast<uint16_t>(metrics.ascent + descent);
    }
    const int line_height = has_font ? metrics.line_height : 0;
    const int logical_width = logicalWidth();
    const int logical_height = logicalHeight();
    // In 1/16 pixels
    const auto get_advance = [this](char32_t codepoint) {
        BinFontGlyph glyph;
        return findGlyph(codepoint, glyph) != nullptr ? static_cast<int>(glyph.advance_x16) : 0;
    };
    std::vector<std::u32string> wrapped_lines;
    if (has_font) {
        // A margin of the width of an M on both sides
        const int max_width = std::max(1, logical_width - 2 * static_cast<int>((reference.advance_x16 + 8) >> 4)) * 16;
        for (const auto& line : lines) {
            wrapLine(decodeUtf8(line), max_width, get_advance, wrapped_lines);
        }
    }

    struct PlacedGlyph {
        BinFont* font;
        BinFontGlyph glyph;
        int left;
        int top;
    };
    std::vector<PlacedGlyph> placed_glyphs;
    for (size_t line_index = 0; line_index < wrapped_lines.size(); line_index++) {
        const auto& line = wrapped_lines[line_index];
        int line_width = 0;
        for (const char32_t codepoint : line) {
            line_width += get_advance(codepoint);
        }
        const int line_left = static_cast<int>((logical_width - ((line_width + 8) >> 4)) * anchorX);
        const int baseline = static_cast<int>(line_index) * line_height + metrics.ascent;
        int pen = 0;
        for (const char32_t codepoint : line) {
            BinFontGlyph glyph;
            BinFont* font = findGlyph(codepoint, glyph);
            if (font == nullptr) {
                continue;
            }
            if (glyph.width != 0 && glyph.height != 0) {
                placed_glyphs.push_back({ font, glyph, line_left + ((pen + 8) >> 4) + glyph.x, baseline - glyph.y - glyph.height });
            }
            pen += glyph.advance_x16;
        }
    }
    const int text_height = static_cast<int>(wrapped_lines.size()) * line_height;
    const int gap = (imageHeight > 0 && !wrapped_lines.empty()) ? line_height : 0;
    const int content_top = static_cast<int>((logical_height - imageHeight - gap - text_height) * anchorY);
    const int image_left = static_cast<int>((logical_width - imageWidth) * anchorX);
    const int text_top = content_top + imageHeight + gap;

    std::vector<uint8_t> glyph_bitmap;
    for (int band_top = 0; band_top < panelHeight; band_top += bandHeight) {
        const int band_rows = std::min(bandHeight, panelHeight - band_top);
        const int band_end = band_top + band_rows;

        // The part of the image that lands in this band, in image coordinates
        int rows_begin = 0;
        int rows_end = imageHeight;
        int columns_begin = 0;
        int columns_end = imageWidth;
        switch (rotation) {
            case 1:
                columns_begin = panelHeight - image_left - band_end;
                columns_end = panelHeight - image_left - band_top;
                break;
            case 2:
                rows_begin = panelHeight - content_top - band_end;
                rows_end = panelHeight - content_top - band_top;
                break;
            case 3:
                columns_begin = band_top - image_left;
                columns_end = band_end - image_left;
                break;
            default:
                rows_begin = band_top - content_top;
                rows_end = band_end - content_top;
                break;
        }
        rows_begin = std::max(rows_begin, 0);
        rows_end = std::min(rows_end, imageHeight);
        columns_begin = std::max(columns_begin, 0);
        columns_end = std::min(columns_end, imageWidth);
        const bool band_has_image = rows_begin < rows_end && columns_begin < columns_end;

        // A band outside the image is the same black as in the previous frame
        if (keepContent && !targetIsFrameBuffer && wrapped_lines.empty() && !band_has_image) {
            continue;
        }

        if (!(keepContent && targetIsFrameBuffer)) {
            pixel_buffer_clear(canvas);
        }

        // Maps logical coordinates to the physical panel, like lv_display_rotate_area()
        auto plot = [&](int x, int y, uint16_t color, PixelBufferConversion conversion) {
            int physical_x;
            int physical_y;
            switch (rotation) {
                case 1: physical_x = y; physical_y = panelHeight - 1 - x; break;
                case 2: physical_x = panelWidth - 1 - x; physical_y = panelHeight - 1 - y; break;
                case 3: physical_x = panelWidth - 1 - y; physical_y = x; break;
                default: physical_x = x; physical_y = y; break;
            }
            if (physical_y >= band_top && physical_y < band_top + band_rows) {
                pixel_buffer_set_pixel_rgb565(canvas, physical_x, physical_y - band_top, color, conversion);
            }
        };

        for (int y = rows_begin; y < rows_end; y++) {
            for (int x = columns_begin; x < columns_end; x++) {
                uint16_t color;
                if (imagePixel(x, y, color)) {
                    plot(image_left + x, content_top + y, color, PIXEL_BUFFER_CONVERSION_LUMA_THRESHOLD);
                }
            }
        }

        for (const auto& placed : placed_glyphs) {
            const auto& glyph = placed.glyph;
            glyph_bitmap.resize(static_cast<size_t>(glyph.width) * glyph.height);
            if (binfont_get_glyph_bitmap(placed.font, &glyph, glyph_bitmap.data(), glyph.width) != ERROR_NONE) {
                continue;
            }
            for (int row = 0; row < glyph.height; row++) {
                for (int column = 0; column < glyph.width; column++) {
                    const uint8_t alpha = glyph_bitmap[row * glyph.width + column];
                    if (alpha != 0) {
                        // White blended onto the black background
                        plot(placed.left + column, text_top + placed.top + row, toRgb565(alpha, alpha, alpha), PIXEL_BUFFER_CONVERSION_LUMA_THRESHOLD);
                    }
                }
            }
        }

        if (composed != nullptr) {
            pixel_buffer_blit(target, 0, band_top, composed, 0, 0, panelWidth, band_rows, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        }
        pixel_buffer_msync(target, 0, 0, panelWidth, band_rows);
        display_draw_bitmap(display, 0, band_top, panelWidth, band_top + band_rows, pixel_buffer_get_data(target));
    }

    pixel_buffer_free(composed);

    if (secondFrameBuffer != nullptr && syncSecondFrameBuffer) {
        pixel_buffer_blit(secondFrameBuffer, 0, 0, target, 0, 0, panelWidth, panelHeight, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        pixel_buffer_msync(secondFrameBuffer, 0, 0, panelWidth, panelHeight);
    }
}

const char* bootTr(const char* text) {
    // The language and its font don't change during the boot
    static const bool translated = [] {
        if (!lvgl::isLanguageFontNeeded()) {
            return true;
        }
        BinFont* font = lvgl::loadLanguageFont();
        if (font == nullptr) {
            LOG_W(TAG, "Showing English texts, as the font of the language pack isn't available");
            return false;
        }
        binfont_close(font);
        return true;
    }();
    return translated ? tr(text) : text;
}

std::string getInputPrompt(const char* keyPrompt, const char* touchPrompt) {
    auto keyboards = getReadyKeyboards();
    const bool has_keyboard = !keyboards.empty();
    for (auto* keyboard : keyboards) {
        device_put(keyboard);
    }
    if (has_keyboard) {
        return keyPrompt;
    }

    Device* pointer = nullptr;
    if (device_get_first_active_by_type(&TOUCH_TYPE, &pointer) == ERROR_NONE) {
        device_put(pointer);
        return touchPrompt;
    }

    return "";
}

void waitForInput() {
    auto keyboards = getReadyKeyboards();
    // Subscriptions must stay at the same address while subscribed
    auto subscriptions = std::make_unique<KeyboardEventSubscription[]>(keyboards.size());
    for (size_t i = 0; i < keyboards.size(); i++) {
        keyboard_subscribe(keyboards[i], &subscriptions[i]);
    }

    Device* pointer = nullptr;
    if (device_get_first_active_by_type(&TOUCH_TYPE, &pointer) != ERROR_NONE) {
        pointer = nullptr;
    }

    // A touch only counts when it starts after the screen was seen untouched
    bool pointer_released = false;
    bool done = false;
    while (!done) {
        for (size_t i = 0; i < keyboards.size() && !done; i++) {
            // Drivers that implement read_key only deliver events to subscribers when polled
            KeyboardKeyData data;
            while (keyboard_read_key(keyboards[i], &data) == ERROR_NONE && data.key != 0 && data.continue_reading) {}

            while (keyboard_poll(keyboards[i], &subscriptions[i], &data) == ERROR_NONE) {
                if (data.pressed) {
                    done = true;
                }
            }
        }

        if (pointer != nullptr && !done && touch_read_data(pointer, 0) == ERROR_NONE) {
            uint16_t x, y, strength;
            uint8_t point_count = 0;
            const bool touched = touch_get_touched_points(pointer, &x, &y, &strength, &point_count, 1) && point_count > 0;
            if (!touched) {
                pointer_released = true;
            } else if (pointer_released) {
                done = true;
            }
        }

        if (!done) {
            delay_millis(20);
        }
    }

    // A touch controller that isn't reset keeps an unread touch through a restart, and the next boot would take it as a request for the boot menu
    if (pointer != nullptr) {
        uint16_t x, y, strength;
        uint8_t point_count = 0;
        while (touch_read_data(pointer, 0) == ERROR_NONE && touch_get_touched_points(pointer, &x, &y, &strength, &point_count, 1) && point_count > 0) {
            delay_millis(20);
        }
    }

    for (size_t i = 0; i < keyboards.size(); i++) {
        keyboard_unsubscribe(keyboards[i], &subscriptions[i]);
        device_put(keyboards[i]);
    }
    if (pointer != nullptr) {
        device_put(pointer);
    }
}

namespace {

constexpr size_t LONG_PRESS_MS = 800;

std::string getOptionLine(const char* label, bool selected) {
    return selected ? std::string("[ ") + label + " ]" : std::string(label);
}

}

size_t waitForChoice(BootScreen& screen, const BootLogo& logo, const std::vector<std::string>& lines, const std::vector<const char*>& options, size_t initial) {
    auto keyboards = getReadyKeyboards();
    // Subscriptions must stay at the same address while subscribed
    auto subscriptions = std::make_unique<KeyboardEventSubscription[]>(keyboards.size());
    for (size_t i = 0; i < keyboards.size(); i++) {
        keyboard_subscribe(keyboards[i], &subscriptions[i]);
    }

    Device* pointer = nullptr;
    if (device_get_first_active_by_type(&TOUCH_TYPE, &pointer) != ERROR_NONE) {
        pointer = nullptr;
    }

    std::vector<std::string> hints;
    if (!keyboards.empty()) {
        hints.push_back(bootTr(tr_noop("Enter to confirm")));
    }
    if (pointer != nullptr) {
        hints.push_back(bootTr(tr_noop("Tap to select, hold to confirm")));
    }

    size_t selected = initial;
    const auto select_next = [&selected, &options] { selected = (selected + 1) % options.size(); };
    const auto select_previous = [&selected, &options] { selected = (selected + options.size() - 1) % options.size(); };
    bool redraw = true;
    bool confirmed = false;
    // A touch only counts when it starts after the screen was seen untouched
    bool pointer_released = false;
    bool pointer_down = false;
    size_t pointer_down_at = 0;
    while (!confirmed) {
        if (redraw) {
            std::vector<std::string> shown = lines;
            shown.push_back("");
            for (size_t i = 0; i < options.size(); i++) {
                shown.push_back(getOptionLine(options[i], i == selected));
            }
            shown.push_back("");
            shown.insert(shown.end(), hints.begin(), hints.end());
            screen.show(logo, shown);
            redraw = false;
        }

        for (size_t i = 0; i < keyboards.size() && !confirmed; i++) {
            // Drivers that implement read_key only deliver events to subscribers when polled
            KeyboardKeyData data;
            while (keyboard_read_key(keyboards[i], &data) == ERROR_NONE && data.key != 0 && data.continue_reading) {}

            while (!confirmed && keyboard_poll(keyboards[i], &subscriptions[i], &data) == ERROR_NONE) {
                if (!data.pressed) {
                    continue;
                }
                switch (data.key) {
                    case CODEPOINT_ENTER:
                        confirmed = true;
                        break;
                    case CODEPOINT_ARROW_DOWN:
                    case CODEPOINT_ARROW_RIGHT:
                    case CODEPOINT_TAB:
                    case CODEPOINT_FOCUS_NEXT:
                        select_next();
                        redraw = true;
                        break;
                    case CODEPOINT_ARROW_UP:
                    case CODEPOINT_ARROW_LEFT:
                    case CODEPOINT_FOCUS_PREVIOUS:
                        select_previous();
                        redraw = true;
                        break;
                    default:
                        break;
                }
            }
        }

        if (pointer != nullptr && !confirmed && touch_read_data(pointer, 0) == ERROR_NONE) {
            uint16_t x, y, strength;
            uint8_t point_count = 0;
            const bool touched = touch_get_touched_points(pointer, &x, &y, &strength, &point_count, 1) && point_count > 0;
            if (!touched) {
                if (pointer_down) {
                    if (get_millis() - pointer_down_at >= LONG_PRESS_MS) {
                        confirmed = true;
                    } else {
                        // A tap
                        select_next();
                        redraw = true;
                    }
                    pointer_down = false;
                }
                pointer_released = true;
            } else if (pointer_released && !pointer_down) {
                pointer_down = true;
                pointer_down_at = get_millis();
            } else if (pointer_down && get_millis() - pointer_down_at >= LONG_PRESS_MS) {
                confirmed = true;
            }
        }

        if (!confirmed) {
            delay_millis(20);
        }
    }

    for (size_t i = 0; i < keyboards.size(); i++) {
        keyboard_unsubscribe(keyboards[i], &subscriptions[i]);
        device_put(keyboards[i]);
    }
    if (pointer != nullptr) {
        device_put(pointer);
    }
    return selected;
}

BootChoice waitForBootChoice(BootScreen& screen, const BootLogo& logo, const std::vector<std::string>& lines) {
    return waitForChoice(screen, logo, lines, { bootTr(tr_noop("Reboot")), bootTr(tr_noop("Power off")) }, 0) == 0 ? BootChoice::Reboot : BootChoice::PowerOff;
}

struct WatchedKeyboard {
    Device* device = nullptr;
    /** Must stay at the same address while subscribed */
    KeyboardEventSubscription subscription {};
};

struct BootInputWatch::Subscriptions {
    std::vector<std::unique_ptr<WatchedKeyboard>> keyboards;
    Device* pointer = nullptr;
};

/** Devices can start while the boot runs (e.g. a keyboard on a bus that the hotplug poller checks), so this runs on every poll */
static void watchNewDevices(std::vector<std::unique_ptr<WatchedKeyboard>>& keyboards, Device*& pointer) {
    for (auto* keyboard : getReadyKeyboards()) {
        const bool known = std::ranges::any_of(keyboards, [keyboard](const auto& watched) { return watched->device == keyboard; });
        auto watched = known ? nullptr : std::make_unique<WatchedKeyboard>();
        if (watched == nullptr) {
            device_put(keyboard);
            continue;
        }
        watched->device = keyboard;
        keyboard_subscribe(keyboard, &watched->subscription);
        keyboards.push_back(std::move(watched));
    }
    if (pointer == nullptr && device_get_first_active_by_type(&TOUCH_TYPE, &pointer) != ERROR_NONE) {
        pointer = nullptr;
    }
}

void BootInputWatch::start() {
    subscriptions = tt::newObject<Subscriptions>();
    if (subscriptions == nullptr) {
        return;
    }
    watchNewDevices(subscriptions->keyboards, subscriptions->pointer);
    startTime = get_millis();
}

bool BootInputWatch::stop(size_t minimumMs) {
    if (subscriptions == nullptr) {
        return false;
    }
    auto& keyboards = subscriptions->keyboards;
    bool seen = false;
    while (!seen) {
        watchNewDevices(keyboards, subscriptions->pointer);
        for (size_t i = 0; i < keyboards.size() && !seen; i++) {
            // Drivers that implement read_key only deliver events to subscribers when polled
            KeyboardKeyData data;
            while (keyboard_read_key(keyboards[i]->device, &data) == ERROR_NONE && data.key != 0 && data.continue_reading) {}
            while (keyboard_poll(keyboards[i]->device, &keyboards[i]->subscription, &data) == ERROR_NONE) {
                seen = seen || data.pressed;
            }
        }
        if (!seen && subscriptions->pointer != nullptr && touch_read_data(subscriptions->pointer, 0) == ERROR_NONE) {
            uint16_t x, y, strength;
            uint8_t point_count = 0;
            seen = touch_get_touched_points(subscriptions->pointer, &x, &y, &strength, &point_count, 1) && point_count > 0;
        }
        if (seen || get_millis() - startTime >= minimumMs) {
            break;
        }
        delay_millis(20);
    }
    LOG_I(TAG, "Boot menu input %s after %u ms, with %u keyboard(s) and %s", seen ? "seen" : "not seen",
        static_cast<unsigned>(get_millis() - startTime), static_cast<unsigned>(keyboards.size()),
        subscriptions->pointer != nullptr ? "a touch screen" : "no touch screen");

    for (auto& watched : keyboards) {
        keyboard_unsubscribe(watched->device, &watched->subscription);
        device_put(watched->device);
    }
    if (subscriptions->pointer != nullptr) {
        device_put(subscriptions->pointer);
    }
    tt::deleteObject(subscriptions);
    subscriptions = nullptr;
    return seen;
}

BootInputWatch::~BootInputWatch() {
    stop(0);
}

}
