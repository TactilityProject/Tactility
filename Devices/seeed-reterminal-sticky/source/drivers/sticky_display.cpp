// SPDX-License-Identifier: Apache-2.0
//
// Board-level e-paper display driver for the Seeed reTerminal Sticky: an 800x480 panel with an
// SSD1677 or SSD2677 controller, auto-detected over half-duplex 3-wire SPI (command 0x70, chip
// ID 0x07 selects the SSD2677).
//
// The refresh behavior follows Seeed's official seeed_epaper component (MIT license,
// github.com/Seeed-Projects/OSHW-reTerminal-Sticky, examples/esp-idf/components/seeed_epaper),
// adapted to the Tactility display API:
//   - the controllers run their own OTP waveforms. The SSD2677 picks its waveform by
//     temperature, read from the controller with command 0x40
//   - monochrome full and partial refreshes. A partial refresh of the SSD1677 writes the
//     previous and the current frame to the two RAM planes. The SSD2677 receives an interleaved
//     previous/current comparison frame
//   - the LVGL bridge draws whole MONOCHROME frames that the driver rotates into the panel's
//     plane format
//   - draw_bitmap() only ever runs partial refreshes. The full refreshes that clear ghosting
//     come from refresh(), clear() and failure recovery
//   - the SSD2677 powers down after 5 seconds without updates. The SSD1677 stays powered when
//     idle because its standby sequence wedges the controller with BUSY stuck high
//
// Register-level RAM conventions:
//   - data entry mode 0x01 (X increments, Y decrements)
//   - the RAM address of panel row y is PANEL_HEIGHT - 1 - y
//   - the leftmost pixel of a row sits in the highest bit
//   - a set bit in an image plane drives the pixel white
//
// The MicroSD shares the SPI bus through the sdspi stack, which does not take the SPI
// controller's lock. Every SPI transaction therefore frames the chip-select itself, and the
// controller keeps its RAM address counter across the chunk boundaries.

#include "sticky_display.h"

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/esp32_spi.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

#define TAG "StickyDisplay"
#define GET_CONFIG(device) (static_cast<const StickyDisplayConfig*>((device)->config))

static constexpr int PANEL_WIDTH = 800;
static constexpr int PANEL_HEIGHT = 480;
static constexpr size_t MONO_ROW_BYTES = PANEL_WIDTH / 8;
static constexpr size_t MONO_SIZE = MONO_ROW_BYTES * PANEL_HEIGHT;

// Register values and timing from seeed_epaper (driver/ssd1677.c and driver/ssd2677.c)
static constexpr uint32_t SSD1677_BUSY_TIMEOUT_MS = 8000;
static constexpr uint32_t SSD2677_BUSY_TIMEOUT_MS = 30000;
static constexpr uint16_t SSD1677_RESET_LOW_MS = 10;
static constexpr uint16_t SSD1677_RESET_HIGH_MS = 10;
static constexpr uint16_t SSD2677_RESET_LOW_MS = 20;
static constexpr uint16_t SSD2677_RESET_HIGH_MS = 10;
static constexpr uint8_t SSD2677_CHIP_ID = 0x07;

// seeed_epaper booster soft start (driver/ssd1677.c ssd1677_init_base)
static constexpr uint8_t SOFTSTART[] = { 0xAE, 0xC7, 0xC3, 0xC0, 0x80 };

// SSD2677 OTP init values (driver/ssd2677.c ssd2677_init_otp)
static constexpr uint8_t SSD2677_PSR[] = { 0x2F, 0x0E };
static constexpr uint8_t SSD2677_BOOSTER[] = { 0x0F, 0x8B, 0x93, 0xC1 };
static constexpr uint8_t SSD2677_TIMING[] = { 0x76, 0x76, 0x76, 0x5A, 0x9D, 0x8A, 0x76, 0x62 };
static constexpr uint8_t SSD2677_RESOLUTION[] = { 0x03, 0x20, 0x02, 0xA8 };
static constexpr uint8_t SSD2677_GSST[] = { 0x00, 0x00, 0x00, 0x00 };

// SSD2677 waveform selection by temperature (driver/ssd2677.c, "3D97 V2" OTP tables)
static uint8_t ssd2677_full_waveform_for_temperature(uint8_t temp) {
    if (temp <= 10) return 0xE8;
    if (temp <= 20) return 0xEB;
    if (temp <= 30) return 0xEE;
    if (temp <= 127) return 0xF1;
    return 0xE8;
}

static uint8_t ssd2677_partial_waveform_for_temperature(uint8_t temp) {
    if (temp <= 10) return 0x08;
    if (temp <= 20) return 0x0F;
    if (temp <= 30) return 0x19;
    if (temp <= 127) return 0x23;
    return 0x08;
}

// The idle period before the SSD2677 powers down
static constexpr TickType_t IDLE_STANDBY_TICKS = pdMS_TO_TICKS(5000);

static constexpr size_t SPI_CHUNK_BYTES = 4096;
static constexpr size_t SSD2677_STREAM_IN_BYTES = 512;
static constexpr size_t SSD2677_STREAM_OUT_BYTES = SSD2677_STREAM_IN_BYTES * 2;

enum class PanelModel : uint8_t {
    SSD1677,
    SSD2677,
};

// Which controller mode the register set is prepared for. A mode change or a failure triggers
// a re-init before the next refresh.
enum class PreparedMode : uint8_t {
    NONE,
    FULL,
    PARTIAL,
};

