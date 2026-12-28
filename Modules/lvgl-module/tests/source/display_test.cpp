#include "doctest.h"

#include <lvgl.h>
#include <lvgl/devices/display.h>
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
