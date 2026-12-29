// SPDX-License-Identifier: Apache-2.0
#include <drivers/st77922.h>
#include <st77922_module.h>

#include "st77922_init_commands.h"

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/esp32_spi.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <esp_err.h>
#include <esp_lcd_panel_commands.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_st77922.h>
#include <esp_memory_utils.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

constexpr auto* TAG = "ST77922";

#define GET_CONFIG(device) (static_cast<const St77922Config*>((device)->config))

// The column address window must start and end on a 4 pixel boundary, or the panel shows garbage.
constexpr int32_t COLUMN_ALIGNMENT = 4;

// Swap XY is not advertised: MADCTL.MV is not validated for this panel, so the LVGL bridge rotates in software.
#define ST77922_STATIC_CAPABILITIES (DISPLAY_CAPABILITY_CAP_MIRROR | DISPLAY_CAPABILITY_CAP_SET_GAP | \
    DISPLAY_CAPABILITY_INVERT_COLOR | DISPLAY_CAPABILITY_ON_OFF)

// The SPI DMA can't read PSRAM fast enough for the QSPI clock: it underflows, and esp_lcd_panel_io_spi
// can't recover from that. Pixels that aren't in internal DMA memory are copied to these buffers first.
constexpr size_t BOUNCE_BUFFER_SIZE = 16 * 1024;
constexpr int BOUNCE_BUFFER_COUNT = 2;
constexpr TickType_t TRANSFER_TIMEOUT = pdMS_TO_TICKS(1000);

// QSPI instructions of the panel. The command goes in bits 8 to 15 of the 24 bit address.
constexpr int QSPI_WRITE_COMMAND = 0x02;
constexpr int QSPI_WRITE_COLOR = 0x32;

struct St77922Internal {
    Device* spi_controller;
    esp_lcd_panel_io_handle_t io_handle;
    esp_lcd_panel_handle_t panel_handle;
    // Given by the SPI ISR once for every completed color transfer
    SemaphoreHandle_t transfer_done;
    // Full-screen copy of the panel content in the panel's byte order. It provides the pixels
    // around a draw region that has to be widened to the column alignment.
    uint8_t* shadow;
    uint8_t* bounce[BOUNCE_BUFFER_COUNT];
    int32_t vertical_resolution;
    int32_t gap_x;
    int32_t gap_y;
    // The columns of the last transfer and the row after it. Its window extends to the bottom of
    // the screen, so a transfer that starts at that row continues with RAMWRC in the same window.
    bool window_valid;
    int32_t window_x_start;
    int32_t window_x_end;
    int32_t window_next_row;
    bool mirror_x;
    bool mirror_y;
    bool draw_failed;
};

static constexpr MemoryPolicy INTERNAL_POLICY = { .required = MEMORY_CAPABILITY_INTERNAL, .desired = 0, .alignment = 0 };
static constexpr MemoryPolicy DMA_POLICY = { .required = MEMORY_CAPABILITY_INTERNAL | MEMORY_CAPABILITY_DMA, .desired = 0, .alignment = 4 };
static constexpr MemoryPolicy SHADOW_POLICY = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 4 };

static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* user_ctx) {
    auto* internal = static_cast<St77922Internal*>(user_ctx);
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(internal->transfer_done, &high_task_woken);
    // esp_lcd_panel_io_spi ignores the return value, so the waiting task would only run at the next tick
    portYIELD_FROM_ISR(high_task_woken);
    return high_task_woken == pdTRUE;
}

static int pin_or_unused(const struct GpioPinSpec& pin) {
    return pin.gpio_controller == nullptr ? -1 : static_cast<int>(pin.pin);
}

static void free_internal(St77922Internal* internal) {
    if (internal->transfer_done != nullptr) {
        vSemaphoreDelete(internal->transfer_done);
    }
    memory_free(internal->shadow);
    for (auto* buffer : internal->bounce) {
        memory_free(buffer);
    }
    memory_free(internal);
}