// Columns [x0, x1) of rows [y0, y1) of the panel
struct Region {
    int x0;
    int y0;
    int x1;
    int y1;

    bool empty() const { return x1 <= x0 || y1 <= y0; }
};

static constexpr Region NO_REGION = { PANEL_WIDTH, PANEL_HEIGHT, 0, 0 };

struct StickyDisplayInternal {
    Device* spi_controller;
    spi_device_handle_t spi;
    int pin_dc;
    int pin_reset;
    int pin_busy;
    int pin_cs;
    uint8_t rotation;
    PanelModel model;
    uint8_t busy_level;
    uint32_t busy_timeout_ms;
    PreparedMode prepared_mode;
    // Set when an SPI transfer failed or the panel stayed busy: the next update re-inits and
    // runs a full refresh
    bool update_failed;
    // The next update must be a full refresh (at start, from clear() and refresh(), or after
    // a failure)
    bool needs_full;
    // The controller is powered down while idle (SSD2677 only)
    bool standby;
    // SSD2677 OTP init has run since the last reset/deep sleep
    bool ssd2677_initialized;
    // SSD2677 keeps its analog supply enabled across mono refreshes
    bool ssd2677_powered;
    // One immediate retry after a failed refresh, so the panel does not sit half-driven until
    // the next LVGL update
    unsigned retries;
    // Result of the last blocking clear request, read by the requester after request_done
    error_t request_result;
    TaskHandle_t task;
    SemaphoreHandle_t request_mutex;
    SemaphoreHandle_t request_done;
    SemaphoreHandle_t frame_mutex;
    portMUX_TYPE lock;
    volatile bool exited;
    // Rows of the panel with changes not yet picked up by the task, guarded by lock
    Region dirty;
    // 1 bpp frame that draw_bitmap() fills in native panel orientation, guarded by
    // frame_mutex. The worker swaps it with frame before the next refresh
    uint8_t* incoming;
    // Set when incoming holds a new frame, guarded by frame_mutex
    volatile bool frame_new;
    // 1 bpp frame the worker streams to the panel, bit set = white
    uint8_t* frame;
    // 1 bpp frame the panel shows, used for partial comparison frames
    uint8_t* previous;
    // Bounce buffer for SPI transfers in internal DMA capable memory
    uint8_t* transfer;
    // Interleave scratch for the SSD2677 comparison frames
    uint8_t* stream;
};

static constexpr uint32_t CMD_UPDATE = 1U << 0;
static constexpr uint32_t CMD_CLEAR = 1U << 1;
static constexpr uint32_t CMD_REFRESH = 1U << 2;
static constexpr uint32_t CMD_SLEEP = 1U << 3;
static constexpr uint32_t CMD_WAKE = 1U << 4;
static constexpr uint32_t CMD_EXIT = 1U << 5;
static constexpr uint32_t CMD_RESET = 1U << 6;

extern "C" {

// region Low-level SPI and pins

// Sends the data as self-contained SPI transactions with the chip-select framed around each
// chunk. The MicroSD shares the bus through the sdspi stack, which does not take the SPI
// controller's lock, so between the chunks of one stream other traffic can interleave. With
// the chip-select high between chunks that traffic cannot reach the panel, and the controller
// keeps its RAM address counter across the chunk boundaries.
static void stream_bytes(StickyDisplayInternal* internal, int dc_level, const uint8_t* data, size_t length) {
    while (length > 0 && !internal->update_failed) {
        const size_t chunk = std::min(length, SPI_CHUNK_BYTES);
        memcpy(internal->transfer, data, chunk);
        gpio_set_level(static_cast<gpio_num_t>(internal->pin_cs), 0);
        gpio_set_level(static_cast<gpio_num_t>(internal->pin_dc), dc_level);
        spi_transaction_t transaction = {};
        transaction.length = chunk * 8;
        transaction.tx_buffer = internal->transfer;
        if (spi_device_polling_transmit(internal->spi, &transaction) != ESP_OK) {
            LOG_E(TAG, "SPI transmit failed");
            internal->update_failed = true;
        }
        gpio_set_level(static_cast<gpio_num_t>(internal->pin_cs), 1);
        data += chunk;
        length -= chunk;
    }
}

static void write_command(StickyDisplayInternal* internal, uint8_t command, const uint8_t* data = nullptr, size_t length = 0) {
    if (internal->update_failed) return;
    stream_bytes(internal, 0, &command, 1);
    if (length > 0) {
        stream_bytes(internal, 1, data, length);
    }
}

static void write_reg8(StickyDisplayInternal* internal, uint8_t command, uint8_t value) {
    write_command(internal, command, &value, 1);
}

static void wait_busy(StickyDisplayInternal* internal, const char* phase);
static void reset_panel(StickyDisplayInternal* internal, uint32_t low_ms, uint32_t high_ms);

static void wait_busy(StickyDisplayInternal* internal, const char* phase) {
    if (internal->update_failed) return;
    // The busy line asserts shortly after a command
    vTaskDelay(pdMS_TO_TICKS(2));
    const TickType_t start = xTaskGetTickCount();
    while (gpio_get_level(static_cast<gpio_num_t>(internal->pin_busy)) == internal->busy_level) {
        if (xTaskGetTickCount() - start > pdMS_TO_TICKS(internal->busy_timeout_ms)) {
            LOG_W(TAG, "Timeout waiting for panel (%s)", phase);
            internal->update_failed = true;
            internal->prepared_mode = PreparedMode::NONE;
            // A controller that ends up in this state only releases on a hardware reset
            if (internal->model == PanelModel::SSD2677) {
                reset_panel(internal, SSD2677_RESET_LOW_MS, SSD2677_RESET_HIGH_MS);
            } else {
                reset_panel(internal, SSD1677_RESET_LOW_MS, SSD1677_RESET_HIGH_MS);
            }
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// Reads one byte over the shared data line. Requires SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE.
static bool read_data(StickyDisplayInternal* internal, uint8_t* data) {
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_cs), 0);
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_dc), 1);

    spi_transaction_t transaction = {};
    transaction.flags = SPI_TRANS_USE_RXDATA;
    transaction.rxlength = 8;
    const bool ok = spi_device_polling_transmit(internal->spi, &transaction) == ESP_OK;
    *data = transaction.rx_data[0];

    gpio_set_level(static_cast<gpio_num_t>(internal->pin_cs), 1);
    return ok;
}

