#include "doctest.h"

#include <Tactility/app/terminal/TerminalRendererGeneric.h>
#include <Tactility/lvgl/Fonts.h>

#include <binfont/binfont.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>

#include <algorithm>
#include <cstring>
#include <vector>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

namespace {

// Not a multiple of the cell size, so there are margins around the grid
constexpr int WIDTH = 131;
constexpr int HEIGHT = 97;

std::vector<uint16_t> pixels;

error_t drawBitmap(Device*, int32_t xStart, int32_t yStart, int32_t xEnd, int32_t yEnd, const void* data) {
    const auto* source = static_cast<const uint16_t*>(data);
    for (int32_t y = yStart; y < yEnd; y++) {
        for (int32_t x = xStart; x < xEnd; x++) {
            pixels[y * WIDTH + x] = *source++;
        }
    }
    return ERROR_NONE;
}

const DisplayApi displayApi = {
    .draw_bitmap = drawBitmap,
    .get_color_format = [](Device*) { return DISPLAY_COLOR_FORMAT_RGB565; },
    .get_resolution_x = [](Device*) { return static_cast<uint16_t>(WIDTH); },
    .get_resolution_y = [](Device*) { return static_cast<uint16_t>(HEIGHT); },
    .get_frame_buffer_count = [](Device*) { return static_cast<uint8_t>(0); },
};

Driver displayDriver = {
    .name = "terminal_test_display",
    .compatible = (const char*[]) { "terminal_test,display", nullptr },
    .api = &displayApi,
    .device_type = &DISPLAY_TYPE,
};

Device displayDevice { .name = "terminal_test_display" };

bool isFilledWith(uint16_t colour) {
    return std::ranges::all_of(pixels, [colour](uint16_t pixel) { return pixel == colour; });
}

} // namespace

TEST_CASE("terminal renderer: the margins around the grid have the background colour") {
    pixels.assign(WIDTH * HEIGHT, 0x1234);
    REQUIRE_EQ(driver_construct_add(&displayDriver), ERROR_NONE);
    REQUIRE_EQ(device_construct_add_start(&displayDevice, "terminal_test,display"), ERROR_NONE);
    BinFont* font = tt::lvgl::loadMonoFont();
    REQUIRE(font != nullptr);
    vterm_session_t* session = vterm_create();
    REQUIRE_NE(session, nullptr);
    uint16_t originalPalette[16];
    memcpy(originalPalette, vterm_get_palette(session), sizeof(originalPalette));

    {
        TerminalRendererGeneric renderer;
        renderer.setFont(font);
        renderer.setSession(session, nullptr);
        REQUIRE(renderer.begin(&displayDevice));
        vterm_set_size_override(session, renderer.rows(), renderer.columns());
        // Hides the cursor
        vterm_write(session, 0, "\x1B[?25l", 6);

        uint16_t palette[16];
        memcpy(palette, originalPalette, sizeof(palette));
        for (const uint16_t background : { 0x07E0, 0xF800, 0x0000 }) {
            palette[VTERM_BLACK] = background;
            vterm_set_palette(session, palette);
            renderer.render();
            CHECK(isFilledWith(background));
        }
    }

    vterm_destroy(session);
    tt::lvgl::closeMonoFont(font);
    device_stop(&displayDevice);
    device_remove(&displayDevice);
    device_destruct(&displayDevice);
    driver_remove_destruct(&displayDriver);
}