static bool can_send_directly(const uint8_t* data) {
    return esp_ptr_dma_capable(data) && !esp_ptr_external_ram(data) && (reinterpret_cast<uintptr_t>(data) & 3) == 0;
}

static void copy_rows(uint8_t* destination, size_t destination_stride, const uint8_t* source, size_t source_stride, size_t row_size, int32_t rows) {
    for (int32_t row = 0; row < rows; row++) {
        std::memcpy(destination + static_cast<size_t>(row) * destination_stride, source + static_cast<size_t>(row) * source_stride, row_size);
    }
}

static constexpr int qspi_command(int instruction, int command) {
    return (instruction << 24) | (command << 8);
}

static esp_err_t send_address_range(St77922Internal* internal, int command, int32_t first, int32_t last) {
    const uint8_t range[] = {
        static_cast<uint8_t>(first >> 8),
        static_cast<uint8_t>(first),
        static_cast<uint8_t>(last >> 8),
        static_cast<uint8_t>(last)
    };
    return esp_lcd_panel_io_tx_param(internal->io_handle, qspi_command(QSPI_WRITE_COMMAND, command), range, sizeof(range));
}

// Queues the transfer of rows of pixels for the columns x_start..x_end, from row y_start on.
// A transfer that doesn't continue the previous one sets a new window first.
static esp_err_t queue_rows(St77922Internal* internal, int32_t x_start, int32_t y_start, int32_t x_end, int32_t rows, const uint8_t* pixels) {
    int command = LCD_CMD_RAMWRC;
    if (!internal->window_valid || x_start != internal->window_x_start || x_end != internal->window_x_end || y_start != internal->window_next_row) {
        internal->window_valid = false;
        esp_err_t ret = send_address_range(internal, LCD_CMD_CASET, x_start + internal->gap_x, x_end - 1 + internal->gap_x);
        if (ret == ESP_OK) {
            ret = send_address_range(internal, LCD_CMD_RASET, y_start + internal->gap_y, internal->vertical_resolution - 1 + internal->gap_y);
        }
        if (ret != ESP_OK) {
            return ret;
        }
        command = LCD_CMD_RAMWR;
        internal->window_x_start = x_start;
        internal->window_x_end = x_end;
    }
    const size_t size = static_cast<size_t>(x_end - x_start) * static_cast<size_t>(rows) * 2;
    const esp_err_t ret = esp_lcd_panel_io_tx_color(internal->io_handle, qspi_command(QSPI_WRITE_COLOR, command), pixels, size);
    internal->window_next_row = y_start + rows;
    // After the last row of the window, the panel continues at the top of it
    internal->window_valid = ret == ESP_OK && internal->window_next_row < internal->vertical_resolution;
    return ret;
}