static void reset_panel(StickyDisplayInternal* internal, uint32_t low_ms, uint32_t high_ms) {
    // The reset turns the analog part off
    internal->ssd2677_powered = false;
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_reset), 0);
    vTaskDelay(pdMS_TO_TICKS(low_ms));
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_reset), 1);
    vTaskDelay(pdMS_TO_TICKS(high_ms));
}

static void configure_gpio(const StickyDisplayInternal* internal) {
    gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << internal->pin_dc) | (1ULL << internal->pin_cs) | (1ULL << internal->pin_reset),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&outputs);
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_cs), 1);
    gpio_set_level(static_cast<gpio_num_t>(internal->pin_reset), 1);

    gpio_config_t input = {
        .pin_bit_mask = 1ULL << internal->pin_busy,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&input);
}

// endregion

// region SSD1677 controller (seeed_epaper driver/ssd1677.c)

// RAM window for columns [x0, x1) of rows [y0, y1) of the panel. The RAM address of panel row y
// is PANEL_HEIGHT - 1 - y and the address counter counts down.
static void ssd1677_set_window(StickyDisplayInternal* internal, int x0, int y0, int x1, int y1) {
    const int first = PANEL_HEIGHT - 1 - y0;
    const int last = PANEL_HEIGHT - y1;
    const uint8_t ram_x[] = {
        static_cast<uint8_t>(x0),
        static_cast<uint8_t>(x0 >> 8),
        static_cast<uint8_t>((x1 - 1) & 0xFF),
        static_cast<uint8_t>((x1 - 1) >> 8),
    };
    const uint8_t ram_y[] = {
        static_cast<uint8_t>(first & 0xFF),
        static_cast<uint8_t>(first >> 8),
        static_cast<uint8_t>(last & 0xFF),
        static_cast<uint8_t>(last >> 8),
    };
    const uint8_t cursor_x[] = {
        static_cast<uint8_t>(x0),
        static_cast<uint8_t>(x0 >> 8),
    };
    const uint8_t cursor_y[] = {
        static_cast<uint8_t>(first & 0xFF),
        static_cast<uint8_t>(first >> 8),
    };
    write_command(internal, 0x44, ram_x, sizeof(ram_x));
    write_command(internal, 0x45, ram_y, sizeof(ram_y));
    write_command(internal, 0x4E, cursor_x, sizeof(cursor_x));
    write_command(internal, 0x4F, cursor_y, sizeof(cursor_y));
}

// Register init from seeed_epaper driver/ssd1677.c init_base(). A full refresh also boots the
// panel with 0x12. A partial refresh only reprograms the registers.
static void ssd1677_init_mode(StickyDisplayInternal* internal, bool full) {
    reset_panel(internal, SSD1677_RESET_LOW_MS, SSD1677_RESET_HIGH_MS);
    wait_busy(internal, "reset");
    if (full) {
        write_command(internal, 0x12);
        wait_busy(internal, "boot");
    }
    write_reg8(internal, 0x18, 0x80);
    // Border waveform: drives the border to the frame color on full refreshes and holds it on
    // partial refreshes
    write_reg8(internal, 0x3C, full ? 0x01 : 0x80);
    write_command(internal, 0x0C, SOFTSTART, sizeof(SOFTSTART));
    const uint8_t driver_output[] = {
        static_cast<uint8_t>((PANEL_HEIGHT - 1) & 0xFF),
        static_cast<uint8_t>((PANEL_HEIGHT - 1) >> 8),
        0x02,
    };
    write_command(internal, 0x01, driver_output, sizeof(driver_output));
    // Data entry mode: X increments, Y decrements
    write_reg8(internal, 0x11, 0x01);
    ssd1677_set_window(internal, 0, 0, PANEL_WIDTH, PANEL_HEIGHT);
    wait_busy(internal, "init");
}

static void ssd1677_refresh_full(StickyDisplayInternal* internal, const uint8_t* frame) {
    ssd1677_set_window(internal, 0, 0, PANEL_WIDTH, PANEL_HEIGHT);
    write_command(internal, 0x26);
    stream_bytes(internal, 1, frame, MONO_SIZE);
    ssd1677_set_window(internal, 0, 0, PANEL_WIDTH, PANEL_HEIGHT);
    write_command(internal, 0x24);
    stream_bytes(internal, 1, frame, MONO_SIZE);
    // Keep the analog supply and internal clock enabled after the refresh
    write_reg8(internal, 0x22, 0xF4);
    write_command(internal, 0x20);
    wait_busy(internal, "full refresh");
}

