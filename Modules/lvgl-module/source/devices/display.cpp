// SPDX-License-Identifier: Apache-2.0
#include <lvgl/devices/display.h>

#include <lvgl/lvgl.h>
#include <lvgl/ppa.h>
#include <lvgl/theme_private.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/log.h>

#include <lvgl/devices/device_context.h>


#include <stdlib.h>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#endif

constexpr auto* TAG = "lvgl_display";

// The themes are generated with LSS from Modules/lvgl-module/themes/*.lss
static uint16_t default_dpi = 0;

extern "C" void lvgl_display_set_default_dpi(uint16_t dpi) {
    default_dpi = dpi;
}

static void lvgl_display_apply_theme(lv_display_t* disp, struct Device* device, lv_color_format_t color_format) {
    bool is_mono_display = color_format == LV_COLOR_FORMAT_I1 || color_format == LV_COLOR_FORMAT_L8;
    // Slow-refresh panels (e-paper) can't show animations
    bool supports_animations = !display_has_capability(device, DISPLAY_CAPABILITY_SLOW_REFRESH);
    lv_display_set_theme(disp, lvgl_theme_init_for_display(disp, is_mono_display, supports_animations));
}

struct LvglDisplayCtx {
    void* buf1;
    void* buf2;
    bool owns_buffers; // false when buf1/buf2 point at the device's own frame buffer(s)
    // Mirrors what lvgl_display_add() passed to lv_display_set_render_mode() - there's no
    // lv_display_get_render_mode() to query it back from LVGL, so it's cached here instead.
    lv_display_render_mode_t render_mode;
    // DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH and DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA (ADR 0036)
    bool requires_full_width;
    bool requires_even_area;
    // The device's swap_xy/mirror_x/mirror_y at bind time, queried once and treated as the LV_DISPLAY_ROTATION_0 baseline.
    bool base_swap_xy;
    bool base_mirror_x;
    bool base_mirror_y;
    // The device's configured gap at bind time, in the same LV_DISPLAY_ROTATION_0 baseline frame
    // as base_swap_xy above. set_gap() is a raw (x,y) offset applied to whatever coordinates the
    // panel is currently being drawn with - it has no idea about swap_xy, so a rotation that flips
    // swap_xy relative to this baseline must swap gap_x/gap_y too (see lvgl_display_apply_rotation()).
    int32_t base_gap_x;
    int32_t base_gap_y;
    bool has_set_gap_cap;
    // When true, rotation is done in software in the flush callback instead of via display_swap_xy()/
    // display_mirror(); rotate_buf holds the rotated pixels and is sized like buf1.
    // It is allocated on the first software rotation (see lvgl_display_get_rotate_buf()), so displays that are never rotated don't spend memory on it.
    bool sw_rotate;
    void* rotate_buf;
    bool prefer_external_ram;
    // Lazily created on the first sw_rotate flush that needs it (see lvgl_display_rotate_tile()).
    // Stays NULL - and every rotate falls back to rotate_buf/lv_draw_sw_rotate() - when the target
    // has no PPA (lvgl_ppa_is_supported()), the color format has no PPA color mode
    // (lvgl_ppa_supports_color_format()), or creating the PPA client/buffer failed once already.
    void* ppa_handle;
    bool ppa_unavailable;
    bool ppa_eligible;
    // Size of buf1/buf2 (each) - used by lvgl_display_fb_base() to range-check which real buffer
    // (for the fb-direct case) a given color_map pointer falls into.
    size_t buf_size_bytes;
    // Cached DISPLAY_CAPABILITY_CAP_SWAP_XY/CAP_MIRROR: swap_xy()/mirror() and their getters are
    // null on drivers that don't support them, so rotation handling must not call through blindly.
    bool has_swap_xy_cap;
    bool has_mirror_cap;
    // Mirrors LvglDisplayConfig::swap_bytes: the panel is big endian while the OS is little endian,
    // so we fix it in software. In the future, the driver should probably expose endianness requirements instead.
    bool byte_swap;
    // DIRECT render mode only: true until the first refresh presents. While it's set, every
    // invalidated area is expanded to the whole screen (see the first-frame invalidate cb below):
    // a persistent render buffer starts as uninitialized memory, and the first present is a full
    // frame, so the first refresh must render every pixel.
    bool first_frame_pending;
};

static void* lvgl_display_alloc_buffer(size_t size_bytes, bool prefer_external_ram) {
#ifdef ESP_PLATFORM
    // Must match LV_DRAW_BUF_ALIGN (can be > 4 - e.g. 64, tied to the cache line size for
    // DMA2D/PPA coherency on some targets - see sdkconfig's CONFIG_LV_DRAW_BUF_ALIGN). A buffer
    // allocated less strictly than that fails lv_display_set_buffers()'s alignment assert, which
    // is configured to LV_ASSERT_HANDLER (while(1);) rather than a clean abort - i.e. a silent hang.
    // MALLOC_CAP_DMA is scarce internal RAM - skip it when the buffer is not DMAed directly
    // (see prefer_external_ram). Dropping MALLOC_CAP_DMA alone isn't enough to
    // land in PSRAM though: MALLOC_CAP_8BIT alone is still satisfied by internal RAM, so
    // MALLOC_CAP_SPIRAM must be requested explicitly (confirmed on real hardware).
    uint32_t caps = prefer_external_ram ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : (MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    void* buf = heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size_bytes, caps);
    if (buf == NULL) {
        buf = heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size_bytes, MALLOC_CAP_DEFAULT);
    }
    return buf;