// Sends the region x_start..x_end, y_start..y_end, where row y starts at source + (y - y_start) * source_stride,
// and records it in the shadow. Columns that widen the window to the alignment come from the shadow.
// Blocks until the panel received all of it.
static error_t send_region(St77922Internal* internal, int32_t hres, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const uint8_t* source, size_t source_stride) {
    const int32_t window_x_start = x_start & ~(COLUMN_ALIGNMENT - 1);
    const int32_t window_x_end = (x_end + COLUMN_ALIGNMENT - 1) & ~(COLUMN_ALIGNMENT - 1);
    const size_t row_size = static_cast<size_t>(x_end - x_start) * 2;
    const size_t left_size = static_cast<size_t>(x_start - window_x_start) * 2;
    const size_t right_size = static_cast<size_t>(window_x_end - x_end) * 2;
    const size_t window_row_size = left_size + row_size + right_size;
    const size_t shadow_stride = static_cast<size_t>(hres) * 2;
    uint8_t* shadow_region = internal->shadow + static_cast<size_t>(y_start) * shadow_stride + static_cast<size_t>(x_start) * 2;
    uint32_t transfers = 0;
    error_t result = ERROR_NONE;

    // The bus stays locked until the last transfer completed, because esp_lcd_panel_io_spi
    // doesn't hold the bus for the whole command and data sequence.
    spi_controller_lock(internal->spi_controller);
    if (window_row_size == row_size && source_stride == row_size && can_send_directly(source)) {
        if (queue_rows(internal, x_start, y_start, x_end, y_end - y_start, source) == ESP_OK) {
            transfers = 1;
        } else {
            result = ERROR_RESOURCE;
        }
        // The shadow is updated while the DMA sends the same pixels
        copy_rows(shadow_region, shadow_stride, source, source_stride, row_size, y_end - y_start);
    } else {
        // Bands alternate between the bounce buffers. Before a band's command is sent, the queued transfer
        // completes, so updating the shadow and filling the next buffer overlap a transfer.
        const int32_t rows_per_band = std::max<int32_t>(1, static_cast<int32_t>(BOUNCE_BUFFER_SIZE / window_row_size));
        int buffer_index = 0;
        for (int32_t band_start = y_start; band_start < y_end; band_start += rows_per_band) {
            const int32_t band_rows = std::min(rows_per_band, y_end - band_start);
            const uint8_t* band_source = source + static_cast<size_t>(band_start - y_start) * source_stride;
            uint8_t* band_shadow = shadow_region + static_cast<size_t>(band_start - y_start) * shadow_stride;
            uint8_t* buffer = internal->bounce[buffer_index];
            for (int32_t row = 0; row < band_rows; row++) {
                uint8_t* window_row = buffer + static_cast<size_t>(row) * window_row_size;
                const uint8_t* shadow_row = band_shadow + static_cast<size_t>(row) * shadow_stride;
                std::memcpy(window_row, shadow_row - left_size, left_size);
                std::memcpy(window_row + left_size, band_source + static_cast<size_t>(row) * source_stride, row_size);
                std::memcpy(window_row + left_size + row_size, shadow_row + row_size, right_size);
            }
            if (queue_rows(internal, window_x_start, band_start, window_x_end, band_rows, buffer) != ESP_OK) {
                result = ERROR_RESOURCE;
                break;
            }
            transfers++;
            // Copied from the internal buffer, which is faster to read than a source in PSRAM
            copy_rows(band_shadow, shadow_stride, buffer + left_size, window_row_size, row_size, band_rows);
            buffer_index = (buffer_index + 1) % BOUNCE_BUFFER_COUNT;
        }
    }

    for (uint32_t i = 0; i < transfers; i++) {
        if (xSemaphoreTake(internal->transfer_done, TRANSFER_TIMEOUT) != pdTRUE) {
            result = ERROR_TIMEOUT;
            break;
        }
    }
    spi_controller_unlock(internal->spi_controller);

    if (result != ERROR_NONE && !internal->draw_failed) {
        LOG_E(TAG, "Failed to send (%d,%d)..(%d,%d): %s", (int)x_start, (int)y_start, (int)x_end, (int)y_end, error_to_string(result));
    }
    internal->draw_failed = result != ERROR_NONE;
    return result;
}

// region Driver lifecycle