// Partial refresh of rows [y0, y1). The previous frame goes to the 0x26 plane and the current
// frame to the 0x24 plane. Afterwards both planes hold the shown content for the next
// comparison.
static void ssd1677_refresh_partial(StickyDisplayInternal* internal, int y0, int y1) {
    const size_t offset = static_cast<size_t>(y0) * MONO_ROW_BYTES;
    const size_t length = static_cast<size_t>(y1 - y0) * MONO_ROW_BYTES;
    ssd1677_set_window(internal, 0, y0, PANEL_WIDTH, y1);
    write_command(internal, 0x26);
    stream_bytes(internal, 1, internal->previous + offset, length);
    ssd1677_set_window(internal, 0, y0, PANEL_WIDTH, y1);
    write_command(internal, 0x24);
    stream_bytes(internal, 1, internal->frame + offset, length);
    // Use both RAM planes for the partial window
    const uint8_t update_control[] = { 0x00, 0x00 };
    write_command(internal, 0x21, update_control, sizeof(update_control));
    write_reg8(internal, 0x22, 0xFC);
    write_command(internal, 0x20);
    wait_busy(internal, "partial refresh");
    if (internal->update_failed) return;

    // Sync both planes with the shown content
    ssd1677_set_window(internal, 0, y0, PANEL_WIDTH, y1);
    write_command(internal, 0x24);
    stream_bytes(internal, 1, internal->frame + offset, length);
    ssd1677_set_window(internal, 0, y0, PANEL_WIDTH, y1);
    write_command(internal, 0x26);
    stream_bytes(internal, 1, internal->frame + offset, length);
}

// endregion

// region SSD2677 controller (seeed_epaper driver/ssd2677.c)

// OTP init from seeed_epaper driver/ssd2677.c, run before a refresh when the register state is
// unknown
static void ssd2677_init_otp(StickyDisplayInternal* internal) {
    reset_panel(internal, SSD2677_RESET_LOW_MS, SSD2677_RESET_HIGH_MS);
    wait_busy(internal, "reset");
    write_command(internal, 0x00, SSD2677_PSR, sizeof(SSD2677_PSR));
    wait_busy(internal, "PSR");
    write_command(internal, 0x06, SSD2677_BOOSTER, sizeof(SSD2677_BOOSTER));
    write_reg8(internal, 0xE7, 0xC1);
    write_reg8(internal, 0x30, 0x08);
    write_reg8(internal, 0x50, 0x77);
    write_command(internal, 0x62, SSD2677_TIMING, sizeof(SSD2677_TIMING));
    write_command(internal, 0x61, SSD2677_RESOLUTION, sizeof(SSD2677_RESOLUTION));
    write_reg8(internal, 0xE0, 0x10);
    write_command(internal, 0x65, SSD2677_GSST, sizeof(SSD2677_GSST));
    write_reg8(internal, 0xE9, 0x01);
    wait_busy(internal, "init");
    internal->ssd2677_initialized = true;
}

// Waveform temperature from the controller's internal sensor (command 0x40)
static void ssd2677_read_temperature(StickyDisplayInternal* internal, uint8_t* temperature) {
    write_command(internal, 0x40);
    wait_busy(internal, "temperature");
    uint8_t value = 0;
    if (read_data(internal, &value)) {
        *temperature = value;
    }
    if (internal->update_failed) {
        *temperature = 20;
    }
}

static void ssd2677_latch_waveform(StickyDisplayInternal* internal, uint8_t waveform) {
    write_reg8(internal, 0xE0, 0x12);
    write_reg8(internal, 0xE6, waveform);
    write_command(internal, 0xA5);
    wait_busy(internal, "waveform latch");
    vTaskDelay(pdMS_TO_TICKS(10));
}

// Packs 8 mono pixels (bit set = white) into the controller's 2 bpp format
static void pack_mono_byte_to_2bpp(uint8_t mono, uint8_t* out) {
    out[0] = 0;
    out[1] = 0;
    for (uint8_t i = 0; i < 8; i++) {
        const uint8_t pair = ((mono >> (7 - i)) & 0x01) != 0 ? 0x03 : 0x00;
        if (i < 4) {
            out[0] |= static_cast<uint8_t>(pair << (6 - i * 2));
        } else {
            out[1] |= static_cast<uint8_t>(pair << (14 - i * 2));
        }
    }
}

// Packs one previous and one current pixel into the comparison format of the controller
static void pack_interleave(uint8_t high_plane, uint8_t low_plane, uint8_t* out) {
    out[0] = 0;
    out[1] = 0;
    for (uint8_t i = 0; i < 8; i++) {
        const uint8_t pair = static_cast<uint8_t>(
            (((high_plane >> (7 - i)) & 0x01) << 1) |
            ((low_plane >> (7 - i)) & 0x01)
        );
        if (i < 4) {
            out[0] |= static_cast<uint8_t>(pair << (6 - i * 2));
        } else {
            out[1] |= static_cast<uint8_t>(pair << (14 - i * 2));
        }
    }
}

// Streams a packed 1 bpp frame of the panel as 2 bpp data through command 0x10
static void ssd2677_stream(StickyDisplayInternal* internal, bool interleave) {
    write_command(internal, 0x10);
    for (size_t offset = 0; offset < MONO_SIZE && !internal->update_failed; offset += SSD2677_STREAM_IN_BYTES) {
        const size_t count = std::min(SSD2677_STREAM_IN_BYTES, MONO_SIZE - offset);
        for (size_t i = 0; i < count; i++) {
            if (interleave) {
                pack_interleave(internal->previous[offset + i], internal->frame[offset + i], internal->stream + i * 2);
            } else {
                pack_mono_byte_to_2bpp(internal->frame[offset + i], internal->stream + i * 2);
            }
        }
        stream_bytes(internal, 1, internal->stream, count * 2);
    }
}

