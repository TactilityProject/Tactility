// SPDX-License-Identifier: Apache-2.0
#include <soc/soc_caps.h>
#if SOC_MIPI_DSI_SUPPORTED

#include <drivers/ek79007.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/error.h>
#include <tactility/log.h>

#include <esp_err.h>
#include <esp_ldo_regulator.h>
#include <esp_lcd_ek79007.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cstdlib>

#define TAG "Ek79007"
#define GET_CONFIG(device) (static_cast<const Ek79007Config*>((device)->config))

// Generic lvgl-module display glue (Modules/lvgl-module/source/lvgl_display.c) only ever asks
// for frame buffer index 0 and 1, so caching more than that would be dead weight.
constexpr size_t MAX_CACHED_FRAME_BUFFERS = 2;

struct Ek79007Internal {
    esp_ldo_channel_handle_t ldo_handle;
    esp_lcd_dsi_bus_handle_t dsi_bus_handle;
    esp_lcd_panel_io_handle_t io_handle;
    esp_lcd_panel_handle_t panel_handle;
    bool dma2d_enabled;
    void* frame_buffers[MAX_CACHED_FRAME_BUFFERS];
    uint8_t frame_buffer_count;
    // Size of each buffer in frame_buffers, in bytes - used to range-check whether a given
    // draw_bitmap() color_data pointer is actually one of them (see draw_bitmap() below).
    size_t frame_buffer_size_bytes;
    // Signaled by on_refresh_done once per real scan-out of a whole frame. Only waited on in
    // draw_bitmap() when color_data is one of frame_buffers and avoid_tearing is set - see the
    // comment there for why.
    SemaphoreHandle_t frame_complete_semaphore;
    // Signaled by on_color_trans_done when a draw buffer has been copied into the frame buffer.
    // With DMA2D the copy finishes after esp_lcd_panel_draw_bitmap() returns, and the caller
    // reuses the draw buffer as soon as draw_bitmap() returns.
    SemaphoreHandle_t copy_done_semaphore;
    // Heap-allocated only when the devicetree supplies a custom init_sequence (see
    // parse_init_sequence()) - nullptr otherwise, since the vendor's built-in default sequence
    // needs no parsing. Its .data pointers alias directly into the devicetree's static const
    // byte buffer, so only this struct array itself needs freeing in stop().
    ek79007_lcd_init_cmd_t* parsed_init_cmds;
};

// esp_lcd_dpi_panel's draw_bitmap() has a zero-copy path when color_data is one of the panel's
// own frame buffers (as returned by esp_lcd_dpi_panel_get_frame_buffer()): it just repoints which
// buffer is scanned out and returns almost instantly - well before the DSI peripheral has
// actually finished scanning out the *previous* buffer, let alone started on this one. Callers in
// full/direct LVGL render mode render straight into these real frame buffers, so if draw_bitmap()
// returned that quickly, LVGL would be free to start overwriting the *other* buffer - which may
// still be mid-scanout - producing visible tearing/flashing. on_refresh_done fires once per actual
// whole-frame scan-out completion (continuously, at the panel's refresh rate, independent of
// draw_bitmap calls), so waiting for the next occurrence after each draw_bitmap() genuinely blocks
// until it's safe to start writing into the frame buffers again - unless avoid_tearing is false,
// in which case the caller has opted out of this wait (see the binding property).
static bool on_refresh_done(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* user_ctx) {
    auto* internal = static_cast<Ek79007Internal*>(user_ctx);
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(internal->frame_complete_semaphore, &high_task_woken);
    return high_task_woken == pdTRUE;
}

static int pin_or_unused(const GpioPinSpec& pin) {
    return pin.gpio_controller == nullptr ? -1 : static_cast<int>(pin.pin);
}

// RGB666 has no ESP-IDF 6.1 lcd_color_format_t equivalent (LL only implements RGB565/RGB888),
// so 18bpp is rejected in start() below rather than silently mis-driving the panel.
static lcd_color_format_t color_format_from_bits_per_pixel(uint8_t bits_per_pixel) {
    return bits_per_pixel == 24 ? LCD_COLOR_FMT_RGB888 : LCD_COLOR_FMT_RGB565;
}