#else
    return malloc(size_bytes);
#endif
}

static void lvgl_display_free_buffer(void* buf) {
#ifdef ESP_PLATFORM
    heap_caps_free(buf);
#else
    free(buf);
#endif
}

// Resolves the kernel-reported color format to an LVGL color format. RGB565 and BGR565 (and
// their _SWAPPED variants) all render identically as far as LVGL is concerned - it has no native
// concept of channel order, only byte order (see LvglDisplayConfig::swap_bytes for that axis).
static bool lvgl_display_map_color_format(enum DisplayColorFormat in, lv_color_format_t* out) {
    switch (in) {
        case DISPLAY_COLOR_FORMAT_RGB565:
        case DISPLAY_COLOR_FORMAT_RGB565_SWAPPED:
        case DISPLAY_COLOR_FORMAT_BGR565:
        case DISPLAY_COLOR_FORMAT_BGR565_SWAPPED:
            *out = LV_COLOR_FORMAT_RGB565;
            return true;
        case DISPLAY_COLOR_FORMAT_RGB888:
            *out = LV_COLOR_FORMAT_RGB888;
            return true;
        case DISPLAY_COLOR_FORMAT_MONOCHROME:
            // Row-major, MSB-first 1bpp (matches LV_COLOR_FORMAT_I1's raw layout once the
            // palette header is stripped, see lvgl_display_flush_cb()) - any page/tile
            // reformatting a specific panel's GDDRAM needs is that driver's own concern
            // (e.g. ssd1306_draw_bitmap()'s row-to-page transpose).
            *out = LV_COLOR_FORMAT_I1;
            return true;
        case DISPLAY_COLOR_FORMAT_GRAYSCALE8:
            // Row-major, 1 byte/pixel luminance (0x00=black, 0xFF=white) - matches LV_COLOR_FORMAT_L8
            // directly, no repacking needed.
            *out = LV_COLOR_FORMAT_L8;
            return true;
        default:
            return false;
    }
}

static void lvgl_display_apply_rotation(struct LvglDeviceContext* wrapper, lv_display_rotation_t rotation) {
    struct LvglDisplayCtx* ctx = (struct LvglDisplayCtx*)wrapper->context;

    // SW-rotated displays stay in their base orientation; rotation is applied per-flush instead.
    if (ctx->sw_rotate) {
        return;
    }

    bool swap_xy = ctx->base_swap_xy;
    bool mirror_x = ctx->base_mirror_x;
    bool mirror_y = ctx->base_mirror_y;

    switch (rotation) {
        case LV_DISPLAY_ROTATION_0:
            break;
        case LV_DISPLAY_ROTATION_90:
            swap_xy = !ctx->base_swap_xy;
            if (ctx->base_swap_xy) {
                mirror_x = !ctx->base_mirror_x;
            } else {
                mirror_y = !ctx->base_mirror_y;
            }
            break;
        case LV_DISPLAY_ROTATION_180:
            mirror_x = !ctx->base_mirror_x;
            mirror_y = !ctx->base_mirror_y;
            break;
        case LV_DISPLAY_ROTATION_270:
            swap_xy = !ctx->base_swap_xy;
            if (ctx->base_swap_xy) {
                mirror_y = !ctx->base_mirror_y;
            } else {
                mirror_x = !ctx->base_mirror_x;
            }
            break;
    }

    if (ctx->has_swap_xy_cap) {
        display_swap_xy(wrapper->device, swap_xy);
    }
    if (ctx->has_mirror_cap) {
        display_mirror(wrapper->device, mirror_x, mirror_y);
    }
    if (ctx->has_set_gap_cap) {
        // set_gap() takes its (x,y) in whatever axes the panel is currently drawn with, not the
        // baseline's - swap gap_x/gap_y whenever this rotation's swap_xy differs from the baseline.
        bool gap_axes_swapped = swap_xy != ctx->base_swap_xy;
        int32_t gap_x = gap_axes_swapped ? ctx->base_gap_y : ctx->base_gap_x;
        int32_t gap_y = gap_axes_swapped ? ctx->base_gap_x : ctx->base_gap_y;
        display_set_gap(wrapper->device, gap_x, gap_y);
    }
}