// Power up before the refresh and drive the panel. Mono full and partial refreshes keep the
// analog supply enabled afterwards.
static void ssd2677_power_refresh(StickyDisplayInternal* internal) {
    if (!internal->ssd2677_powered) {
        write_command(internal, 0x04);
        wait_busy(internal, "power on");
        internal->ssd2677_powered = true;
    }
    const uint8_t zero = 0x00;
    write_command(internal, 0x12, &zero, 1);
    wait_busy(internal, "refresh");
}

static void ssd2677_refresh_full(StickyDisplayInternal* internal) {
    if (!internal->ssd2677_initialized) {
        ssd2677_init_otp(internal);
    }
    if (internal->update_failed) return;

    uint8_t temperature = 20;
    ssd2677_read_temperature(internal, &temperature);
    ssd2677_latch_waveform(internal, ssd2677_full_waveform_for_temperature(temperature));
    ssd2677_stream(internal, false);
    if (internal->update_failed) return;
    ssd2677_power_refresh(internal);
}

static void ssd2677_refresh_partial(StickyDisplayInternal* internal) {
    if (!internal->ssd2677_initialized) {
        ssd2677_init_otp(internal);
    }
    if (internal->update_failed) return;

    uint8_t temperature = 20;
    ssd2677_read_temperature(internal, &temperature);
    ssd2677_latch_waveform(internal, ssd2677_partial_waveform_for_temperature(temperature));
    ssd2677_stream(internal, true);
    if (internal->update_failed) return;
    ssd2677_power_refresh(internal);
}

// endregion

// region Panel operations

// Powers the controller down when idle. The SSD1677 stays powered because its standby sequence
// wedges the controller with BUSY stuck high.
static void enter_standby(StickyDisplayInternal* internal) {
    if (internal->standby) return;
    if (internal->model != PanelModel::SSD2677) return;
    internal->standby = true;
    if (!internal->ssd2677_powered) return;
    spi_controller_lock(internal->spi_controller);
    const uint8_t zero = 0x00;
    write_command(internal, 0x02, &zero, 1);
    wait_busy(internal, "power off");
    internal->ssd2677_powered = false;
    spi_controller_unlock(internal->spi_controller);
}

static void exit_standby(StickyDisplayInternal* internal) {
    if (!internal->standby) return;
    internal->standby = false;
    // The SSD2677 powers up on the next refresh
}

// Makes sure the register set matches the requested mode before a refresh runs
static void ensure_prepared(StickyDisplayInternal* internal, PreparedMode mode) {
    exit_standby(internal);
    if (internal->update_failed) return;
    if (internal->prepared_mode == mode) return;

    if (internal->model == PanelModel::SSD2677) {
        ssd2677_init_otp(internal);
    } else {
        ssd1677_init_mode(internal, mode == PreparedMode::FULL);
    }
    internal->prepared_mode = mode;
}

// Retries a failed refresh once, so the panel does not sit half-driven until the next LVGL
// update
static void retry_after_failure(StickyDisplayInternal* internal) {
    if (internal->retries >= 1) {
        internal->retries = 0;
        return;
    }
    internal->retries++;
    xTaskNotify(internal->task, CMD_UPDATE, eSetBits);
}

/** Drives the whole panel to the current frame with a full refresh */
static void run_full_refresh(StickyDisplayInternal* internal) {
    internal->update_failed = false;
    spi_controller_lock(internal->spi_controller);
    ensure_prepared(internal, PreparedMode::FULL);
    if (!internal->update_failed) {
        if (internal->model == PanelModel::SSD2677) {
            ssd2677_refresh_full(internal);
        } else {
            ssd1677_refresh_full(internal, internal->frame);
        }
    }
    spi_controller_unlock(internal->spi_controller);

    if (internal->update_failed) {
        LOG_E(TAG, "Full refresh failed");
        internal->needs_full = true;
        internal->prepared_mode = PreparedMode::NONE;
        internal->ssd2677_initialized = false;
        retry_after_failure(internal);
        return;
    }
    internal->retries = 0;
    memcpy(internal->previous, internal->frame, MONO_SIZE);
    internal->needs_full = false;
}

/** Runs a partial refresh of the dirty rows */
static void run_partial_refresh(StickyDisplayInternal* internal, const Region& region) {
    internal->update_failed = false;
    spi_controller_lock(internal->spi_controller);
    ensure_prepared(internal, PreparedMode::PARTIAL);
    if (!internal->update_failed) {
        if (internal->model == PanelModel::SSD2677) {
            ssd2677_refresh_partial(internal);
        } else {
            ssd1677_refresh_partial(internal, region.y0, region.y1);
        }
    }
    spi_controller_unlock(internal->spi_controller);

    if (internal->update_failed) {
        LOG_E(TAG, "Partial refresh failed");
        internal->needs_full = true;
        internal->prepared_mode = PreparedMode::NONE;
        internal->ssd2677_initialized = false;
        retry_after_failure(internal);
        return;
    }
    internal->retries = 0;
    if (internal->model == PanelModel::SSD2677) {
        // The controller shows the whole frame after a partial refresh, so the previous frame
        // tracks all of it
        memcpy(internal->previous, internal->frame, MONO_SIZE);
    } else {
        // The previous frame tracks the rows that were sent. Rows outside them keep their
        // content, which matches the panel, also when another draw changed them after the
        // dirty region was taken
        const size_t offset = static_cast<size_t>(region.y0) * MONO_ROW_BYTES;
        const size_t length = static_cast<size_t>(region.y1 - region.y0) * MONO_ROW_BYTES;
        memcpy(internal->previous + offset, internal->frame + offset, length);
    }
}