static error_t start(Device* device) {
    auto* parent = device_get_parent(device);
    check(device_get_type(parent) == &SPI_CONTROLLER_TYPE);

    const auto* spi_config = static_cast<const Esp32SpiConfig*>(parent->config);
    const auto* config = GET_CONFIG(device);

    if (config->horizontal_resolution % COLUMN_ALIGNMENT != 0) {
        LOG_E(TAG, "Horizontal resolution must be a multiple of %d", (int)COLUMN_ALIGNMENT);
        return ERROR_INVALID_ARGUMENT;
    }

    struct GpioPinSpec cs_pin;
    if (esp32_spi_get_cs_pin(device, &cs_pin) != ERROR_NONE) {
        LOG_E(TAG, "Failed to resolve CS pin");
        return ERROR_RESOURCE;
    }

    auto* internal = static_cast<St77922Internal*>(memory_calloc_with_policy(1, sizeof(St77922Internal), &INTERNAL_POLICY));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    internal->spi_controller = parent;
    internal->vertical_resolution = config->vertical_resolution;
    internal->gap_x = config->gap_x;
    internal->gap_y = config->gap_y;
    internal->mirror_x = config->mirror_x;
    internal->mirror_y = config->mirror_y;
    // A window is sent in at most one band per row
    internal->transfer_done = xSemaphoreCreateCounting(config->vertical_resolution, 0);
    const size_t frame_buffer_size = static_cast<size_t>(config->horizontal_resolution) * config->vertical_resolution * 2;
    internal->shadow = static_cast<uint8_t*>(memory_calloc_with_policy(1, frame_buffer_size, &SHADOW_POLICY));
    bool buffers_allocated = internal->transfer_done != nullptr && internal->shadow != nullptr;
    for (auto& buffer : internal->bounce) {
        buffer = static_cast<uint8_t*>(memory_alloc_with_policy(BOUNCE_BUFFER_SIZE, &DMA_POLICY));
        buffers_allocated = buffers_allocated && buffer != nullptr;
    }
    if (!buffers_allocated) {
        LOG_E(TAG, "Failed to allocate buffers");
        free_internal(internal);
        return ERROR_OUT_OF_MEMORY;
    }

    // Built manually because ST77922_PANEL_IO_QSPI_CONFIG() assigns the int -1 to a gpio_num_t, which C++ rejects
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = static_cast<gpio_num_t>(pin_or_unused(cs_pin)),
        .dc_gpio_num = static_cast<gpio_num_t>(-1),
        .spi_mode = 0,
        .pclk_hz = config->pixel_clock_hz,
        .trans_queue_depth = config->transaction_queue_depth,
        .on_color_trans_done = on_color_trans_done,
        .user_ctx = internal,
        .lcd_cmd_bits = 32,
        .lcd_param_bits = 8,
        .cs_ena_pretrans = 0,
        .cs_ena_posttrans = 0,
        .flags = {
            .dc_high_on_cmd = 0,
            .dc_low_on_data = 0,
            .dc_low_on_param = 0,
            .octal_mode = 0,
            .quad_mode = 1,
            .sio_mode = 0,
            // send_window() never passes PSRAM. Direct PSRAM DMA underflows at the QSPI clock.
            .psram_dma_direct = 0,
            .lsb_first = 0,
            .cs_high_active = 0,
        },
    };

    esp_err_t ret = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)spi_config->host, &io_config, &internal->io_handle);
    if (ret != ESP_OK) {
        LOG_E(TAG, "Failed to create panel IO: %s", esp_err_to_name(ret));
        free_internal(internal);
        return ERROR_RESOURCE;
    }

    st77922_vendor_config_t vendor_config = {};
    vendor_config.init_cmds = ST77922_INIT_COMMANDS;
    vendor_config.init_cmds_size = static_cast<uint16_t>(ST77922_INIT_COMMANDS_COUNT);
    vendor_config.flags.use_qspi_interface = 1;

    esp_lcd_panel_dev_config_t panel_config = {
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
        .reset_gpio_num = static_cast<gpio_num_t>(pin_or_unused(config->pin_reset)),
        .vendor_config = &vendor_config,
        .flags = { .reset_active_high = false },
    };

    ret = esp_lcd_new_panel_st77922(internal->io_handle, &panel_config, &internal->panel_handle);
    if (ret != ESP_OK) {
        LOG_E(TAG, "Failed to create panel: %s", esp_err_to_name(ret));
        esp_lcd_panel_io_del(internal->io_handle);
        free_internal(internal);
        return ERROR_RESOURCE;
    }

    spi_controller_lock(internal->spi_controller);
    bool ok = esp_lcd_panel_reset(internal->panel_handle) == ESP_OK &&
        esp_lcd_panel_init(internal->panel_handle) == ESP_OK &&
        esp_lcd_panel_invert_color(internal->panel_handle, config->invert_color) == ESP_OK &&
        esp_lcd_panel_mirror(internal->panel_handle, config->mirror_x, config->mirror_y) == ESP_OK &&
        esp_lcd_panel_disp_on_off(internal->panel_handle, true) == ESP_OK;
    spi_controller_unlock(internal->spi_controller);

    if (!ok) {
        LOG_E(TAG, "Failed to bring up panel");
        esp_lcd_panel_del(internal->panel_handle);
        esp_lcd_panel_io_del(internal->io_handle);
        free_internal(internal);
        return ERROR_RESOURCE;
    }

    device_set_driver_data(device, internal);

    // Wipe the panel memory with the zeroed shadow: the panel keeps its content across a reset of the ESP32-S3
    const int32_t hres = config->horizontal_resolution;
    if (send_region(internal, hres, 0, 0, hres, config->vertical_resolution, internal->shadow, static_cast<size_t>(hres) * 2) != ERROR_NONE) {
        LOG_W(TAG, "Failed to clear panel");
    }

    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));

    spi_controller_lock(internal->spi_controller);
    if (internal->panel_handle != nullptr) {
        if (esp_lcd_panel_del(internal->panel_handle) != ESP_OK) {
            LOG_E(TAG, "Failed to delete panel");
            spi_controller_unlock(internal->spi_controller);
            return ERROR_RESOURCE;
        }
        internal->panel_handle = nullptr;
    }

    if (internal->io_handle != nullptr) {
        if (esp_lcd_panel_io_del(internal->io_handle) != ESP_OK) {
            LOG_E(TAG, "Failed to delete panel IO");
            spi_controller_unlock(internal->spi_controller);
            return ERROR_RESOURCE;
        }
        internal->io_handle = nullptr;
    }
    spi_controller_unlock(internal->spi_controller);

    free_internal(internal);
    device_set_driver_data(device, nullptr);
    return ERROR_NONE;
}