// Unpacks the devicetree's flat [cmd, data_len, delay_ms, data_len bytes...] encoding (produced
// by the devicetree compiler's "array" property type - see init-sequence in
// bindings/fitipower,ek79007.yaml) into a heap-allocated ek79007_lcd_init_cmd_t array. Each entry's .data
// points directly into `bytes`, which is the devicetree's static const buffer and outlives the
// device, so no per-entry copy is needed.
static bool parse_init_sequence(const uint8_t* bytes, uint32_t length, ek79007_lcd_init_cmd_t** out_cmds, uint16_t* out_count) {
    uint32_t count = 0;
    for (uint32_t offset = 0; offset < length; count++) {
        if (offset + 3 > length) {
            LOG_E(TAG, "init-sequence truncated: entry header runs past the end of the array");
            return false;
        }
        offset += 3 + bytes[offset + 1];
        if (offset > length) {
            LOG_E(TAG, "init-sequence truncated: entry data runs past the end of the array");
            return false;
        }
    }

    auto* cmds = static_cast<ek79007_lcd_init_cmd_t*>(malloc(count * sizeof(ek79007_lcd_init_cmd_t)));
    if (cmds == nullptr) {
        return false;
    }

    uint32_t offset = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t data_len = bytes[offset + 1];
        cmds[i] = {
            .cmd = bytes[offset],
            .data = data_len > 0 ? &bytes[offset + 3] : nullptr,
            .data_bytes = data_len,
            .delay_ms = bytes[offset + 2],
        };
        offset += 3 + data_len;
    }

    *out_cmds = cmds;
    *out_count = (uint16_t)count;
    return true;
}

static bool on_color_trans_done(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* user_ctx) {
    auto* internal = static_cast<Ek79007Internal*>(user_ctx);
    // Called from the DMA2D interrupt, or from the drawing task when the CPU copies
    if (!xPortInIsrContext()) {
        xSemaphoreGive(internal->copy_done_semaphore);
        return false;
    }
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(internal->copy_done_semaphore, &high_task_woken);
    return high_task_woken == pdTRUE;
}

// ESP-IDF refuses to delete a panel that has DMA2D enabled
static esp_err_t delete_panel(Ek79007Internal* internal) {
    if (internal->dma2d_enabled) {
        const esp_err_t ret = esp_lcd_dpi_panel_disable_dma2d(internal->panel_handle);
        if (ret != ESP_OK) {
            return ret;
        }
        internal->dma2d_enabled = false;
    }
    return esp_lcd_panel_del(internal->panel_handle);
}

// region Driver lifecycle