// LVGL already rounds the columns of an I1 area to whole bytes. This rounds the rows to multiples
// of 8 too, for page-addressed panels (e.g. SSD1306), whose bytes hold 8 rows of one column.
static void lvgl_display_i1_invalidate_area_event_cb(lv_event_t* e) {
    auto* area = static_cast<lv_area_t*>(lv_event_get_param(e));
    // LVGL probes how many rows fit in the buffer with an area of column 0 only, capped to the height of the area to draw.
    // Its real I1 areas end on a byte boundary. A band at the bottom edge can be shorter than 8 rows, so a shorter probe stays.
    const bool probe = area->x2 < 7;
    if (probe && lv_area_get_height(area) < 8) {
        return;
    }
    lv_display_t* disp = (lv_display_t*)lv_event_get_current_target(e);
    const int32_t last_row = lv_display_get_vertical_resolution(disp) - 1;
    area->y1 &= ~0x7;
    area->y2 = LV_MIN(area->y2 | 0x7, last_row);
}

// Areas of a full width display span whole panel rows. At 90 and 270 degrees a panel row is a logical
// column, so the area becomes the whole screen. The draw buffer holds the whole screen (ADR 0036).
static void lvgl_display_aligned_invalidate_area_event_cb(lv_event_t* e) {
    auto* ctx = static_cast<struct LvglDisplayCtx*>(lv_event_get_user_data(e));
    auto* area = static_cast<lv_area_t*>(lv_event_get_param(e));
    lv_display_t* disp = (lv_display_t*)lv_event_get_current_target(e);
    if (ctx->requires_full_width) {
        const lv_display_rotation_t rotation = lv_display_get_rotation(disp);
        if (rotation == LV_DISPLAY_ROTATION_90 || rotation == LV_DISPLAY_ROTATION_270) {
            area->y1 = 0;
            area->y2 = lv_display_get_vertical_resolution(disp) - 1;
        }
        area->x1 = 0;
        area->x2 = lv_display_get_horizontal_resolution(disp) - 1;
    }
    if (ctx->requires_even_area) {
        area->x1 &= ~1;
        area->y1 &= ~1;
        area->x2 = LV_MIN(area->x2 | 1, lv_display_get_horizontal_resolution(disp) - 1);
        area->y2 = LV_MIN(area->y2 | 1, lv_display_get_vertical_resolution(disp) - 1);
    }
}

// FULL render mode expands every invalidation to the whole screen inside LVGL itself
// (lv_inv_area() in lv_refr.c). DIRECT mode renders only the invalidated areas into a persistent
// screen-sized buffer, which starts as uninitialized memory - so until the first flush presents,
// this cb expands invalidations to the whole screen, making the first refresh render every pixel.
// After that, rendering stays proportional to the dirty area.
static void lvgl_display_first_frame_invalidate_event_cb(lv_event_t* e) {
    auto* ctx = static_cast<struct LvglDisplayCtx*>(lv_event_get_user_data(e));
    if (!ctx->first_frame_pending) {
        return;
    }
    lv_area_t* area = static_cast<lv_area_t*>(lv_event_get_param(e));
    lv_display_t* disp = (lv_display_t*)lv_event_get_current_target(e);
    area->x1 = 0;
    area->y1 = 0;
    area->x2 = lv_display_get_horizontal_resolution(disp) - 1;
    area->y2 = lv_display_get_vertical_resolution(disp) - 1;
}

static void lvgl_display_rotation_event_cb(lv_event_t* e) {
    struct LvglDeviceContext* wrapper = (struct LvglDeviceContext*)lv_event_get_user_data(e);
    lv_display_t* disp = (lv_display_t*)lv_event_get_current_target(e);
    lvgl_display_apply_rotation(wrapper, lv_display_get_rotation(disp));
}

// Returns which of buf1/buf2 (the real frame buffers, when !owns_buffers) color_map falls inside.
// Defaults to buf1, which also covers the single-frame-buffer (buf2 == NULL) case.
static void* lvgl_display_fb_base(struct LvglDisplayCtx* ctx, const uint8_t* color_map) {
    if (ctx->buf2 != NULL && color_map >= (uint8_t*)ctx->buf2 &&
        color_map < (uint8_t*)ctx->buf2 + ctx->buf_size_bytes) {
        return ctx->buf2;
    }
    return ctx->buf1;
}

// Tries to rotate the tightly-packed w x h block at in_buff via PPA, returning the PPA output
// buffer on success or NULL if this tile/format/target can't use it - in which case the caller
// must fall back to lv_draw_sw_rotate() into ctx->rotate_buf. Lazily creates the PPA client on the
// first eligible call, sized to ctx->buf_size_bytes (the largest tile or full-frame buffer this
// display will ever flush - see lvgl_display_add()); once creation fails once, ppa_unavailable
// latches so later tiles don't retry it. Never asks PPA to byte-swap: lvgl_display_flush_cb()
// applies ctx->byte_swap itself, once, at a single point regardless of which rotation path ran -
// simpler than tracking whether it was already done by PPA (PARTIAL mode) vs. already done
// per-tile before FULL mode's whole-frame rotate (see the two call sites).
static void* lvgl_display_try_ppa_rotate(struct LvglDisplayCtx* ctx, const uint8_t* in_buff, int32_t w, int32_t h,
                                          lv_display_rotation_t rotation, lv_color_format_t color_format) {
    if (!ctx->ppa_eligible || ctx->ppa_unavailable) {
        return NULL;
    }
    // PPA reads pic_w/pic_h in pixels with no separate stride - only safe when the tile has no
    // row padding beyond w * bytes-per-pixel (see lvgl_ppa.h).
    uint32_t bpp = lv_color_format_get_size(color_format);
    if (lv_draw_buf_width_to_stride(w, color_format) != (uint32_t)w * bpp) {
        return NULL;
    }
    if (ctx->ppa_handle == NULL) {
        ctx->ppa_handle = lvgl_ppa_get_or_create(ctx->buf_size_bytes);
        if (ctx->ppa_handle == NULL) {
            ctx->ppa_unavailable = true;
            return NULL;
        }
    }
    return lvgl_ppa_rotate(ctx->ppa_handle, in_buff, w, h, rotation, color_format, false);
}

