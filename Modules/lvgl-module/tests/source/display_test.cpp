#include "doctest.h"

#include <lvgl.h>
#include <lvgl/devices/display.h>
#include <lvgl/devices/display_private.h>
#include <lvgl/theme_private.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>

#include <cstring>
#include <vector>

// The themes need all widget classes of the module, and the display only needs to have a theme
extern "C" lv_theme_t* lvgl_theme_init_for_display(lv_display_t*, bool, bool) {
    return nullptr;
}

namespace {

constexpr uint16_t MAX_SIZE = 64;

// 20 rows: the last band of rows is shorter than 8
uint16_t width = 64;
uint16_t height = 20;
size_t stride() { return (width + 7) / 8; }

struct DrawCall {
    int32_t x_start;
    int32_t y_start;
    int32_t x_end;
    int32_t y_end;
};

struct FakePanel {
    uint8_t pixels[MAX_SIZE / 8 * MAX_SIZE];
    std::vector<DrawCall> calls;
};

FakePanel panel {};

error_t fakeDrawBitmap(Device*, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    panel.calls.push_back({ x_start, y_start, x_end, y_end });
    const auto* source = static_cast<const uint8_t*>(color_data);
    const size_t source_stride = (x_end - x_start + 7) / 8;
    for (int32_t y = y_start; y < y_end; y++) {
        for (int32_t x = x_start; x < x_end; x++) {
            const int32_t col = x - x_start;
            const bool white = source[(y - y_start) * source_stride + col / 8] & (0x80 >> (col % 8));
            uint8_t& byte = panel.pixels[y * stride() + x / 8];
            if (white) {
                byte |= 0x80 >> (x % 8);
            } else {
                byte &= ~(0x80 >> (x % 8));
            }
        }
    }
    return ERROR_NONE;
}

bool isWhite(int32_t x, int32_t y) {
    return panel.pixels[y * stride() + x / 8] & (0x80 >> (x % 8));
}

DisplayColorFormat fakeGetColorFormat(Device*) { return DISPLAY_COLOR_FORMAT_MONOCHROME; }
uint16_t fakeGetResolutionX(Device*) { return width; }
uint16_t fakeGetResolutionY(Device*) { return height; }

const DisplayApi fakeDisplayApi = {
    .capabilities = 0,
    .reset = nullptr,
    .init = nullptr,
    .draw_bitmap = fakeDrawBitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = nullptr,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = nullptr,
    .get_mirror_y = nullptr,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = nullptr,
    .disp_on_off = nullptr,
    .disp_sleep = nullptr,
    .get_color_format = fakeGetColorFormat,
    .get_resolution_x = fakeGetResolutionX,
    .get_resolution_y = fakeGetResolutionY,
    .get_frame_buffer = nullptr,
    .get_frame_buffer_count = nullptr,
    .get_backlight = nullptr,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

Driver fakeDisplayDriver = {
    .name = "fake_display_driver",
    .compatible = (const char*[]) { "display_test,fake_mono", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fakeDisplayApi,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr,
};

Device fakeDisplayDevice {
    .name = "fake_display_device",
    .config = nullptr,
    .parent = nullptr,
};

struct Fixture {
    lv_display_t* display = nullptr;
    lv_obj_t* rect = nullptr;

    explicit Fixture(bool sw_rotate = false, uint16_t panel_width = 64, uint16_t panel_height = 20) {
        panel = {};
        width = panel_width;
        height = panel_height;
        lv_init();
        REQUIRE_EQ(driver_construct_add(&fakeDisplayDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&fakeDisplayDevice, "display_test,fake_mono"), ERROR_NONE);
        // 5 rows, so the buffer holds 8 rows and areas are split into chunks
        const LvglDisplayConfig config = {
            .buffer_height = 5,
            .double_buffer = false,
            .sw_rotate = sw_rotate,
            .swap_bytes = false,
            .force_full_frame = false,
            .prefer_external_ram = false,
        };
        REQUIRE_EQ(lvgl_display_add(&fakeDisplayDevice, &config, &display), ERROR_NONE);

        lv_obj_t* screen = lv_display_get_screen_active(display);
        lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
        rect = lv_obj_create(screen);
        lv_obj_remove_style_all(rect);
        lv_obj_set_style_bg_color(rect, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(rect, LV_OPA_COVER, 0);
        lv_obj_set_pos(rect, 10, 9);
        lv_obj_set_size(rect, 4, 4);
        lv_refr_now(display);
    }

    ~Fixture() {
        lvgl_display_remove(display);
        device_stop(&fakeDisplayDevice);
        device_remove(&fakeDisplayDevice);
        device_destruct(&fakeDisplayDevice);
        driver_remove_destruct(&fakeDisplayDriver);
        lv_deinit();
    }
};

// Taller than wide: a rotated row is wider than a row of the panel
struct RotatedFixture : Fixture {
    RotatedFixture() : Fixture(true, 24, 64) {}
};

void checkAligned() {
    for (const DrawCall& call : panel.calls) {
        CHECK_EQ(call.x_start % 8, 0);
        CHECK_EQ(call.x_end % 8, 0);
        CHECK_EQ(call.y_start % 8, 0);
        // The last band can end at the bottom edge
        CHECK((call.y_end % 8 == 0 || call.y_end == height));
    }
}

} // namespace

TEST_CASE_FIXTURE(Fixture, "A monochrome display draws whole bytes in both directions") {
    REQUIRE_FALSE(panel.calls.empty());
    checkAligned();

    CHECK_FALSE(isWhite(10, 9));
    CHECK_FALSE(isWhite(13, 12));
    CHECK(isWhite(9, 9));
    CHECK(isWhite(14, 12));
    CHECK(isWhite(10, 13));
    CHECK(isWhite(0, 0));
    CHECK(isWhite(width - 1, height - 1));
}

TEST_CASE_FIXTURE(Fixture, "A change on a monochrome display only redraws the changed areas") {
    panel.calls.clear();
    lv_obj_set_pos(rect, 40, 2);
    lv_refr_now(display);

    REQUIRE_FALSE(panel.calls.empty());
    checkAligned();
    size_t drawn = 0;
    for (const DrawCall& call : panel.calls) {
        drawn += (size_t)(call.x_end - call.x_start) * (call.y_end - call.y_start);
    }
    CHECK_LT(drawn, (size_t)width * height);

    CHECK(isWhite(10, 9));
    CHECK(isWhite(13, 12));
    CHECK_FALSE(isWhite(40, 2));
    CHECK_FALSE(isWhite(43, 5));
    CHECK(isWhite(44, 5));
}

TEST_CASE_FIXTURE(RotatedFixture, "A monochrome display is rotated in software") {
    panel = {};
    lv_display_set_rotation(display, LV_DISPLAY_ROTATION_90);
    lv_refr_now(display);

    REQUIRE_FALSE(panel.calls.empty());
    checkAligned();

    // At 90 degrees a logical pixel (x, y) is shown at (y, height - 1 - x) of the panel
    CHECK_FALSE(isWhite(9, height - 1 - 10));
    CHECK_FALSE(isWhite(12, height - 1 - 13));
    CHECK(isWhite(8, height - 1 - 10));
    CHECK(isWhite(13, height - 1 - 13));
    CHECK(isWhite(9, height - 1 - 14));
    CHECK(isWhite(0, 0));
    CHECK(isWhite(width - 1, height - 1));

    panel = {};
    lv_display_set_rotation(display, LV_DISPLAY_ROTATION_180);
    lv_refr_now(display);
    checkAligned();
    CHECK_FALSE(isWhite(width - 1 - 10, height - 1 - 9));
    CHECK_FALSE(isWhite(width - 1 - 13, height - 1 - 12));
    CHECK(isWhite(width - 1 - 14, height - 1 - 12));
}

TEST_CASE_FIXTURE(Fixture, "A change in the last rows of a monochrome display is drawn when they're fewer than 8") {
    panel.calls.clear();
    lv_obj_set_pos(rect, 40, 17);
    lv_obj_set_size(rect, 4, 2);
    lv_refr_now(display);

    REQUIRE_FALSE(panel.calls.empty());
    checkAligned();
    CHECK_FALSE(isWhite(40, 17));
    CHECK_FALSE(isWhite(43, 18));
    CHECK(isWhite(40, 19));
}

namespace {

constexpr uint16_t RGB_WIDTH = 32;
constexpr uint16_t RGB_HEIGHT = 20;

struct RgbDrawCall {
    int32_t x_start;
    int32_t y_start;
    int32_t x_end;
    int32_t y_end;
    const void* color_data;
    bool was_hw_fb;
};

struct FakeRgbPanel {
    alignas(64) uint16_t fb[2][RGB_WIDTH * RGB_HEIGHT];
    uint8_t cur_fb_index;
    uint8_t fb_count;
    std::vector<RgbDrawCall> calls;
};

FakeRgbPanel rgb_panel {};

bool isRgbHwFb(const void* ptr) {
    return ptr == rgb_panel.fb[0] || ptr == rgb_panel.fb[1];
}

error_t fakeRgbDrawBitmap(Device*, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    const bool direct = isRgbHwFb(color_data);
    rgb_panel.calls.push_back({ x_start, y_start, x_end, y_end, color_data, direct });
    if (direct) {
        rgb_panel.cur_fb_index = (color_data == rgb_panel.fb[1]) ? 1 : 0;
        return ERROR_NONE;
    }
    const auto* src = static_cast<const uint16_t*>(color_data);
    const int32_t w = x_end - x_start;
    uint16_t* dst = rgb_panel.fb[rgb_panel.cur_fb_index];
    for (int32_t y = y_start; y < y_end; y++) {
        memcpy(dst + y * RGB_WIDTH + x_start, src + (y - y_start) * w, (size_t)w * sizeof(uint16_t));
    }
    return ERROR_NONE;
}

uint16_t rgbPixel(int32_t x, int32_t y) {
    return rgb_panel.fb[rgb_panel.cur_fb_index][y * RGB_WIDTH + x];
}

DisplayColorFormat fakeRgbGetColorFormat(Device*) { return DISPLAY_COLOR_FORMAT_RGB565; }
uint16_t fakeRgbGetResolutionX(Device*) { return RGB_WIDTH; }
uint16_t fakeRgbGetResolutionY(Device*) { return RGB_HEIGHT; }
uint8_t fakeRgbGetFrameBufferCount(Device*) { return rgb_panel.fb_count; }
void fakeRgbGetFrameBuffer(Device*, uint8_t index, void** out_buffer) {
    *out_buffer = index < rgb_panel.fb_count ? rgb_panel.fb[index] : nullptr;
}

const DisplayApi fakeRgbDisplayApi = {
    .capabilities = 0,
    .reset = nullptr,
    .init = nullptr,
    .draw_bitmap = fakeRgbDrawBitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = nullptr,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = nullptr,
    .get_mirror_y = nullptr,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = nullptr,
    .disp_on_off = nullptr,
    .disp_sleep = nullptr,
    .get_color_format = fakeRgbGetColorFormat,
    .get_resolution_x = fakeRgbGetResolutionX,
    .get_resolution_y = fakeRgbGetResolutionY,
    .get_frame_buffer = fakeRgbGetFrameBuffer,
    .get_frame_buffer_count = fakeRgbGetFrameBufferCount,
    .get_backlight = nullptr,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

Driver fakeRgbDisplayDriver = {
    .name = "fake_rgb_display_driver",
    .compatible = (const char*[]) { "display_test,fake_rgb", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fakeRgbDisplayApi,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr,
};

Device fakeRgbDisplayDevice {
    .name = "fake_rgb_display_device",
    .config = nullptr,
    .parent = nullptr,
};

constexpr uint16_t RGB565_RED = 0xF800;
constexpr uint16_t RGB565_GREEN = 0x07E0;
constexpr uint16_t RGB565_BLUE = 0x001F;

uint16_t swap16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

struct RgbFixture {
    lv_display_t* display = nullptr;
    lv_obj_t* rect = nullptr;

    explicit RgbFixture(bool direct_double_buffer = true, bool swap_bytes = false, uint8_t fb_count = 2) {
        rgb_panel = {};
        rgb_panel.fb_count = fb_count;
        lvgl_display_set_buffer_allocator(nullptr);
        lv_init();
        REQUIRE_EQ(driver_construct_add(&fakeRgbDisplayDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&fakeRgbDisplayDevice, "display_test,fake_rgb"), ERROR_NONE);
        const LvglDisplayConfig config = {
            .buffer_height = 4,
            .double_buffer = false,
            .sw_rotate = true,
            .swap_bytes = swap_bytes,
            .force_full_frame = false,
            .prefer_external_ram = false,
            .direct_double_buffer = direct_double_buffer,
        };
        REQUIRE_EQ(lvgl_display_add(&fakeRgbDisplayDevice, &config, &display), ERROR_NONE);

        lv_obj_t* screen = lv_display_get_screen_active(display);
        lv_obj_set_style_bg_color(screen, lv_color_make(0, 0, 255), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
        rect = lv_obj_create(screen);
        lv_obj_remove_style_all(rect);
        lv_obj_set_style_bg_color(rect, lv_color_make(255, 0, 0), 0);
        lv_obj_set_style_bg_opa(rect, LV_OPA_COVER, 0);
        lv_obj_set_pos(rect, 4, 3);
        lv_obj_set_size(rect, 4, 4);
        lv_refr_now(display);
    }

    ~RgbFixture() {
        lvgl_display_set_buffer_allocator(nullptr);
        lvgl_display_remove(display);
        device_stop(&fakeRgbDisplayDevice);
        device_remove(&fakeRgbDisplayDevice);
        device_destruct(&fakeRgbDisplayDevice);
        driver_remove_destruct(&fakeRgbDisplayDriver);
        lv_deinit();
    }
};

void* failingAllocator(size_t, bool) {
    return nullptr;
}

} // namespace

TEST_CASE("Direct double buffer presents zero-copy frames and syncs partial updates") {
    RgbFixture f(true, false, 2);

    REQUIRE_EQ(rgb_panel.calls.size(), 1);
    CHECK(rgb_panel.calls[0].was_hw_fb);
    CHECK_EQ(rgb_panel.calls[0].color_data, rgb_panel.fb[1]);
    CHECK_EQ(rgbPixel(4, 3), RGB565_RED);
    CHECK_EQ(rgbPixel(7, 6), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);
    CHECK_EQ(rgbPixel(20, 10), RGB565_BLUE);

    // Move rect to trigger a partial update on the second hardware frame buffer
    rgb_panel.calls.clear();
    lv_obj_set_pos(f.rect, 18, 10);
    lv_obj_set_style_bg_color(f.rect, lv_color_make(0, 255, 0), 0);
    lv_refr_now(f.display);

    REQUIRE_EQ(rgb_panel.calls.size(), 1);
    CHECK(rgb_panel.calls[0].was_hw_fb);
    CHECK_EQ(rgb_panel.calls[0].color_data, rgb_panel.fb[0]);
    CHECK_EQ(rgbPixel(4, 3), RGB565_BLUE);
    CHECK_EQ(rgbPixel(18, 10), RGB565_GREEN);
    CHECK_EQ(rgbPixel(21, 13), RGB565_GREEN);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);
}

TEST_CASE("Direct double buffer switches to partial mode for rotations and back to direct at 0 degrees") {
    RgbFixture f(true, false, 2);

    // 90 degrees: logical (x, y) maps to physical (y, RGB_HEIGHT - 1 - x)
    rgb_panel.calls.clear();
    lv_display_set_rotation(f.display, LV_DISPLAY_ROTATION_90);
    lv_refr_now(f.display);
    REQUIRE_FALSE(rgb_panel.calls.empty());
    for (const auto& call : rgb_panel.calls) {
        CHECK_FALSE(call.was_hw_fb);
    }
    CHECK_EQ(rgbPixel(3, RGB_HEIGHT - 1 - 4), RGB565_RED);
    CHECK_EQ(rgbPixel(6, RGB_HEIGHT - 1 - 7), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);

    // 180 degrees: logical (x, y) maps to physical (RGB_WIDTH - 1 - x, RGB_HEIGHT - 1 - y)
    rgb_panel.calls.clear();
    lv_display_set_rotation(f.display, LV_DISPLAY_ROTATION_180);
    lv_refr_now(f.display);
    REQUIRE_FALSE(rgb_panel.calls.empty());
    for (const auto& call : rgb_panel.calls) {
        CHECK_FALSE(call.was_hw_fb);
    }
    CHECK_EQ(rgbPixel(RGB_WIDTH - 1 - 4, RGB_HEIGHT - 1 - 3), RGB565_RED);
    CHECK_EQ(rgbPixel(RGB_WIDTH - 1 - 7, RGB_HEIGHT - 1 - 6), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);

    // 270 degrees: logical (x, y) maps to physical (RGB_WIDTH - 1 - y, x)
    rgb_panel.calls.clear();
    lv_display_set_rotation(f.display, LV_DISPLAY_ROTATION_270);
    lv_refr_now(f.display);
    REQUIRE_FALSE(rgb_panel.calls.empty());
    for (const auto& call : rgb_panel.calls) {
        CHECK_FALSE(call.was_hw_fb);
    }
    CHECK_EQ(rgbPixel(RGB_WIDTH - 1 - 3, 4), RGB565_RED);
    CHECK_EQ(rgbPixel(RGB_WIDTH - 1 - 6, 7), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);

    // Return to 0 degrees: resumes zero-copy DIRECT on the off-screen hardware FB
    const void* on_screen_before = rgb_panel.fb[rgb_panel.cur_fb_index];
    rgb_panel.calls.clear();
    lv_display_set_rotation(f.display, LV_DISPLAY_ROTATION_0);
    lv_refr_now(f.display);
    REQUIRE_EQ(rgb_panel.calls.size(), 1);
    CHECK(rgb_panel.calls[0].was_hw_fb);
    CHECK_NE(rgb_panel.calls[0].color_data, on_screen_before);
    CHECK_EQ(rgbPixel(4, 3), RGB565_RED);
    CHECK_EQ(rgbPixel(7, 6), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);
}

TEST_CASE("Direct double buffer falls back to partial mode when byte swapping is enabled") {
    RgbFixture f(true, true, 2);

    REQUIRE_FALSE(rgb_panel.calls.empty());
    for (const auto& call : rgb_panel.calls) {
        CHECK_FALSE(call.was_hw_fb);
    }
    CHECK_EQ(rgbPixel(4, 3), swap16(RGB565_RED));
    CHECK_EQ(rgbPixel(0, 0), swap16(RGB565_BLUE));
}

TEST_CASE("Direct double buffer reverts to 0 degrees when rotation buffer allocation fails") {
    RgbFixture f(true, false, 2);

    lvgl_display_set_buffer_allocator(failingAllocator);
    rgb_panel.calls.clear();
    lv_display_set_rotation(f.display, LV_DISPLAY_ROTATION_90);

    CHECK_EQ(lv_display_get_rotation(f.display), LV_DISPLAY_ROTATION_0);
    lv_refr_now(f.display);
    REQUIRE_EQ(rgb_panel.calls.size(), 1);
    CHECK(rgb_panel.calls[0].was_hw_fb);
    CHECK_EQ(rgbPixel(4, 3), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);
}

TEST_CASE("Displays that do not opt into direct double buffer keep partial mode") {
    RgbFixture f(false, false, 2);

    REQUIRE_FALSE(rgb_panel.calls.empty());
    for (const auto& call : rgb_panel.calls) {
        CHECK_FALSE(call.was_hw_fb);
    }
    CHECK_EQ(rgbPixel(4, 3), RGB565_RED);
    CHECK_EQ(rgbPixel(0, 0), RGB565_BLUE);
}