// endregion

// region DisplayApi

static error_t st77922_reset(Device* device) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    const auto* config = GET_CONFIG(device);
    spi_controller_lock(internal->spi_controller);
    internal->window_valid = false;
    error_t result = esp_lcd_panel_reset(internal->panel_handle) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
    spi_controller_unlock(internal->spi_controller);
    if (result == ERROR_NONE) {
        // The reset drops the panel content, so the shadow no longer describes it
        std::memset(internal->shadow, 0, static_cast<size_t>(config->horizontal_resolution) * config->vertical_resolution * 2);
    }
    return result;
}

static error_t st77922_init(Device* device) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    spi_controller_lock(internal->spi_controller);
    internal->window_valid = false;
    error_t result = esp_lcd_panel_init(internal->panel_handle) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
    spi_controller_unlock(internal->spi_controller);
    return result;
}

static error_t st77922_draw_bitmap(Device* device, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    const auto* config = GET_CONFIG(device);
    const int32_t hres = config->horizontal_resolution;
    const int32_t vres = config->vertical_resolution;

    // The source is tightly packed for the requested region, including any part outside the screen
    const auto* source = static_cast<const uint8_t*>(color_data);
    const size_t source_stride = static_cast<size_t>(x_end - x_start) * 2;
    const int32_t visible_x_start = std::max<int32_t>(x_start, 0);
    const int32_t visible_y_start = std::max<int32_t>(y_start, 0);
    x_end = std::min<int32_t>(x_end, hres);
    y_end = std::min<int32_t>(y_end, vres);
    if (visible_x_start >= x_end || visible_y_start >= y_end) {
        return ERROR_NONE;
    }
    source += static_cast<size_t>(visible_y_start - y_start) * source_stride + static_cast<size_t>(visible_x_start - x_start) * 2;
    return send_region(internal, hres, visible_x_start, visible_y_start, x_end, y_end, source, source_stride);
}

static error_t st77922_mirror(Device* device, bool x_axis, bool y_axis) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    spi_controller_lock(internal->spi_controller);
    internal->window_valid = false;
    error_t result = esp_lcd_panel_mirror(internal->panel_handle, x_axis, y_axis) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
    spi_controller_unlock(internal->spi_controller);
    if (result == ERROR_NONE) {
        internal->mirror_x = x_axis;
        internal->mirror_y = y_axis;
    }
    return result;
}

static bool st77922_get_mirror_x(Device* device) {
    return static_cast<St77922Internal*>(device_get_driver_data(device))->mirror_x;
}

