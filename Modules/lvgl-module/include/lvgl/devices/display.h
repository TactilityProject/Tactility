// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <lvgl.h>

#include <tactility/device.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Sets the dpi of the displays that are bound afterwards, instead of LVGL's compile-time default.
 * For devices that only know it at runtime, e.g. the simulator.
 * @param[in] dpi the dots per inch, or 0 to use LVGL's default
 */
void lvgl_display_set_default_dpi(uint16_t dpi);

/**
 * @brief Configuration for binding a kernel DisplayApi device to an lv_display_t.
 */
struct LvglDisplayConfig {
    /**
     * Number of horizontal lines per owned draw buffer. 0 means the full vertical resolution.
     * Used whenever LVGL allocates its own draw buffer, including software-rotated orientations
     * of a direct_double_buffer display.
     */
    uint16_t buffer_height;

    /**
     * Allocates a second owned draw buffer for double buffering.
     * Ignored when rendering directly into the device's own frame buffers.
     */
    bool double_buffer;

    /**
     * Rotate LVGL-rendered content in software instead of calling display_swap_xy()/display_mirror()
     * on the device. Use this for panels whose driver can't rotate in hardware (e.g. RGB/DPI panels).
     * Allocates one extra buffer sized like the active owned draw buffer.
     */
    bool sw_rotate;

    /**
     * Endianness of the 2 bytes of each RGB565/BGR565 pixel sent to the panel. False (default)
     * keeps this little-endian CPU's native byte order (no-op). True swaps the 2 bytes of every
     * pixel (big-endian) in the flush callback, via lv_draw_sw_rgb565_swap(). Ignored for color
     * formats other than RGB565/BGR565 (e.g. RGB888, MONOCHROME).
     */
    bool swap_bytes;

    /**
     * Forces full-frame rendering with a screen-sized owned buffer, ignoring buffer_height,
     * and always flushes the entire display rather than per-tile dirty regions. Set this when the
     * device reports DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME.
     * Ignored when rendering directly into the device's own frame buffers.
     */
    bool force_full_frame;

    /**
     * Allocates owned draw buffer(s) from external RAM instead of DMA-capable internal RAM.
     * The display driver must accept an external RAM buffer in draw_bitmap().
     * Direct DMA needs cache line alignment, so set sdkconfig.CONFIG_LV_DRAW_BUF_ALIGN in the device.properties
     * (e.g. 64 for espressif-esp-mosaico).
     */
    bool prefer_external_ram;

    /**
     * Enables zero-copy double-buffered LV_DISPLAY_RENDER_MODE_DIRECT on the device's own frame
     * buffers at 0 degrees when the device exposes at least two properly aligned frame buffers
     * and swap_bytes is false. When sw_rotate is also true, non-zero rotations switch to an owned
     * PARTIAL draw buffer and revert to 0 degrees if allocation fails.
     */
    bool direct_double_buffer;
};

/**
 * @brief Creates an lv_display_t bound to the given DISPLAY_TYPE device and registers a flush callback
 * that draws through the device's DisplayApi.
 *
 * The device's swap_xy/mirror_x/mirror_y state at the time of this call (via display_get_swap_xy() etc.)
 * is treated as the LV_DISPLAY_ROTATION_0 baseline; LVGL-driven rotation changes are applied relative to it.
 *
 * @warning Caller must hold the LVGL lock (see lvgl_lock() in lvgl_module.h) — call this from
 * LvglModuleConfig.on_start, or after calling lvgl_lock() explicitly.
 *
 * @param[in] device a device of type DISPLAY_TYPE
 * @param[in] config binding configuration
 * @param[out] out_display the created display, valid only when ERROR_NONE is returned
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT if device, config or out_display is NULL, or device is not of type DISPLAY_TYPE
 * @retval ERROR_NOT_SUPPORTED if the device's color format has no LVGL equivalent
 * @retval ERROR_OUT_OF_MEMORY if buffer or lv_display_t allocation failed
 */
error_t lvgl_display_add(struct Device* device, const struct LvglDisplayConfig* config, lv_display_t** out_display);

/**
 * @brief Tells whether the display rotates its content in software.
 * Then the pixels that reach the display driver are rotated by lv_display_get_rotation() relative to the UI,
 * while a display that rotates in hardware receives the UI as it is.
 * @param[in] display a display created with lvgl_display_add()
 */
bool lvgl_display_is_software_rotated(lv_display_t* display);

/**
 * @brief Tells whether the display currently has a buffer for software rotation in internal memory.
 * The buffer is allocated and freed while drawing, so a change of the rotation applies after the next refresh.
 * @warning Caller must hold the LVGL lock.
 * @param[in] display a display created with lvgl_display_add()
 * @return false when there is no such buffer, when it's in external memory, or on targets other than ESP32
 */
bool lvgl_display_has_internal_rotate_buffer(lv_display_t* display);

/**
 * @brief Removes a display previously created with lvgl_display_add(), freeing any buffers it owns.
 * @warning Caller must hold the LVGL lock.
 */
void lvgl_display_remove(lv_display_t* display);

#ifdef __cplusplus
}
#endif