static error_t start(Device* device) {
    const auto* config = GET_CONFIG(device);
    if (config->bits_per_pixel == 18) {
        LOG_E(TAG, "18bpp (RGB666) is unsupported on this ESP-IDF version");
        return ERROR_NOT_SUPPORTED;
    }

    auto* internal = static_cast<Ek79007Internal*>(malloc(sizeof(Ek79007Internal)));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    internal->parsed_init_cmds = nullptr;
    internal->dma2d_enabled = false;

    const ek79007_lcd_init_cmd_t* init_cmds = nullptr;
    uint16_t init_cmds_size = 0;
    if (config->init_sequence != nullptr && config->init_sequence_length > 0) {
        if (!parse_init_sequence(config->init_sequence, config->init_sequence_length, &internal->parsed_init_cmds, &init_cmds_size)) {
            LOG_E(TAG, "Failed to parse init-sequence property");
            free(internal);
            return ERROR_INVALID_ARGUMENT;
        }
        init_cmds = internal->parsed_init_cmds;
    }

    // The MIPI DSI PHY has no power of its own until this LDO channel is enabled - must happen
    // before the DSI bus is created.
    esp_ldo_channel_config_t ldo_config = {
        .chan_id = config->ldo_channel,
        .voltage_mv = config->ldo_voltage_mv,
        .voltage_stable_delay_us = 0,
        .flags = {},
    };
    if (esp_ldo_acquire_channel(&ldo_config, &internal->ldo_handle) != ESP_OK) {
        LOG_E(TAG, "Failed to acquire LDO channel for MIPI DSI PHY");
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    const esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id = config->dsi_bus_id,
        .num_data_lanes = config->num_data_lanes,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = static_cast<float>(config->lane_bit_rate_mbps),
        .flags = {},
    };
    if (esp_lcd_new_dsi_bus(&bus_config, &internal->dsi_bus_handle) != ESP_OK) {
        LOG_E(TAG, "Failed to create MIPI DSI bus");
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    const esp_lcd_dbi_io_config_t dbi_config = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_dbi(internal->dsi_bus_handle, &dbi_config, &internal->io_handle) != ESP_OK) {
        LOG_E(TAG, "Failed to create panel IO");
        esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    const lcd_color_format_t color_format = color_format_from_bits_per_pixel(config->bits_per_pixel);
    const esp_lcd_dpi_panel_config_t dpi_config = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = static_cast<float>(config->dpi_clock_freq_mhz),
        .in_color_format = color_format,
        .out_color_format = color_format,
        .num_fbs = config->num_fbs,
        .video_timing = {
            .h_size = config->horizontal_resolution,
            .v_size = config->vertical_resolution,
            .hsync_pulse_width = config->hsync_pulse_width,
            .hsync_back_porch = config->hsync_back_porch,
            .hsync_front_porch = config->hsync_front_porch,
            .vsync_pulse_width = config->vsync_pulse_width,
            .vsync_back_porch = config->vsync_back_porch,
            .vsync_front_porch = config->vsync_front_porch,
        },
        .flags = {
            .disable_lp = config->disable_lp,
        },
    };

    ek79007_vendor_config_t vendor_config = {
        .init_cmds = init_cmds,
        .init_cmds_size = init_cmds_size,
        .mipi_config = {
            .dsi_bus = internal->dsi_bus_handle,
            .dpi_config = &dpi_config,
            .lane_num = config->num_data_lanes,
        },
    };

    const esp_lcd_panel_dev_config_t panel_config = {
        .rgb_ele_order = config->bgr_order ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = config->bits_per_pixel,
        .reset_gpio_num = static_cast<gpio_num_t>(pin_or_unused(config->pin_reset)),
        .vendor_config = &vendor_config,
        // EK79007's reset line is fixed active-low in hardware.
        .flags = { .reset_active_high = false },
    };

    if (esp_lcd_new_panel_ek79007(internal->io_handle, &panel_config, &internal->panel_handle) != ESP_OK) {
        LOG_E(TAG, "Failed to create panel");
        esp_lcd_panel_io_del(internal->io_handle);
        esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    if (config->use_dma2d) {
        internal->dma2d_enabled = esp_lcd_dpi_panel_enable_dma2d(internal->panel_handle) == ESP_OK;
    }

    // Bring-up sequence: reset() pulses (or software-resets) the panel and init() pushes
    // init_cmds over the DBI command interface before bringing up the underlying DPI peripheral.
    // swap_xy/set_gap are intentionally not called: the EK79007 driver doesn't override them and
    // the underlying raw DPI panel doesn't implement them either, so both would just fail with
    // ESP_ERR_NOT_SUPPORTED (see DisplayApi below). Every failure path here must clean up fully:
    // unlike stop_device, this is never retried by the kernel if start_device fails (see
    // device_start() in TactilityKernel), so a partial failure here would leak.
    bool ok =
        esp_lcd_panel_reset(internal->panel_handle) == ESP_OK &&
        esp_lcd_panel_init(internal->panel_handle) == ESP_OK &&
        esp_lcd_panel_invert_color(internal->panel_handle, config->invert_color) == ESP_OK &&
        esp_lcd_panel_mirror(internal->panel_handle, config->mirror_x, config->mirror_y) == ESP_OK;

    if (!ok) {
        LOG_E(TAG, "Failed to bring up panel");
        delete_panel(internal);
        esp_lcd_panel_io_del(internal->io_handle);
        esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    internal->frame_buffer_count = 0;
    internal->frame_buffer_size_bytes = (size_t)config->horizontal_resolution * config->vertical_resolution *
        ((config->bits_per_pixel + 7) / 8);
    if (config->num_fbs > 0) {
        // esp_lcd_dpi_panel_get_frame_buffer() is variadic: the number of out-pointer arguments
        // passed must match fb_num exactly, so this can't be a loop.
        size_t fb_num = config->num_fbs < MAX_CACHED_FRAME_BUFFERS ? config->num_fbs : MAX_CACHED_FRAME_BUFFERS;
        esp_err_t ret;
        switch (fb_num) {
            case 1:
                ret = esp_lcd_dpi_panel_get_frame_buffer(internal->panel_handle, 1, &internal->frame_buffers[0]);
                break;
            case 2:
                ret = esp_lcd_dpi_panel_get_frame_buffer(internal->panel_handle, 2, &internal->frame_buffers[0], &internal->frame_buffers[1]);
                break;
            default:
                ret = ESP_OK;
                break;
        }

        if (ret != ESP_OK) {
            LOG_E(TAG, "Failed to get frame buffer(s): %s", esp_err_to_name(ret));
            delete_panel(internal);
            esp_lcd_panel_io_del(internal->io_handle);
            esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
            esp_ldo_release_channel(internal->ldo_handle);
            free(internal->parsed_init_cmds);
            free(internal);
            return ERROR_RESOURCE;
        }
        internal->frame_buffer_count = (uint8_t)fb_num;
    }

    internal->frame_complete_semaphore = xSemaphoreCreateBinary();
    internal->copy_done_semaphore = xSemaphoreCreateBinary();
    if (internal->frame_complete_semaphore == nullptr || internal->copy_done_semaphore == nullptr) {
        if (internal->frame_complete_semaphore != nullptr) {
            vSemaphoreDelete(internal->frame_complete_semaphore);
        }
        if (internal->copy_done_semaphore != nullptr) {
            vSemaphoreDelete(internal->copy_done_semaphore);
        }
        delete_panel(internal);
        esp_lcd_panel_io_del(internal->io_handle);
        esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_OUT_OF_MEMORY;
    }

    esp_lcd_dpi_panel_event_callbacks_t callbacks = {};
    callbacks.on_frame_buf_complete = on_refresh_done;
    callbacks.on_color_trans_done = on_color_trans_done;
    if (esp_lcd_dpi_panel_register_event_callbacks(internal->panel_handle, &callbacks, internal) != ESP_OK) {
        LOG_E(TAG, "Failed to register panel event callbacks");
        vSemaphoreDelete(internal->frame_complete_semaphore);
        vSemaphoreDelete(internal->copy_done_semaphore);
        delete_panel(internal);
        esp_lcd_panel_io_del(internal->io_handle);
        esp_lcd_del_dsi_bus(internal->dsi_bus_handle);
        esp_ldo_release_channel(internal->ldo_handle);
        free(internal->parsed_init_cmds);
        free(internal);
        return ERROR_RESOURCE;
    }

    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));

    if (internal->panel_handle != nullptr) {
        if (delete_panel(internal) != ESP_OK) {
            LOG_E(TAG, "Failed to delete panel");
            return ERROR_RESOURCE;
        }
        internal->panel_handle = nullptr;
    }

    if (internal->io_handle != nullptr) {
        if (esp_lcd_panel_io_del(internal->io_handle) != ESP_OK) {
            LOG_E(TAG, "Failed to delete panel IO");
            return ERROR_RESOURCE;
        }
        internal->io_handle = nullptr;
    }

    if (internal->dsi_bus_handle != nullptr) {
        if (esp_lcd_del_dsi_bus(internal->dsi_bus_handle) != ESP_OK) {
            LOG_E(TAG, "Failed to delete DSI bus");
            return ERROR_RESOURCE;
        }
        internal->dsi_bus_handle = nullptr;
    }

    if (internal->ldo_handle != nullptr) {
        if (esp_ldo_release_channel(internal->ldo_handle) != ESP_OK) {
            LOG_E(TAG, "Failed to release LDO channel");
            return ERROR_RESOURCE;
        }
        internal->ldo_handle = nullptr;
    }

    vSemaphoreDelete(internal->frame_complete_semaphore);
    vSemaphoreDelete(internal->copy_done_semaphore);
    free(internal->parsed_init_cmds);
    free(internal);
    device_set_driver_data(device, nullptr);
    return ERROR_NONE;
}