static bool st77922_get_mirror_y(Device* device) {
    return static_cast<St77922Internal*>(device_get_driver_data(device))->mirror_y;
}

static error_t st77922_set_gap(Device* device, int32_t x_gap, int32_t y_gap) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    spi_controller_lock(internal->spi_controller);
    internal->gap_x = x_gap;
    internal->gap_y = y_gap;
    internal->window_valid = false;
    spi_controller_unlock(internal->spi_controller);
    return ERROR_NONE;
}

static int32_t st77922_get_gap_x(Device* device) {
    return static_cast<St77922Internal*>(device_get_driver_data(device))->gap_x;
}

static int32_t st77922_get_gap_y(Device* device) {
    return static_cast<St77922Internal*>(device_get_driver_data(device))->gap_y;
}

static error_t st77922_invert_color(Device* device, bool invert_color_data) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    spi_controller_lock(internal->spi_controller);
    internal->window_valid = false;
    error_t result = esp_lcd_panel_invert_color(internal->panel_handle, invert_color_data) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
    spi_controller_unlock(internal->spi_controller);
    return result;
}

static error_t st77922_disp_on_off(Device* device, bool on_off) {
    auto* internal = static_cast<St77922Internal*>(device_get_driver_data(device));
    spi_controller_lock(internal->spi_controller);
    internal->window_valid = false;
    error_t result = esp_lcd_panel_disp_on_off(internal->panel_handle, on_off) == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
    spi_controller_unlock(internal->spi_controller);
    return result;
}

// The panel takes big-endian pixels while the OS is little-endian
static enum DisplayColorFormat st77922_get_color_format(Device*) {
    return DISPLAY_COLOR_FORMAT_RGB565_SWAPPED;
}

static uint16_t st77922_get_resolution_x(Device* device) {
    return GET_CONFIG(device)->horizontal_resolution;
}

static uint16_t st77922_get_resolution_y(Device* device) {
    return GET_CONFIG(device)->vertical_resolution;
}

static error_t st77922_get_backlight(Device* device, Device** backlight) {
    auto* configured_backlight = GET_CONFIG(device)->backlight;
    if (configured_backlight == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    *backlight = configured_backlight;
    return ERROR_NONE;
}

static bool st77922_has_capability(Device* device, uint32_t capability) {
    uint32_t capabilities = ST77922_STATIC_CAPABILITIES;
    if (GET_CONFIG(device)->backlight != nullptr) {
        capabilities |= DISPLAY_CAPABILITY_BACKLIGHT;
    }
    return (capabilities & capability) == capability;
}

static void st77922_get_shape(Device* device, DisplayShape* shape) {
    const auto* config = GET_CONFIG(device);
    *shape = { .shape = config->shape, .corner_radius = config->corner_radius };
}

static const DisplayApi st77922_display_api = {
    .capabilities = ST77922_STATIC_CAPABILITIES,
    .reset = st77922_reset,
    .init = st77922_init,
    .draw_bitmap = st77922_draw_bitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = st77922_mirror,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = st77922_get_mirror_x,
    .get_mirror_y = st77922_get_mirror_y,
    .set_gap = st77922_set_gap,
    .get_gap_x = st77922_get_gap_x,
    .get_gap_y = st77922_get_gap_y,
    .invert_color = st77922_invert_color,
    .disp_on_off = st77922_disp_on_off,
    .disp_sleep = nullptr,
    .get_color_format = st77922_get_color_format,
    .get_resolution_x = st77922_get_resolution_x,
    .get_resolution_y = st77922_get_resolution_y,
    .get_frame_buffer = nullptr,
    .get_frame_buffer_count = nullptr,
    .get_backlight = st77922_get_backlight,
    .has_capability = st77922_has_capability,
    .get_shape = st77922_get_shape,
};

Driver st77922_driver = {
    .name = "st77922",
    .compatible = (const char*[]) { "sitronix,st77922", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &st77922_display_api,
    .device_type = &DISPLAY_TYPE,
    .watch = nullptr,
    .internal = nullptr
};

// endregion