// Returns NULL when the buffer can't be allocated
static uint8_t* lvgl_display_get_rotate_buf(struct LvglDisplayCtx* ctx) {
    if (ctx->rotate_buf == NULL) {
        ctx->rotate_buf = lvgl_display_alloc_buffer(ctx->buf_size_bytes, ctx->prefer_external_ram);
        if (ctx->rotate_buf == NULL) {
            LOG_E(TAG, "Failed to allocate the rotation buffer");
        }
    }
    return (uint8_t*)ctx->rotate_buf;
}

// Frees the buffers of software rotation when the display is no longer rotated
static void lvgl_display_free_rotate_bufs(struct LvglDisplayCtx* ctx) {
    if (ctx->rotate_buf != NULL) {
        lvgl_display_free_buffer(ctx->rotate_buf);
        ctx->rotate_buf = NULL;
    }
    if (ctx->ppa_handle != NULL) {
        lvgl_ppa_delete(ctx->ppa_handle);
        ctx->ppa_handle = NULL;
    }
}

static bool i1_get(const uint8_t* buf, int32_t stride, int32_t x, int32_t y) {
    return (buf[y * stride + x / 8] & (0x80 >> (x % 8))) != 0;
}

static void i1_set(uint8_t* buf, int32_t stride, int32_t x, int32_t y, bool value) {
    uint8_t& byte = buf[y * stride + x / 8];
    const uint8_t mask = 0x80 >> (x % 8);
    byte = value ? (byte | mask) : (byte & ~mask);
}

// lv_draw_sw_rotate() has no I1 case, so I1 is rotated here with the same pixel mapping as its L8 case
static void lvgl_display_sw_rotate(const uint8_t* src, uint8_t* dest, int32_t w, int32_t h, int32_t src_stride, int32_t dest_stride,
                                   lv_display_rotation_t rotation, lv_color_format_t color_format) {
    if (color_format != LV_COLOR_FORMAT_I1) {
        lv_draw_sw_rotate(src, dest, w, h, src_stride, dest_stride, rotation, color_format);
        return;
    }
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            const bool value = i1_get(src, src_stride, x, y);
            switch (rotation) {
                case LV_DISPLAY_ROTATION_90:
                    i1_set(dest, dest_stride, y, w - x - 1, value);
                    break;
                case LV_DISPLAY_ROTATION_180:
                    i1_set(dest, dest_stride, w - x - 1, h - y - 1, value);
                    break;
                case LV_DISPLAY_ROTATION_270:
                    i1_set(dest, dest_stride, h - y - 1, x, value);
                    break;
                default:
                    i1_set(dest, dest_stride, x, y, value);
                    break;
            }
        }
    }
}