// endregion

// region DisplayApi

static error_t ek79007_reset(Device* device) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    return esp_lcd_panel_reset(internal->panel_handle) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
}

static error_t ek79007_init(Device* device) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    return esp_lcd_panel_init(internal->panel_handle) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
}

// Only block for scan-out completion when color_data is actually one of the panel's own frame
// buffers (see on_refresh_done's comment above for why that matters) and allow_tearing is not
// set - i.e. this specific call is a zero-copy flip, not a plain CPU copy into the panel's buffer
// from a caller-owned one (e.g. LVGL bound in owned-buffer mode), which has no reuse race to
// guard against and shouldn't pay the up-to-one-frame latency cost for every partial update.
static bool ek79007_color_data_is_frame_buffer(const Ek79007Internal* internal, const void* color_data) {
    const auto* ptr = static_cast<const uint8_t*>(color_data);
    for (uint8_t i = 0; i < internal->frame_buffer_count; i++) {
        const auto* base = static_cast<const uint8_t*>(internal->frame_buffers[i]);
        if (ptr >= base && ptr < base + internal->frame_buffer_size_bytes) {
            return true;
        }
    }
    return false;
}

static error_t ek79007_draw_bitmap(Device* device, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));

    bool is_frame_buffer = ek79007_color_data_is_frame_buffer(internal, color_data);
    bool wait_for_scanout = !GET_CONFIG(device)->allow_tearing && is_frame_buffer;
    if (!is_frame_buffer) {
        xSemaphoreTake(internal->copy_done_semaphore, 0);
    }

    if (esp_lcd_panel_draw_bitmap(internal->panel_handle, x_start, y_start, x_end, y_end, color_data) != ESP_OK) {
        return ERROR_RESOURCE;
    }

    // The caller reuses color_data after this returns, so the copy must be complete
    if (!is_frame_buffer) {
        xSemaphoreTake(internal->copy_done_semaphore, portMAX_DELAY);
    }

    if (wait_for_scanout) {
        // Only a frame that completes after the switch above starts the scan-out of the new buffer, so drop earlier signals
        xSemaphoreTake(internal->frame_complete_semaphore, 0);
        xSemaphoreTake(internal->frame_complete_semaphore, portMAX_DELAY);
    }

    return ERROR_NONE;
}

