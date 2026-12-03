#pragma once

#include <drm_mode.h>

#include <cstddef>
#include <cstdint>

struct Device;

namespace linux_desktop {

/** A screen that is driven directly through the kernel's DRM API, without a desktop */
struct DrmDisplay {
    int fd = -1;
    uint32_t connector_id = 0;
    uint32_t crtc_id = 0;
    uint32_t fb_id = 0;
    uint32_t handle = 0;
    uint32_t pitch = 0;
    size_t size = 0;
    uint8_t* pixels = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    /** The physical width of the screen, 0 when unknown */
    uint32_t width_mm = 0;
    /** The CRTC state of the console, restored on close */
    uint32_t saved_fb_id = 0;
    bool has_saved_mode = false;
    drm_mode_modeinfo saved_mode = {};
};

/** Opens the first DRM card with a connected screen and shows an empty RGB565 frame on it */
bool drm_display_open(DrmDisplay* display);

/** Releases everything of a display that drm_display_open() failed to show */
void drm_display_close(DrmDisplay* display);

/**
 * @brief Gives the screen back to the console when the process exits.
 * The frame buffer stays mapped, so that a flush that is still running doesn't fault. The kernel frees it on exit.
 */
void drm_display_restore_console(DrmDisplay* display);

} // namespace linux_desktop