static void lvgl_display_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* color_map) {
    struct LvglDeviceContext* wrapper = (struct LvglDeviceContext*)lv_display_get_driver_data(disp);
    struct LvglDisplayCtx* ctx = (struct LvglDisplayCtx*)wrapper->context;
    bool is_i1 = lv_display_get_color_format(disp) == LV_COLOR_FORMAT_I1;

    int32_t x1 = area->x1;
    int32_t y1 = area->y1;
    int32_t x2 = area->x2;
    int32_t y2 = area->y2;
    uint32_t area_size_px = (uint32_t)(x2 - x1 + 1) * (uint32_t)(y2 - y1 + 1);

    lv_display_rotation_t rotation = lv_display_get_rotation(disp);
    bool rotating = ctx->sw_rotate && rotation != LV_DISPLAY_ROTATION_0;
    if (!rotating) {
        lvgl_display_free_rotate_bufs(ctx);
    }

    if (is_i1 && ctx->render_mode != LV_DISPLAY_RENDER_MODE_FULL) {
        // Each I1 area starts with its 8-byte palette (2 x lv_color32_t)
        color_map += 8;
    }

    // In FULL and DIRECT mode, a refresh cycle can call this once per still-unjoined invalidated
    // area (see the comment below) before the frame is complete - rotating per-tile here would
    // only ever reflect the last tile written, not the accumulated whole frame. Rotate the whole
    // buffer in one shot instead, right before presenting (see the FULL/DIRECT-mode branch below).
    if (rotating && ctx->render_mode == LV_DISPLAY_RENDER_MODE_PARTIAL) {
        // sw_rotate is only ever requested for displays lacking real HW mirror/swap_xy capability
        // (see lvgl_devices.c), and lvgl_display_add() only binds fb-direct (owns_buffers == false)
        // when that capability is present - so this is always the owns_buffers == true case.
        lv_color_format_t color_format = lv_display_get_color_format(disp);
        int32_t w = x2 - x1 + 1;
        int32_t h = y2 - y1 + 1;

        void* ppa_out = lvgl_display_try_ppa_rotate(ctx, color_map, w, h, rotation, color_format);
        if (ppa_out != NULL) {
            color_map = (uint8_t*)ppa_out;
        } else {
            uint8_t* rotate_buf = lvgl_display_get_rotate_buf(ctx);
            if (rotate_buf == NULL) {
                lv_display_flush_ready(disp);
                return;
            }
            uint32_t w_stride = lv_draw_buf_width_to_stride(w, color_format);
            uint32_t h_stride = lv_draw_buf_width_to_stride(h, color_format);
            if (rotation == LV_DISPLAY_ROTATION_180) {
                lvgl_display_sw_rotate(color_map, rotate_buf, w, h, w_stride, w_stride, rotation, color_format);
            } else {
                lvgl_display_sw_rotate(color_map, rotate_buf, w, h, w_stride, h_stride, rotation, color_format);
            }
            color_map = rotate_buf;
        }
        lv_area_t rotated_area = { x1, y1, x2, y2 };
        lv_display_rotate_area(disp, &rotated_area);
        x1 = rotated_area.x1;
        y1 = rotated_area.y1;
        x2 = rotated_area.x2;
        y2 = rotated_area.y2;
    }

    if (ctx->byte_swap) {
        if (ctx->render_mode == LV_DISPLAY_RENDER_MODE_DIRECT) {
            // DIRECT renders into the persistent screen-sized buffer: unchanged pixels keep the
            // swap applied by earlier frames, so only the freshly rendered area needs swapping,
            // and it must be swapped at its real position (color_map is the buffer start here,
            // not the area's first pixel, as it is in PARTIAL mode). The stride follows LVGL's
            // auto stride, which tracks the (possibly rotated) logical width the draw buffer is
            // reshaped to (see layer_reshape_draw_buf()), matching where LVGL rendered the area.
            const uint32_t stride = lv_draw_buf_width_to_stride(
                lv_display_get_horizontal_resolution(disp), LV_COLOR_FORMAT_RGB565);
            const int32_t width = x2 - x1 + 1;
            for (int32_t y = y1; y <= y2; y++) {
                lv_draw_sw_rgb565_swap(color_map + (uint32_t)y * stride + (uint32_t)x1 * 2, width);
            }
        } else {
            lv_draw_sw_rgb565_swap(color_map, area_size_px);
        }
    }

    if (ctx->render_mode == LV_DISPLAY_RENDER_MODE_FULL || ctx->render_mode == LV_DISPLAY_RENDER_MODE_DIRECT) {
        // FULL mode always redraws (and flushes) the whole display, but a refresh cycle can still
        // call this flush_cb once per still-unjoined invalidated area (lv_refr.c's
        // refr_invalid_areas()), each writing its own tile into the *same* shared buffer - only
        // the last call actually holds the complete frame. This applies equally whether that
        // buffer is one we own (owns_buffers, e.g. an I1 e-paper/OLED panel) or a real hardware
        // frame buffer (fb-direct, where display_draw_bitmap() - see rgb_display_draw_bitmap() -
        // additionally blocks for a full scan-out period whenever frame_buffer_count > 0).
        // Presenting on every call would send partially-rendered frames, and for fb-direct would
        // also pay that scan-out wait N times per refresh instead of once; defer to the last
        // flush and present the whole buffer in one call, mirroring esp_lvgl_port_disp.c's own
        // lv_disp_flush_is_last() gate for its direct/full render mode.
        // DIRECT mode (full-frame panels that render per dirty area into a persistent buffer,
        // ADR 0042) reaches this branch the same way, and the present is the same full frame:
        // the driver below always gets complete frames either way.
        if (lv_display_flush_is_last(disp)) {
            uint8_t* fb_base;
            if (ctx->owns_buffers) {
                fb_base = (uint8_t*)ctx->buf1;
                if (is_i1) {
                    // LVGL reserves an 8-byte palette (2 x lv_color32_t) at the front of every I1
                    // draw buffer; it's on the caller to skip it before treating the rest as
                    // pixel data.
                    fb_base += 8;
                }
            } else {
                fb_base = (uint8_t*)lvgl_display_fb_base(ctx, color_map);
            }
            uint16_t hres = display_get_resolution_x(wrapper->device);
            uint16_t vres = display_get_resolution_y(wrapper->device);

            if (rotating) {
                // fb_base now holds the whole completed frame, but still in LVGL's *logical*
                // (rotated) w/h - rotate it as one block into rotate_buf, matching the panel's
                // fixed physical w/h, before presenting.
                lv_color_format_t color_format = lv_display_get_color_format(disp);
                bool swapped_wh = rotation == LV_DISPLAY_ROTATION_90 || rotation == LV_DISPLAY_ROTATION_270;
                int32_t logical_w = swapped_wh ? (int32_t)vres : (int32_t)hres;
                int32_t logical_h = swapped_wh ? (int32_t)hres : (int32_t)vres;

                void* ppa_out = lvgl_display_try_ppa_rotate(ctx, fb_base, logical_w, logical_h, rotation, color_format);
                if (ppa_out != NULL) {
                    fb_base = (uint8_t*)ppa_out;
                } else {
                    uint8_t* rotate_buf = lvgl_display_get_rotate_buf(ctx);
                    if (rotate_buf == NULL) {
                        lv_display_flush_ready(disp);
                        return;
                    }
                    uint32_t src_stride = lv_draw_buf_width_to_stride(logical_w, color_format);
                    uint32_t dest_stride = lv_draw_buf_width_to_stride(hres, color_format);
                    lvgl_display_sw_rotate(fb_base, rotate_buf, logical_w, logical_h, src_stride, dest_stride, rotation, color_format);
                    fb_base = rotate_buf;
                }
            }

            display_draw_bitmap(wrapper->device, 0, 0, hres, vres, fb_base);

            // The first frame rendered every pixel (see the first-frame invalidate cb), so later
            // refreshes can go back to rendering just the invalidated areas.
            ctx->first_frame_pending = false;
        }
    } else if (ctx->owns_buffers) {
        // PARTIAL mode: each flush_cb call is one independent, complete tile into a buffer that
        // gets reused for the next tile, so present it immediately rather than waiting.
        // LVGL's area is inclusive; DisplayApi's draw_bitmap wants an exclusive end.
        display_draw_bitmap(wrapper->device, x1, y1, x2 + 1, y2 + 1, color_map);
    }
    // DisplayApi has no async completion callback, so draw_bitmap is synchronous.
    lv_display_flush_ready(disp);
}