// Mirror is always implemented by LCD command (MADCTL), unconditionally, by esp_lcd_ek79007 - see
// panel_ek79007_mirror() in esp_lcd_ek79007.c. Unlike esp_lcd_rgb_panel's software rotate_mask
// trick, this isn't tied to draw_bitmap's copy path, so it stays available even when LVGL is
// bound directly onto the panel's own frame buffers.
static error_t ek79007_mirror(Device* device, bool x_axis, bool y_axis) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    return esp_lcd_panel_mirror(internal->panel_handle, x_axis, y_axis) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
}

static bool ek79007_get_mirror_x(Device* device) {
    return GET_CONFIG(device)->mirror_x;
}

static bool ek79007_get_mirror_y(Device* device) {
    return GET_CONFIG(device)->mirror_y;
}

// swap_xy/set_gap are not exposed: esp_lcd_ek79007 doesn't override them and the underlying raw
// MIPI DPI panel doesn't implement them either (esp_lcd_panel_dpi.c never assigns those function
// pointers), so esp_lcd_panel_swap_xy()/set_gap() would just return ESP_ERR_NOT_SUPPORTED.

static error_t ek79007_invert_color(Device* device, bool invert_color_data) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    return esp_lcd_panel_invert_color(internal->panel_handle, invert_color_data) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
}

// disp_on_off and disp_sleep are not exposed: esp_lcd_ek79007 only overrides
// del/init/reset/mirror/invert_color (see esp_lcd_ek79007.c) and the raw DPI panel implements neither.

// bgr_order only selects the panel controller's rgb_ele_order (applied in start(), above) so the
// R/B swap happens on-chip. LVGL always fills the same-layout buffer either way - there's no
// separate "BGR" memory layout to produce, unlike the SPI byte-order swap some other panels need.
static enum DisplayColorFormat ek79007_get_color_format(Device* device) {
    return GET_CONFIG(device)->bits_per_pixel == 24 ? DISPLAY_COLOR_FORMAT_RGB888 : DISPLAY_COLOR_FORMAT_RGB565;
}

static uint16_t ek79007_get_resolution_x(Device* device) {
    return GET_CONFIG(device)->horizontal_resolution;
}

static uint16_t ek79007_get_resolution_y(Device* device) {
    return GET_CONFIG(device)->vertical_resolution;
}

static void ek79007_get_frame_buffer(Device* device, uint8_t index, void** out_buffer) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    *out_buffer = index < internal->frame_buffer_count ? internal->frame_buffers[index] : nullptr;
}

static uint8_t ek79007_get_frame_buffer_count(Device* device) {
    auto* internal = static_cast<Ek79007Internal*>(device_get_driver_data(device));
    return internal->frame_buffer_count;
}

static error_t ek79007_get_backlight(Device* device, Device** backlight) {
    auto* configured_backlight = GET_CONFIG(device)->backlight;
    if (configured_backlight == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    *backlight = configured_backlight;
    return ERROR_NONE;
}

// endregion

static const DisplayApi ek79007_display_api = {
    .capabilities = DISPLAY_CAPABILITY_CAP_MIRROR | DISPLAY_CAPABILITY_INVERT_COLOR |
        DISPLAY_CAPABILITY_BACKLIGHT,
    .reset = ek79007_reset,
    .init = ek79007_init,
    .draw_bitmap = ek79007_draw_bitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = ek79007_mirror,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = ek79007_get_mirror_x,
    .get_mirror_y = ek79007_get_mirror_y,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = ek79007_invert_color,
    .disp_on_off = nullptr,
    .disp_sleep = nullptr,
    .get_color_format = ek79007_get_color_format,
    .get_resolution_x = ek79007_get_resolution_x,
    .get_resolution_y = ek79007_get_resolution_y,
    .get_frame_buffer = ek79007_get_frame_buffer,
    .get_frame_buffer_count = ek79007_get_frame_buffer_count,
    .get_backlight = ek79007_get_backlight,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

Driver ek79007_driver = {
    .name = "ek79007",
    .compatible = (const char*[]) { "fitipower,ek79007", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &ek79007_display_api,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr
};

#endif // SOC_MIPI_DSI_SUPPORTED