// endregion

// region DisplayApi helpers

// Display coordinates to native panel coordinates. The display is the panel turned
// counter-clockwise by the rotation, like LV_DISPLAY_ROTATION_*.
static inline void to_native(uint8_t rotation, int u, int v, int* x, int* y) {
    switch (rotation) {
        case 1:
            *x = v;
            *y = PANEL_HEIGHT - 1 - u;
            break;
        case 2:
            *x = PANEL_WIDTH - 1 - u;
            *y = PANEL_HEIGHT - 1 - v;
            break;
        case 3:
            *x = PANEL_WIDTH - 1 - v;
            *y = u;
            break;
        default:
            *x = u;
            *y = v;
            break;
    }
}

static bool swaps_axes(uint8_t rotation) {
    return rotation == 1 || rotation == 3;
}

static void notify_task(StickyDisplayInternal* internal, uint32_t command) {
    xTaskNotify(internal->task, command, eSetBits);
}

// Takes the frame that draw_bitmap() prepared, if there is one
static void take_frame(StickyDisplayInternal* internal) {
    xSemaphoreTake(internal->frame_mutex, portMAX_DELAY);
    if (internal->frame_new) {
        uint8_t* swap = internal->frame;
        internal->frame = internal->incoming;
        internal->incoming = swap;
        internal->frame_new = false;
    }
    xSemaphoreGive(internal->frame_mutex);
}

static error_t clear_blocking(StickyDisplayInternal* internal) {
    xSemaphoreTake(internal->request_mutex, portMAX_DELAY);
    notify_task(internal, CMD_CLEAR);
    xSemaphoreTake(internal->request_done, portMAX_DELAY);
    xSemaphoreGive(internal->request_mutex);
    return internal->request_result;
}

// endregion

// region DisplayApi

static error_t sticky_display_reset(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    notify_task(internal, CMD_RESET);
    return ERROR_NONE;
}

static error_t sticky_display_init(Device*) {
    return ERROR_NONE;
}

// The LVGL bridge draws whole frames with this format. The frame is rotated into the panel's
// plane format, where a set bit drives the pixel white.
static error_t sticky_display_draw_bitmap(Device* device, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    const uint8_t rotation = internal->rotation;
    const int32_t width = x_end - x_start;
    const size_t source_row_bytes = static_cast<size_t>((width + 7) / 8);
    const auto* source = static_cast<const uint8_t*>(color_data);

    xSemaphoreTake(internal->frame_mutex, portMAX_DELAY);
    uint8_t* target = internal->incoming;
    memset(target, 0, MONO_SIZE);
    for (int32_t v = y_start; v < y_end; v++) {
        const uint8_t* source_row = source + static_cast<size_t>(v - y_start) * source_row_bytes;
        for (int32_t u = x_start; u < x_end; u++) {
            const uint8_t byte = source_row[(u - x_start) >> 3];
            if ((byte & (0x80 >> ((u - x_start) & 7))) == 0) continue;
            int x, y;
            to_native(rotation, u, v, &x, &y);
            target[static_cast<size_t>(y) * MONO_ROW_BYTES + (x >> 3)] |= static_cast<uint8_t>(0x80 >> (x & 7));
        }
    }
    internal->frame_new = true;
    xSemaphoreGive(internal->frame_mutex);

    int x0, ya, x1, yb;
    to_native(rotation, x_start, y_start, &x0, &ya);
    to_native(rotation, x_end - 1, y_end - 1, &x1, &yb);
    portENTER_CRITICAL(&internal->lock);
    Region& dirty = internal->dirty;
    dirty.x0 = std::min({ dirty.x0, x0, x1 });
    dirty.x1 = std::max({ dirty.x1, x0 + 1, x1 + 1 });
    dirty.y0 = std::min({ dirty.y0, ya, yb });
    dirty.y1 = std::max({ dirty.y1, ya + 1, yb + 1 });
    portEXIT_CRITICAL(&internal->lock);
    notify_task(internal, CMD_UPDATE);
    return ERROR_NONE;
}

/** Flashes the panel to white */
static error_t sticky_display_clear(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    clear_blocking(internal);
    return ERROR_NONE;
}

/** Flashes the panel and draws the content again, which removes ghosting */
static error_t sticky_display_refresh(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    notify_task(internal, CMD_REFRESH);
    return ERROR_NONE;
}

static error_t sticky_display_disp_on_off(Device* device, bool on_off) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    notify_task(internal, on_off ? CMD_WAKE : CMD_SLEEP);
    return ERROR_NONE;
}

static DisplayColorFormat sticky_display_get_color_format(Device*) {
    return DISPLAY_COLOR_FORMAT_MONOCHROME;
}

static uint16_t sticky_display_get_resolution_x(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    return swaps_axes(internal->rotation) ? PANEL_HEIGHT : PANEL_WIDTH;
}