error_t lvgl_display_add(struct Device* device, const struct LvglDisplayConfig* config, lv_display_t** out_display) {
    if (device == NULL || config == NULL || out_display == NULL) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (device_get_type(device) != &DISPLAY_TYPE) {
        return ERROR_INVALID_ARGUMENT;
    }

    lv_color_format_t lv_color_format;
    enum DisplayColorFormat kernel_color_format = display_get_color_format(device);
    if (!lvgl_display_map_color_format(kernel_color_format, &lv_color_format)) {
        LOG_E(TAG, "Unsupported color format %d (no LVGL equivalent)", (int)kernel_color_format);
        return ERROR_NOT_SUPPORTED;
    }

    uint16_t hres = display_get_resolution_x(device);
    uint16_t vres = display_get_resolution_y(device);
    uint8_t fb_count = display_get_frame_buffer_count(device);
    uint8_t bpp = lv_color_format_get_size(lv_color_format);

    struct LvglDisplayCtx* ctx = new(std::nothrow) LvglDisplayCtx();
    if (ctx == NULL) {
        return ERROR_OUT_OF_MEMORY;
    }
    struct LvglDeviceContext* wrapper = new(std::nothrow) LvglDeviceContext(ctx);
    if (wrapper == NULL) {
        delete ctx;
        return ERROR_OUT_OF_MEMORY;
    }
    wrapper->bind(device);

    ctx->byte_swap = config->swap_bytes;
    ctx->sw_rotate = config->sw_rotate;
    // Only relevant when sw_rotate is set - lvgl_display_try_ppa_rotate() also checks
    // ctx->ppa_eligible directly, so this is safe to compute unconditionally.
    ctx->ppa_eligible = lvgl_ppa_is_supported() && lvgl_ppa_supports_color_format(lv_color_format);
    if (config->sw_rotate && !ctx->ppa_eligible) {
        LOG_I(TAG, "PPA not available for this display (supported=%d, color_format=%d) - using lv_draw_sw_rotate()",
              (int)lvgl_ppa_is_supported(), (int)lv_color_format);
    }
    ctx->has_swap_xy_cap = display_has_capability(device, DISPLAY_CAPABILITY_CAP_SWAP_XY);
    ctx->has_mirror_cap = display_has_capability(device, DISPLAY_CAPABILITY_CAP_MIRROR);
    ctx->has_set_gap_cap = display_has_capability(device, DISPLAY_CAPABILITY_CAP_SET_GAP);
    ctx->requires_full_width = display_has_capability(device, DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH);
    ctx->requires_even_area = display_has_capability(device, DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA);
    // sw_rotate is excluded from fb-direct binding below: it writes rotated pixels into
    // ctx->rotate_buf, which lvgl_display_fb_base() doesn't recognize, so fb-direct must stay
    // off in that case as well.
    bool would_bind_fb_direct = fb_count > 0 && ctx->has_swap_xy_cap && ctx->has_mirror_cap && !ctx->sw_rotate;
    if (fb_count > 0 && !would_bind_fb_direct) {
        // Only re-enable capabilities the driver reported off above if it has a *dynamic*
        // has_capability() (DisplayApi.has_capability non-null, e.g. rgb_display_has_capability()/
        // st7701_has_capability()): that's specifically what a driver implements when a capability's
        // availability is state-dependent - here, off only because binding fb-direct would defeat
        // it (see rgb_display_has_capability()) - so once we're falling back to an owned buffer
        // instead (right below), the concern no longer applies. A driver with no dynamic
        // has_capability() reports fixed, hardware-level capabilities instead: if the bit's off,
        // swap_xy()/mirror() don't exist at all (null function pointers - see the DisplayApi
        // contract), so forcing them back on here would call through a null pointer.
        const struct DisplayApi* api = (const struct DisplayApi*)device_get_driver(device)->api;
        if (api->has_capability != NULL) {
            ctx->has_swap_xy_cap = true;
            ctx->has_mirror_cap = true;
        }
    }
    ctx->base_swap_xy = ctx->has_swap_xy_cap ? display_get_swap_xy(device) : false;
    ctx->base_mirror_x = ctx->has_mirror_cap ? display_get_mirror_x(device) : false;
    ctx->base_mirror_y = ctx->has_mirror_cap ? display_get_mirror_y(device) : false;
    ctx->base_gap_x = ctx->has_set_gap_cap ? display_get_gap_x(device) : 0;
    ctx->base_gap_y = ctx->has_set_gap_cap ? display_get_gap_y(device) : 0;

    lv_display_render_mode_t render_mode;
    size_t buf_size_bytes;

    if (lv_color_format == LV_COLOR_FORMAT_I1) {
        // I1 packs 8 pixels/byte row-wise and LVGL reserves an 8-byte palette header at the
        // buffer's start (see lvgl_display_flush_cb()). Areas cover whole bytes in both
        // directions (see lvgl_display_i1_invalidate_area_event_cb()), so the buffer holds a
        // multiple of 8 rows.
        uint16_t buf_height = config->force_full_frame || config->buffer_height == 0 ? vres : config->buffer_height;
        buf_height = (uint16_t)LV_MIN(LV_ROUND_UP(buf_height, 8), vres);
        size_t pixel_bytes = (size_t)lv_draw_buf_width_to_stride(hres, lv_color_format) * buf_height;
        if (config->sw_rotate) {
            // A 90 or 270 degree rotation makes one logical row vres pixels wide, and an area holds 8 rows
            pixel_bytes = LV_MAX(pixel_bytes, (size_t)lv_draw_buf_width_to_stride(vres, lv_color_format) * LV_MIN(8, hres));
        }
        buf_size_bytes = LV_ROUND_UP(pixel_bytes + 8, LV_DRAW_BUF_ALIGN);
        ctx->buf1 = lvgl_display_alloc_buffer(buf_size_bytes, config->prefer_external_ram);
        if (ctx->buf1 == NULL) {
            delete wrapper;
            return ERROR_OUT_OF_MEMORY;
        }
        ctx->owns_buffers = true;
        render_mode = config->force_full_frame ? LV_DISPLAY_RENDER_MODE_FULL : LV_DISPLAY_RENDER_MODE_PARTIAL;
    } else if (would_bind_fb_direct) {
        display_get_frame_buffer(device, 0, &ctx->buf1);
        if (fb_count > 1) {
            display_get_frame_buffer(device, 1, &ctx->buf2);
        }
        ctx->owns_buffers = false;
        render_mode = LV_DISPLAY_RENDER_MODE_FULL;
        buf_size_bytes = (size_t)hres * vres * bpp;
    } else {
        uint16_t buf_height = config->force_full_frame || ctx->requires_full_width || config->buffer_height == 0
            ? vres : config->buffer_height;
        // A 90 or 270 degree rotation makes one logical row vres pixels wide, and the buffer must hold at least one such row
        const uint16_t min_lines = (uint16_t)((vres + hres - 1) / hres);
        if (buf_height < min_lines) {
            buf_height = min_lines;
        }
        // LVGL rounds the size it needs for an area up to LV_DRAW_BUF_ALIGN
        buf_size_bytes = LV_ROUND_UP((size_t)hres * buf_height * bpp, LV_DRAW_BUF_ALIGN);

        ctx->buf1 = lvgl_display_alloc_buffer(buf_size_bytes, config->prefer_external_ram);
        if (ctx->buf1 == NULL) {
            delete wrapper;
            return ERROR_OUT_OF_MEMORY;
        }
        if (config->double_buffer) {
            ctx->buf2 = lvgl_display_alloc_buffer(buf_size_bytes, config->prefer_external_ram);
            if (ctx->buf2 == NULL) {
                lvgl_display_free_buffer(ctx->buf1);
                delete wrapper;
                return ERROR_OUT_OF_MEMORY;
            }
        }
        ctx->owns_buffers = true;
        // Full-frame panels render in DIRECT mode: LVGL draws only the invalidated areas into the
        // persistent screen-sized buffer, and the present below is still one whole frame, which
        // is what panels with DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME need (ADR 0042). FULL mode
        // would force LVGL to re-render the entire screen for every change. I1 full-frame panels
        // (e-paper/OLED) keep FULL mode: their whole-buffer present relies on LVGL's
        // whole-screen redraw semantics (see the I1 branch above).
        render_mode = config->force_full_frame ? LV_DISPLAY_RENDER_MODE_DIRECT : LV_DISPLAY_RENDER_MODE_PARTIAL;
    }

    ctx->buf_size_bytes = buf_size_bytes;
    ctx->prefer_external_ram = config->prefer_external_ram;

    lv_display_t* disp = lv_display_create(hres, vres);
    if (disp == NULL) {
        if (ctx->owns_buffers) {
            lvgl_display_free_buffer(ctx->buf1);
            lvgl_display_free_buffer(ctx->buf2);
        }
        delete wrapper;
        return ERROR_OUT_OF_MEMORY;
    }

    if (default_dpi != 0) {
        lv_display_set_dpi(disp, default_dpi);
    }

    lvgl_display_apply_theme(disp, device, lv_color_format);

    ctx->render_mode = render_mode;
    lv_display_set_color_format(disp, lv_color_format);
    lv_display_set_buffers(disp, ctx->buf1, ctx->buf2, buf_size_bytes, render_mode);
    lv_display_set_flush_cb(disp, lvgl_display_flush_cb);
    lv_display_set_driver_data(disp, wrapper);
    lv_display_add_event_cb(disp, lvgl_display_rotation_event_cb, LV_EVENT_RESOLUTION_CHANGED, wrapper);
    if (lv_color_format == LV_COLOR_FORMAT_I1 && render_mode == LV_DISPLAY_RENDER_MODE_PARTIAL) {
        lv_display_add_event_cb(disp, lvgl_display_i1_invalidate_area_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    }
    if ((ctx->requires_full_width || ctx->requires_even_area) && render_mode == LV_DISPLAY_RENDER_MODE_PARTIAL) {
        lv_display_add_event_cb(disp, lvgl_display_aligned_invalidate_area_event_cb, LV_EVENT_INVALIDATE_AREA, ctx);
    }
    if (render_mode == LV_DISPLAY_RENDER_MODE_DIRECT) {
        ctx->first_frame_pending = true;
        lv_display_add_event_cb(disp, lvgl_display_first_frame_invalidate_event_cb, LV_EVENT_INVALIDATE_AREA, ctx);
    }

    // Apply once explicitly, independent of whether LV_EVENT_RESOLUTION_CHANGED fires on creation.
    lvgl_display_apply_rotation(wrapper, lv_display_get_rotation(disp));

    *out_display = disp;
    return ERROR_NONE;
}

bool lvgl_display_is_software_rotated(lv_display_t* display) {
    if (display == NULL) {
        return false;
    }
    auto* wrapper = (struct LvglDeviceContext*)lv_display_get_driver_data(display);
    if (wrapper == NULL) {
        return false;
    }
    return ((struct LvglDisplayCtx*)wrapper->context)->sw_rotate;
}

bool lvgl_display_has_internal_rotate_buffer(lv_display_t* display) {
#ifdef ESP_PLATFORM
    if (display == NULL) {
        return false;
    }
    auto* wrapper = (struct LvglDeviceContext*)lv_display_get_driver_data(display);
    if (wrapper == NULL) {
        return false;
    }
    auto* ctx = (struct LvglDisplayCtx*)wrapper->context;
    return (ctx->rotate_buf != NULL && esp_ptr_internal(ctx->rotate_buf)) || lvgl_ppa_uses_internal_memory(ctx->ppa_handle);
#else
    (void)display;
    return false;
#endif
}

void lvgl_display_remove(lv_display_t* display) {
    if (display == NULL) {
        return;
    }

    struct LvglDeviceContext* wrapper = (struct LvglDeviceContext*)lv_display_get_driver_data(display);
    // Return the device to its baseline orientation, so the next owner draws in native coordinates
    // and a later lvgl_display_add() reads the real baseline.
    if (wrapper != NULL) {
        lvgl_display_apply_rotation(wrapper, LV_DISPLAY_ROTATION_0);
    }
    lv_display_delete(display);

    if (wrapper != NULL) {
        struct LvglDisplayCtx* ctx = (struct LvglDisplayCtx*)wrapper->context;
        if (ctx->owns_buffers) {
            if (ctx->buf1 != NULL) {
                lvgl_display_free_buffer(ctx->buf1);
            }
            if (ctx->buf2 != NULL) {
                lvgl_display_free_buffer(ctx->buf2);
            }
        }
        if (ctx->rotate_buf != NULL) {
            lvgl_display_free_buffer(ctx->rotate_buf);
        }
        if (ctx->ppa_handle != NULL) {
            lvgl_ppa_delete(ctx->ppa_handle);
        }
        delete wrapper;
    }
}
