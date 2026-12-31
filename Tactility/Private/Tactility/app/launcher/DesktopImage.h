#pragma once

#include <Tactility/settings/LauncherSettings.h>

#include <lvgl.h>

#include <cstdint>

namespace tt::app::launcher {

struct DesktopImageConfig {
    settings::launcher::Background background = settings::launcher::Background::None;
    /** The primary colour of the theme as 0xRRGGBB, which the shades of the drawing are made from */
    uint32_t primaryColor = 0;
    int32_t width = 0;
    int32_t height = 0;

    bool operator==(const DesktopImageConfig&) const = default;
};

/**
 * Draws a background that covers the given size. Takes long, so don't call it with the LVGL lock held.
 * @return the image, or nullptr when there is no background or when it can't be drawn
 */
lv_image_dsc_t* createDesktopImage(const DesktopImageConfig& config);

/** @param[in] image an image that no widget shows anymore, or nullptr */
void deleteDesktopImage(lv_image_dsc_t* image);

}
