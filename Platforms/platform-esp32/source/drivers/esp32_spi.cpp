// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/drivers/esp32_spi.h>
#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/log.h>

#include "tactility/drivers/gpio_descriptor.h"
#include <tactility/drivers/esp32_gpio_helpers.h>
#include <tactility/drivers/gpio_controller.h>
#include <driver/spi_master.h>
#include <esp_memory_utils.h>
#include <esp_private/gdma.h>
#include <esp_private/spi_common_internal.h>
#include <algorithm>
#include <cstring>
#include <new>
#include <soc/gpio_num.h>
#include <vector>
#include <tactility/std/vector.hpp>

#define TAG "esp32_spi"

#define GET_CONFIG(device) ((const struct Esp32SpiConfig*)device->config)
#define GET_DATA(device) ((struct Esp32SpiInternal*)device_get_driver_data(device))

extern "C" {

struct SpiDevice {
    spi_device_handle_t handle = nullptr;
    GpioDescriptor* cs = nullptr;
    bool bus_acquired = false;
    bool half_duplex = false;
};

struct Esp32SpiInternal {
    RecursiveMutex mutex = {};
    bool initialized = false;

    // Bus pin descriptors
    GpioDescriptor* sclk_descriptor = nullptr;
    GpioDescriptor* mosi_descriptor = nullptr;
    GpioDescriptor* miso_descriptor = nullptr;
    GpioDescriptor* wp_descriptor = nullptr;
    GpioDescriptor* hd_descriptor = nullptr;

    // CS pin descriptors, indexed like cs_gpios. Pins that aren't available are null.
    std::vector<GpioDescriptor*> cs_descriptors;

    // The peripherals that were added and not removed yet. Guarded by the mutex.
    tt::std::vector<SpiDevice*> devices;

    explicit Esp32SpiInternal() {
        recursive_mutex_construct(&mutex);
    }

    ~Esp32SpiInternal() {
        cleanup_pins();
        recursive_mutex_destruct(&mutex);
    }

    void cleanup_pins() {
        release_pin(&sclk_descriptor);
        release_pin(&mosi_descriptor);
        release_pin(&miso_descriptor);
        release_pin(&wp_descriptor);
        release_pin(&hd_descriptor);
        for (auto*& desc : cs_descriptors) {
            release_pin(&desc);
        }
        cs_descriptors.clear();
    }
};

static error_t lock(Device* device) {
    auto* driver_data = GET_DATA(device);
    recursive_mutex_lock(&driver_data->mutex);
    return ERROR_NONE;
}

static error_t try_lock(Device* device, TickType_t timeout) {
    auto* driver_data = GET_DATA(device);
    if (recursive_mutex_try_lock(&driver_data->mutex, timeout)) {
        return ERROR_NONE;
    }
    return ERROR_TIMEOUT;
}

static error_t unlock(Device* device) {
    auto* driver_data = GET_DATA(device);
    recursive_mutex_unlock(&driver_data->mutex);
    return ERROR_NONE;
}

static error_t add_device(Device* device, const SpiDeviceConfig* config, SpiDevice** spi_device) {
    auto* data = GET_DATA(device);

    GpioDescriptor* cs = nullptr;
    if (config->cs_index != SPI_CS_NONE) {
        if (config->cs_index < 0 || static_cast<size_t>(config->cs_index) >= data->cs_descriptors.size()) {
            return ERROR_OUT_OF_RANGE;
        }
        cs = data->cs_descriptors[config->cs_index];
        if (cs == nullptr) {
            return ERROR_INVALID_STATE;
        }
    }

    auto* new_device = new (std::nothrow) SpiDevice();
    if (new_device == nullptr) return ERROR_OUT_OF_MEMORY;

    // The chip select is driven through its GPIO descriptor
    spi_device_interface_config_t device_config = {};
    device_config.clock_speed_hz = static_cast<int>(config->clock_speed_hz);
    device_config.mode = config->mode;
    device_config.spics_io_num = -1;
    device_config.queue_size = 1;
    device_config.flags = config->half_duplex ? SPI_DEVICE_HALFDUPLEX : 0;

    const esp_err_t result = spi_bus_add_device(GET_CONFIG(device)->host, &device_config, &new_device->handle);
    if (result != ESP_OK) {
        LOG_E(TAG, "Failed to add device: %s", esp_err_to_name(result));
        delete new_device;
        return ERROR_RESOURCE;
    }

    new_device->cs = cs;
    new_device->half_duplex = config->half_duplex;

    recursive_mutex_lock(&data->mutex);
    data->devices.push_back(new_device);
    recursive_mutex_unlock(&data->mutex);
    *spi_device = new_device;
    return ERROR_NONE;
}

static error_t remove_device(Device* device, SpiDevice* spi_device) {
    auto* data = GET_DATA(device);

    if (spi_device->bus_acquired) {
        if (spi_device->cs != nullptr) gpio_descriptor_set_level(spi_device->cs, false);
        spi_device_release_bus(spi_device->handle);
        spi_device->bus_acquired = false;
    }

    // The device stays registered when removal fails, so stop() keeps refusing and the caller can retry
    if (spi_bus_remove_device(spi_device->handle) != ESP_OK) return ERROR_RESOURCE;

    recursive_mutex_lock(&data->mutex);
    data->devices.erase(std::remove(data->devices.begin(), data->devices.end(), spi_device), data->devices.end());
    recursive_mutex_unlock(&data->mutex);
    delete spi_device;
    return ERROR_NONE;
}

/** Sends @p length bytes, clocking out zeroes when @p tx_data is NULL. */
static esp_err_t transmit_write_phase(SpiDevice* spi_device, const void* tx_data, size_t length) {
    // ESP-IDF skips the write phase for a null buffer, so zeroes are sent from a buffer in chunks.
    constexpr size_t ZERO_CHUNK_SIZE = 64;
    uint8_t zero_buffer[ZERO_CHUNK_SIZE] = {};
    esp_err_t result = ESP_OK;
    size_t offset = 0;

    do {
        const size_t chunk = tx_data == nullptr ? std::min(length - offset, ZERO_CHUNK_SIZE) : length;
        spi_transaction_t transaction = {};
        transaction.length = chunk * 8;
        transaction.tx_buffer = tx_data == nullptr ? zero_buffer : static_cast<const uint8_t*>(tx_data) + offset;
#if defined(SOC_PSRAM_DMA_CAPABLE) && SOC_PSRAM_DMA_CAPABLE
        // Let the SPI DMA engine read directly from PSRAM (e.g. a display frame buffer) instead of
        // bouncing it through internal memory. Harmless for internal buffers: the driver checks the
        // address itself.
        if (tx_data != nullptr && esp_ptr_external_ram(tx_data)) {
            transaction.flags |= SPI_TRANS_DMA_USE_PSRAM;
        }
#endif
        result = spi_device_polling_transmit(spi_device->handle, &transaction);
        offset += chunk;
    } while (result == ESP_OK && offset < length);

    return result;
}

/** Receives @p length bytes in half-duplex mode: MOSI stays idle, so only rxlength is set. */
static esp_err_t transmit_read_phase(SpiDevice* spi_device, void* rx_data, size_t length) {
    constexpr size_t READ_CHUNK_SIZE = 64;
    esp_err_t result = ESP_OK;
    size_t offset = 0;

    do {
        const size_t chunk = std::min(length - offset, READ_CHUNK_SIZE);
        spi_transaction_t transaction = {};
        transaction.rxlength = chunk * 8;
        transaction.rx_buffer = static_cast<uint8_t*>(rx_data) + offset;
        result = spi_device_polling_transmit(spi_device->handle, &transaction);
        offset += chunk;
    } while (result == ESP_OK && offset < length);

    return result;
}

/** Clocks the write and read phases together, as a full-duplex peripheral expects. */
static esp_err_t transmit_full_duplex(SpiDevice* spi_device, const void* tx_data, void* rx_data, size_t length) {
    constexpr size_t ZERO_CHUNK_SIZE = 64;
    uint8_t zero_buffer[ZERO_CHUNK_SIZE] = {};
    esp_err_t result = ESP_OK;
    size_t offset = 0;

    do {
        const size_t chunk = tx_data == nullptr ? std::min(length - offset, ZERO_CHUNK_SIZE) : length;
        spi_transaction_t transaction = {};
        transaction.length = chunk * 8;
        transaction.tx_buffer = tx_data == nullptr ? zero_buffer : static_cast<const uint8_t*>(tx_data) + offset;
        transaction.rx_buffer = rx_data == nullptr ? nullptr : static_cast<uint8_t*>(rx_data) + offset;
#if defined(SOC_PSRAM_DMA_CAPABLE) && SOC_PSRAM_DMA_CAPABLE
        // See transmit_write_phase(): external transmit buffers are read by the DMA engine directly.
        if (tx_data != nullptr && esp_ptr_external_ram(tx_data)) {
            transaction.flags |= SPI_TRANS_DMA_USE_PSRAM;
        }
#endif
        result = spi_device_polling_transmit(spi_device->handle, &transaction);
        offset += chunk;
    } while (result == ESP_OK && offset < length);

    return result;
}

static error_t transmit(Device* device, SpiDevice* spi_device, const void* tx_data, void* rx_data, size_t length) {
    if (length == 0) return ERROR_NONE;

    // The bus is taken before the chip select is asserted, so no other peripheral is selected during another one's transfer
    const bool select = spi_device->cs != nullptr && !spi_device->bus_acquired;
    if (select) {
        if (spi_device_acquire_bus(spi_device->handle, portMAX_DELAY) != ESP_OK) return ERROR_RESOURCE;
        gpio_descriptor_set_level(spi_device->cs, true);
    }

    esp_err_t result = ESP_OK;
    if (spi_device->half_duplex) {
        // ESP-IDF rejects a half-duplex transaction that enables both the MOSI and MISO phases, so a
        // read/write call becomes a write transaction followed by a read transaction. Only one of
        // them is submitted per call when the caller wants a single direction. The chip select is
        // driven by hand, so it stays asserted between the two transactions.
        if (tx_data != nullptr || rx_data == nullptr) {
            result = transmit_write_phase(spi_device, tx_data, length);
        }
        if (result == ESP_OK && rx_data != nullptr) {
            result = transmit_read_phase(spi_device, rx_data, length);
        }
    } else {
        result = transmit_full_duplex(spi_device, tx_data, rx_data, length);
    }

    if (select) {
        gpio_descriptor_set_level(spi_device->cs, false);
        spi_device_release_bus(spi_device->handle);
    }
    return result == ESP_OK ? ERROR_NONE : ERROR_RESOURCE;
}

static error_t acquire_bus(Device* device, SpiDevice* spi_device) {
    if (spi_device->bus_acquired) return ERROR_INVALID_STATE;
    if (spi_device_acquire_bus(spi_device->handle, portMAX_DELAY) != ESP_OK) return ERROR_RESOURCE;
    if (spi_device->cs != nullptr) gpio_descriptor_set_level(spi_device->cs, true);
    spi_device->bus_acquired = true;
    return ERROR_NONE;
}

static error_t release_bus(Device* device, SpiDevice* spi_device) {
    if (!spi_device->bus_acquired) return ERROR_INVALID_STATE;
    if (spi_device->cs != nullptr) gpio_descriptor_set_level(spi_device->cs, false);
    spi_device_release_bus(spi_device->handle);
    spi_device->bus_acquired = false;
    return ERROR_NONE;
}

static error_t start(Device* device) {
    ESP_LOGI(TAG, "start %s", device->name);
    auto* data = new (std::nothrow) Esp32SpiInternal();
    if (!data) return ERROR_OUT_OF_MEMORY;

    device_set_driver_data(device, data);

    auto* dts_config = GET_CONFIG(device);

    // Acquire pins from the specified GPIO pin specs. Optional pins are allowed.
    bool pins_ok =
        acquire_pin_or_set_null(dts_config->pin_sclk, GPIO_FLAG_DIRECTION_OUTPUT, &data->sclk_descriptor, GPIO_OWNER_PERIPHERAL) &&
        acquire_pin_or_set_null(dts_config->pin_mosi, GPIO_FLAG_DIRECTION_OUTPUT, &data->mosi_descriptor, GPIO_OWNER_PERIPHERAL) &&
        acquire_pin_or_set_null(dts_config->pin_miso, GPIO_FLAG_DIRECTION_INPUT, &data->miso_descriptor, GPIO_OWNER_PERIPHERAL) &&
        acquire_pin_or_set_null(dts_config->pin_wp, GPIO_FLAG_DIRECTION_INPUT, &data->wp_descriptor, GPIO_OWNER_PERIPHERAL) &&
        acquire_pin_or_set_null(dts_config->pin_hd, GPIO_FLAG_DIRECTION_INPUT, &data->hd_descriptor, GPIO_OWNER_PERIPHERAL);

    if (!pins_ok) {
        LOG_E(TAG, "Failed to acquire required SPI pins");
        data->cleanup_pins();
        device_set_driver_data(device, nullptr);
        delete data;
        return ERROR_RESOURCE;
    }

    spi_bus_config_t buscfg = {
        .mosi_io_num = get_native_pin(data->mosi_descriptor),
        .miso_io_num = get_native_pin(data->miso_descriptor),
        .sclk_io_num = get_native_pin(data->sclk_descriptor),
        .data2_io_num = get_native_pin(data->wp_descriptor),
        .data3_io_num = get_native_pin(data->hd_descriptor),
        .data4_io_num = GPIO_NUM_NC,
        .data5_io_num = GPIO_NUM_NC,
        .data6_io_num = GPIO_NUM_NC,
        .data7_io_num = GPIO_NUM_NC,
        .data_io_default_level = false,
        .max_transfer_sz = dts_config->max_transfer_size,
        .dma_burst_size = 0,
        .flags = 0,
        .isr_cpu_id = ESP_INTR_CPU_AFFINITY_AUTO,
        .intr_flags = 0
    };

    esp_err_t ret = spi_bus_initialize(dts_config->host, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        data->cleanup_pins();
        device_set_driver_data(device, nullptr);
        delete data;
        LOG_E(TAG, "Failed to initialize SPI bus: %s", esp_err_to_name(ret));
        return ERROR_RESOURCE;
    }

#if SOC_GDMA_SUPPORTED
    if (dts_config->tx_only) {
        spi_dma_ctx_t* dma_context = spi_bus_get_dma_ctx(dts_config->host);
        if (dma_context != nullptr && dma_context->rx_dma_chan != nullptr) {
            gdma_disconnect(dma_context->rx_dma_chan);
            gdma_del_channel(dma_context->rx_dma_chan);
            // Freeing the bus skips the channel when it's null
            dma_context->rx_dma_chan = nullptr;
        }
    }
#endif

    // MISO is only actively driven by the selected slave; between commands (and briefly during
    // slave selection/response) it floats, which can be read as spurious bits. A weak pull-up
    // costs nothing against an actively-driven line and avoids that, e.g. on SD-over-SPI this
    // shows up as CMD8/if_cond failing with a garbled/invalid response. Opt-in per board though:
    // it's been observed to instead prevent an SD card from responding to CMD0 at all elsewhere.
    if (data->miso_descriptor != nullptr && dts_config->miso_pull_up) {
        gpio_descriptor_set_flags(data->miso_descriptor, GPIO_FLAG_DIRECTION_INPUT | GPIO_FLAG_PULL_UP);
    }

    // Acquire CS pins
    for (uint8_t i = 0; i < dts_config->cs_gpios_count; i++) {
        const GpioPinSpec* cs = &dts_config->cs_gpios[i];
        GpioDescriptor* desc = nullptr;
        if (cs->gpio_controller != nullptr) {
            desc = gpio_descriptor_acquire(cs->gpio_controller, cs->pin, GPIO_FLAG_DIRECTION_OUTPUT | GPIO_FLAG_ACTIVE_LOW, GPIO_OWNER_SPI);
        }
        data->cs_descriptors.push_back(desc);
    }

    esp32_spi_deselect_all_cs(device);

    data->initialized = true;
    return ERROR_NONE;
}

void esp32_spi_deselect_all_cs(Device* device) {
    auto* data = GET_DATA(device);
    if (data == nullptr) return;
    for (auto* desc : data->cs_descriptors) {
        if (desc != nullptr) {
            gpio_descriptor_set_level(desc, false);
        }
    }
}

static error_t stop(Device* device) {
    LOG_I(TAG, "stop %s", device->name);
    auto* driver_data = GET_DATA(device);
    auto* dts_config = GET_CONFIG(device);

    // The bus can't be freed while peripherals are attached, and their owners still hold the handles
    recursive_mutex_lock(&driver_data->mutex);
    if (!driver_data->devices.empty()) {
        recursive_mutex_unlock(&driver_data->mutex);
        LOG_E(TAG, "Cannot stop %s: %u device(s) still added", device->name, (unsigned)driver_data->devices.size());
        return ERROR_INVALID_STATE;
    }
    if (driver_data->initialized) {
        const esp_err_t result = spi_bus_free(dts_config->host);
        if (result != ESP_OK) {
            recursive_mutex_unlock(&driver_data->mutex);
            LOG_E(TAG, "Failed to free SPI bus: %s", esp_err_to_name(result));
            return ERROR_RESOURCE;
        }
    }
    recursive_mutex_unlock(&driver_data->mutex);

    driver_data->cleanup_pins();
    device_set_driver_data(device, nullptr);
    delete driver_data;
    return ERROR_NONE;
}

error_t esp32_spi_get_cs_pin(Device* child_device, GpioPinSpec* out_pin) {
    auto* parent = device_get_parent(child_device);
    if (parent == nullptr || device_get_type(parent) != &SPI_CONTROLLER_TYPE) return ERROR_INVALID_STATE;
    auto* config = GET_CONFIG(parent);
    int32_t index = child_device->address;
    if (index < 0 || index >= config->cs_gpios_count) return ERROR_OUT_OF_RANGE;
    *out_pin = config->cs_gpios[index];
    return ERROR_NONE;
}

const static struct SpiControllerApi esp32_spi_api = {
    .lock = lock,
    .try_lock = try_lock,
    .unlock = unlock,
    .add_device = add_device,
    .remove_device = remove_device,
    .transmit = transmit,
    .acquire_bus = acquire_bus,
    .release_bus = release_bus
};

Driver esp32_spi_driver = {
    .name = "esp32_spi",
    .compatible = (const char*[]) { "espressif,esp32-spi", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = (void*)&esp32_spi_api,
    .device_type = &SPI_CONTROLLER_TYPE,
    .internal = nullptr
};

} // extern "C"
