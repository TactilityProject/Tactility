#include "doctest.h"

#include <lvgl/theme.h>

TEST_CASE("lvgl_theme_lerp returns the compact value at 0 and the regular value at 100") {
    CHECK_EQ(lvgl_theme_lerp(2, 16, 0), 2);
    CHECK_EQ(lvgl_theme_lerp(2, 16, 100), 16);
    CHECK_EQ(lvgl_theme_lerp(2, 16, 50), 9);
}

TEST_CASE("lvgl_theme_lerp interpolates in steps of 20 percent") {
    CHECK_EQ(lvgl_theme_lerp(0, 100, 20), 20);
    CHECK_EQ(lvgl_theme_lerp(0, 100, 40), 40);
    CHECK_EQ(lvgl_theme_lerp(0, 100, 60), 60);
    CHECK_EQ(lvgl_theme_lerp(0, 100, 80), 80);
}

TEST_CASE("lvgl_theme_lerp scales the regular value above 100") {
    CHECK_EQ(lvgl_theme_lerp(2, 16, 110), 17);
    CHECK_EQ(lvgl_theme_lerp(2, 16, 150), 24);
    CHECK_EQ(lvgl_theme_lerp(1, 0, 150), 0);
    CHECK_EQ(lvgl_theme_lerp(-3, -8, 150), -12);
}

TEST_CASE("lvgl_theme_lerp interpolates downwards and with negative values") {
    CHECK_EQ(lvgl_theme_lerp(16, 2, 50), 9);
    CHECK_EQ(lvgl_theme_lerp(-3, -8, 0), -3);
    CHECK_EQ(lvgl_theme_lerp(-3, -8, 100), -8);
}

TEST_CASE("lvgl_theme_lerp doesn't overflow with extreme values") {
    CHECK_EQ(lvgl_theme_lerp(INT32_MIN, INT32_MAX, 0), INT32_MIN);
    CHECK_EQ(lvgl_theme_lerp(INT32_MIN, INT32_MAX, 100), INT32_MAX);
    CHECK_EQ(lvgl_theme_lerp(INT32_MAX, INT32_MIN, 100), INT32_MIN);
}