static uint16_t sticky_display_get_resolution_y(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));
    return swaps_axes(internal->rotation) ? PANEL_WIDTH : PANEL_HEIGHT;
}

// endregion

static constexpr DisplayApi sticky_display_api = {
    // draw_bitmap() converts into its own buffer and never DMAs from the given pointer
    .capabilities = DISPLAY_CAPABILITY_ON_OFF | DISPLAY_CAPABILITY_SLOW_REFRESH |
                    DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME,
    .reset = sticky_display_reset,
    .init = sticky_display_init,
    .draw_bitmap = sticky_display_draw_bitmap,
    .clear = sticky_display_clear,
    .refresh = sticky_display_refresh,
    .mirror = nullptr,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = nullptr,
    .get_mirror_y = nullptr,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = nullptr,
    .disp_on_off = sticky_display_disp_on_off,
    .disp_sleep = nullptr,
    .get_color_format = sticky_display_get_color_format,
    .get_resolution_x = sticky_display_get_resolution_x,
    .get_resolution_y = sticky_display_get_resolution_y,
    .get_frame_buffer = nullptr,
    .get_frame_buffer_count = nullptr,
    .get_backlight = nullptr,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

// region Worker task

static void display_task(void* arg) {
    auto* internal = static_cast<StickyDisplayInternal*>(arg);
    bool standby_active = false;

    while (true) {
        uint32_t commands = 0;
        const TickType_t timeout = standby_active ? portMAX_DELAY : IDLE_STANDBY_TICKS;
        const bool notified = xTaskNotifyWait(0, UINT32_MAX, &commands, timeout) == pdTRUE;

        if (commands & CMD_EXIT) {
            break;
        }

        if (commands & (CMD_CLEAR | CMD_REFRESH | CMD_UPDATE)) {
            standby_active = false;
        }

        if (commands & CMD_SLEEP) {
            enter_standby(internal);
            standby_active = true;
        }
        if (commands & CMD_WAKE) {
            exit_standby(internal);
            standby_active = false;
        }

        if (commands & CMD_RESET) {
            internal->update_failed = false;
            spi_controller_lock(internal->spi_controller);
            if (internal->model == PanelModel::SSD2677) {
                reset_panel(internal, SSD2677_RESET_LOW_MS, SSD2677_RESET_HIGH_MS);
            } else {
                reset_panel(internal, SSD1677_RESET_LOW_MS, SSD1677_RESET_HIGH_MS);
            }
            wait_busy(internal, "reset");
            spi_controller_unlock(internal->spi_controller);
            internal->prepared_mode = PreparedMode::NONE;
            internal->ssd2677_initialized = false;
            internal->needs_full = true;
        }

        if (commands & CMD_CLEAR) {
            xSemaphoreTake(internal->frame_mutex, portMAX_DELAY);
            memset(internal->frame, 0xFF, MONO_SIZE);
            memset(internal->incoming, 0xFF, MONO_SIZE);
            internal->frame_new = false;
            xSemaphoreGive(internal->frame_mutex);
            run_full_refresh(internal);
            internal->request_result = internal->update_failed ? ERROR_RESOURCE : ERROR_NONE;
            xSemaphoreGive(internal->request_done);
        }

        if (commands & CMD_REFRESH) {
            internal->needs_full = true;
        }

        if (!(commands & (CMD_CLEAR | CMD_REFRESH | CMD_UPDATE))) {
            // Idle: the SSD2677 powers down once the idle period passed
            if (!notified && !standby_active) {
                enter_standby(internal);
                standby_active = true;
            }
            continue;
        }

        Region pending;
        portENTER_CRITICAL(&internal->lock);
        pending = internal->dirty;
        internal->dirty = NO_REGION;
        portEXIT_CRITICAL(&internal->lock);

        take_frame(internal);
        if (internal->needs_full || !pending.empty()) {
            if (internal->needs_full || pending.empty()) {
                run_full_refresh(internal);
            } else {
                run_partial_refresh(internal, pending);
            }
        }
    }

    internal->exited = true;
    vTaskDelete(nullptr);
}

// endregion

// region Driver lifecycle

static void destroy(StickyDisplayInternal* internal) {
    if (internal->spi != nullptr) spi_bus_remove_device(internal->spi);
    if (internal->request_mutex != nullptr) vSemaphoreDelete(internal->request_mutex);
    if (internal->request_done != nullptr) vSemaphoreDelete(internal->request_done);
    if (internal->frame_mutex != nullptr) vSemaphoreDelete(internal->frame_mutex);
    memory_free(internal->incoming);
    memory_free(internal->frame);
    memory_free(internal->previous);
    heap_caps_free(internal->transfer);
    heap_caps_free(internal->stream);
    memory_free(internal);
}

static PanelModel resolve_model(StickyDisplayInternal* internal) {
    // Probe with the SSD2677 reset timing and active-low BUSY. Do not wait for BUSY here: an
    // SSD1677 idles with BUSY low, which would look like "busy" under the SSD2677 polarity.
    internal->busy_level = 0;
    internal->busy_timeout_ms = SSD2677_BUSY_TIMEOUT_MS;
    internal->update_failed = false;
    reset_panel(internal, SSD2677_RESET_LOW_MS, SSD2677_RESET_HIGH_MS);

    write_command(internal, 0x70);
    uint8_t chip_id = 0;
    if (!read_data(internal, &chip_id)) {
        LOG_W(TAG, "Panel probe read failed, assuming SSD1677");
        return PanelModel::SSD1677;
    }
    if (chip_id == SSD2677_CHIP_ID) {
        LOG_I(TAG, "Detected SSD2677 controller");
        return PanelModel::SSD2677;
    }
    LOG_I(TAG, "Detected SSD1677 controller (probe ID 0x%02X)", chip_id);
    return PanelModel::SSD1677;
}

static error_t start(Device* device) {
    Device* parent = device_get_parent(device);
    check(device_get_type(parent) == &SPI_CONTROLLER_TYPE);

    const auto* spi_config = static_cast<const Esp32SpiConfig*>(parent->config);
    const auto* config = GET_CONFIG(device);

    if (config->clock_speed_hz <= 0 || config->rotation > 3) {
        LOG_E(TAG, "Invalid clock speed or rotation");
        return ERROR_NOT_SUPPORTED;
    }

    static const MemoryPolicy internal_policy = { .required = MEMORY_CAPABILITY_INTERNAL, .desired = 0, .alignment = 0 };
    static const MemoryPolicy external_policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 16 };
    auto* internal = static_cast<StickyDisplayInternal*>(memory_calloc_with_policy(1, sizeof(StickyDisplayInternal), &internal_policy));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    internal->spi_controller = parent;
    internal->pin_dc = config->pin_dc.pin;
    internal->pin_reset = config->pin_reset.pin;
    internal->pin_busy = config->pin_busy.pin;
    internal->pin_cs = config->pin_cs.pin;
    internal->rotation = config->rotation;
    internal->model = PanelModel::SSD1677;
    internal->busy_level = 1;
    internal->busy_timeout_ms = SSD1677_BUSY_TIMEOUT_MS;
    internal->prepared_mode = PreparedMode::NONE;
    internal->lock = portMUX_INITIALIZER_UNLOCKED;
    internal->dirty = NO_REGION;
    internal->request_mutex = xSemaphoreCreateMutex();
    internal->request_done = xSemaphoreCreateBinary();
    internal->frame_mutex = xSemaphoreCreateMutex();
    internal->incoming = static_cast<uint8_t*>(memory_alloc_with_policy(MONO_SIZE, &external_policy));
    internal->frame = static_cast<uint8_t*>(memory_alloc_with_policy(MONO_SIZE, &external_policy));
    internal->previous = static_cast<uint8_t*>(memory_alloc_with_policy(MONO_SIZE, &external_policy));
    internal->transfer = static_cast<uint8_t*>(heap_caps_malloc(SPI_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    internal->stream = static_cast<uint8_t*>(heap_caps_malloc(SSD2677_STREAM_OUT_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!internal->request_mutex || !internal->request_done || !internal->frame_mutex ||
        !internal->incoming || !internal->frame || !internal->previous ||
        !internal->transfer || !internal->stream) {
        destroy(internal);
        return ERROR_OUT_OF_MEMORY;
    }
    memset(internal->incoming, 0xFF, MONO_SIZE);
    memset(internal->frame, 0xFF, MONO_SIZE);
    memset(internal->previous, 0xFF, MONO_SIZE);

    configure_gpio(internal);

    spi_device_interface_config_t device_config = {};
    device_config.clock_speed_hz = config->clock_speed_hz;
    device_config.mode = 0;
    device_config.spics_io_num = -1;
    device_config.queue_size = 1;
    // The panel's data-out shares the MOSI line and the controller ID is read over it
    device_config.flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE;
    if (spi_bus_add_device(spi_config->host, &device_config, &internal->spi) != ESP_OK) {
        LOG_E(TAG, "Failed to add SPI device");
        internal->spi = nullptr;
        destroy(internal);
        return ERROR_RESOURCE;
    }

    spi_controller_lock(parent);
    internal->model = resolve_model(internal);
    internal->busy_level = internal->model == PanelModel::SSD2677 ? 0 : 1;
    internal->busy_timeout_ms = internal->model == PanelModel::SSD2677 ? SSD2677_BUSY_TIMEOUT_MS : SSD1677_BUSY_TIMEOUT_MS;
    spi_controller_unlock(parent);
    if (internal->update_failed) {
        LOG_E(TAG, "Panel does not respond");
        destroy(internal);
        return ERROR_RESOURCE;
    }

    if (xTaskCreate(display_task, "sticky_epd", 4096, internal, 4, &internal->task) != pdPASS) {
        LOG_E(TAG, "Failed to create display task");
        destroy(internal);
        return ERROR_RESOURCE;
    }

    device_set_driver_data(device, internal);

    // The panel keeps the image from before the reset
    if (clear_blocking(internal) != ERROR_NONE) {
        LOG_E(TAG, "Panel initialization failed");
        device_set_driver_data(device, nullptr);
        notify_task(internal, CMD_EXIT);
        while (!internal->exited) {
            vTaskDelay(1);
        }
        destroy(internal);
        return ERROR_RESOURCE;
    }

    LOG_I(TAG, "Started %dx%d, rotation %u", PANEL_WIDTH, PANEL_HEIGHT, config->rotation);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<StickyDisplayInternal*>(device_get_driver_data(device));

    notify_task(internal, CMD_EXIT);
    while (!internal->exited) {
        vTaskDelay(1);
    }

    device_set_driver_data(device, nullptr);
    destroy(internal);
    return ERROR_NONE;
}

// endregion

Driver sticky_display_driver = {
    .name = "sticky-display",
    .compatible = (const char*[]) { "seeed,reterminal-sticky-display", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &sticky_display_api,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr
};

} // extern "C"
