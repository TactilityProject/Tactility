#include "doctest.h"
#include <initializer_list>
#include <Tactility/settings/LauncherSettings.h>

using namespace tt::settings::launcher;

static WindowDefaults resolveAuto(const DisplayTraits& display) {
    return resolveWindowDefaults(WindowModeConfig::Auto, StackedWindowsConfig::Default, display);
}

static DisplayTraits makeDisplay(int32_t size, int32_t shortestSide) {
    return { .size = size, .shortestSide = shortestSide, .slowRefresh = false, .hasExternalRam = true };
}

TEST_CASE("the size of the display decides the automatic window mode") {
    for (const int32_t size : { 216, 350, 397, 399 }) {
        const auto defaults = resolveAuto(makeDisplay(size, 480));
        CHECK_FALSE(defaults.choosable);
        CHECK_FALSE(defaults.stacked);
    }
    for (const int32_t size : { 400, 430, 500, 550 }) {
        const auto defaults = resolveAuto(makeDisplay(size, 480));
        CHECK(defaults.choosable);
        CHECK(defaults.stacked);
        CHECK(defaults.openMaximized);
    }
    for (const int32_t size : { 551, 700, 1010 }) {
        const auto defaults = resolveAuto(makeDisplay(size, 480));
        CHECK(defaults.choosable);
        CHECK(defaults.stacked);
        CHECK_FALSE(defaults.openMaximized);
    }
}

TEST_CASE("the automatic window mode is basic for displays that windows don't suit") {
    auto slow = makeDisplay(470, 540);
    slow.slowRefresh = true;
    auto no_external_ram = makeDisplay(700, 600);
    no_external_ram.hasExternalRam = false;
    for (const auto& display : { slow, no_external_ram, makeDisplay(430, 272), makeDisplay(700, 0) }) {
        const auto defaults = resolveAuto(display);
        CHECK_FALSE(defaults.choosable);
        CHECK_FALSE(defaults.stacked);
    }
}

TEST_CASE("without a known display size, the user can choose the window mode") {
    const auto defaults = resolveAuto(makeDisplay(0, 480));
    CHECK(defaults.choosable);
    CHECK_FALSE(defaults.stacked);
    CHECK_FALSE(defaults.openMaximized);
}

TEST_CASE("the configuration overrides the automatic window mode") {
    const auto large = makeDisplay(700, 600);
    const auto small = makeDisplay(280, 240);

    const auto basic = resolveWindowDefaults(WindowModeConfig::Basic, StackedWindowsConfig::Default, large);
    CHECK_FALSE(basic.choosable);
    CHECK_FALSE(basic.stacked);

    const auto stacked_small = resolveWindowDefaults(WindowModeConfig::Stacked, StackedWindowsConfig::Default, small);
    CHECK(stacked_small.choosable);
    CHECK(stacked_small.stacked);
    CHECK(stacked_small.openMaximized);
    CHECK_FALSE(resolveWindowDefaults(WindowModeConfig::Stacked, StackedWindowsConfig::Default, large).openMaximized);

    CHECK(resolveWindowDefaults(WindowModeConfig::Stacked, StackedWindowsConfig::Maximized, large).openMaximized);
    CHECK_FALSE(resolveWindowDefaults(WindowModeConfig::Stacked, StackedWindowsConfig::Floating, small).openMaximized);
}
