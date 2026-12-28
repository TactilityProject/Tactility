// SPDX-License-Identifier: Apache-2.0
#include <tactility/Memory.hpp>
#include <tactility/MutexGuard.hpp>

#include <tactility/concurrent/mutex.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/nfc.h>
#include <tactility/log.h>
#include <tactility/time.h>

#include <drivers/pn532.h>
#include <drivers/pn532_frame.h>

#include <algorithm>
#include <cstring>

#define TAG "PN532"
#define GET_CONFIG(device) (static_cast<const Pn532Config*>((device)->config))
#define GET_DATA(device) (static_cast<Pn532Data*>(device_get_driver_data(device)))

constexpr uint8_t COMMAND_GET_FIRMWARE_VERSION = 0x02;
constexpr uint8_t COMMAND_SET_PARAMETERS = 0x12;
constexpr uint8_t COMMAND_SAM_CONFIGURATION = 0x14;
constexpr uint8_t COMMAND_RF_CONFIGURATION = 0x32;
constexpr uint8_t COMMAND_IN_DATA_EXCHANGE = 0x40;
constexpr uint8_t COMMAND_IN_COMMUNICATE_THRU = 0x42;
constexpr uint8_t COMMAND_IN_LIST_PASSIVE_TARGET = 0x4A;

constexpr uint8_t RF_CONFIGURATION_FIELD = 0x01;
constexpr uint8_t RF_CONFIGURATION_TIMINGS = 0x02;
constexpr uint8_t RF_CONFIGURATION_MAX_RETRIES = 0x05;

constexpr uint8_t STATUS_MASK = 0x3F;
constexpr uint8_t STATUS_TIMEOUT = 0x01;
constexpr uint8_t STATUS_MIFARE_AUTHENTICATION = 0x14;

constexpr uint8_t IC_PN532 = 0x32;
constexpr uint8_t TARGET = 1;

constexpr uint8_t TYPE2_WRITE = 0xA2;
constexpr uint8_t MIFARE_AUTHENTICATE_A = 0x60;
constexpr uint8_t MIFARE_AUTHENTICATE_B = 0x61;

const TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(100);
constexpr uint32_t ACK_TIMEOUT_MS = 30;
constexpr uint32_t COMMAND_TIMEOUT_MS = 100;
constexpr uint32_t DETECT_TIMEOUT_MS = 300;
/** The PN532 doesn't acknowledge its address while it's busy or starting */
constexpr uint32_t BUSY_TIMEOUT_MS = 100;
constexpr uint32_t BUSY_RETRY_MS = 2;
/** The PN532 can lose commands or hang when it starts after a long reset, but starts after another short one */
constexpr int START_ATTEMPTS = 3;
/** Tags forget their state after 5 ms without a field */
constexpr uint32_t FIELD_RESET_MS = 6;
/** FeliCa tags are ready 20 ms after the field turns on, ISO 14443A tags after 5 ms */
constexpr uint32_t FELICA_GUARD_MS = 20;
constexpr uint32_t ISO14443A_GUARD_MS = 5;

struct Pn532Data {
    Mutex mutex {};
    GpioDescriptor* pin_irq = nullptr;
    GpioDescriptor* pin_reset = nullptr;
    bool field_enabled = false;
    bool tag_selected = false;
    /** The MIFARE Classic sector is authenticated, so frames go through the encryption of the PN532 */
    bool authenticated = false;
    NfcTag tag {};
    uint8_t timeout_code = 0;
    uint8_t tx_frame[PN532_FRAME_MAX_DATA + PN532_FRAME_OVERHEAD] {};
    /** Starts with the I2C status byte */
    uint8_t rx_frame[1 + PN532_FRAME_MAX_DATA + PN532_FRAME_OVERHEAD] {};
};

// region Commands

static bool wait_for_frame(const Pn532Data* data, uint32_t timeout_ms) {
    const TickType_t start_time = get_ticks();
    while (true) {
        bool high = true;
        if (gpio_descriptor_get_level(data->pin_irq, &high) == ERROR_NONE && !high) {
            return true;
        }
        if (get_ticks() - start_time > pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        delay_millis(1);
    }
}

/**
 * Sends a command and receives its response.
 * @param[in] expected_length the longest response data to accept
 * @param[out] response points into the receive buffer, valid until the next command
 */
static error_t run_command(Device* device, const uint8_t* command, size_t command_length, size_t expected_length, uint32_t timeout_ms, const uint8_t** response, size_t* response_length) {
    auto* data = GET_DATA(device);
    auto* i2c = device_get_parent(device);
    const uint8_t address = GET_CONFIG(device)->address;

    const size_t frame_length = pn532_frame_encode(command, command_length, data->tx_frame);
    const TickType_t start_time = get_ticks();
    error_t error = i2c_controller_write(i2c, address, data->tx_frame, static_cast<uint16_t>(frame_length), I2C_TIMEOUT);
    while (error != ERROR_NONE && get_ticks() - start_time < pdMS_TO_TICKS(BUSY_TIMEOUT_MS)) {
        delay_millis(BUSY_RETRY_MS);
        error = i2c_controller_write(i2c, address, data->tx_frame, static_cast<uint16_t>(frame_length), I2C_TIMEOUT);
    }
    if (error != ERROR_NONE) return error;

    if (!wait_for_frame(data, ACK_TIMEOUT_MS)) return ERROR_TIMEOUT;
    error = i2c_controller_read(i2c, address, data->rx_frame, 1 + PN532_ACK_LENGTH, I2C_TIMEOUT);
    if (error != ERROR_NONE) return error;
    if (memcmp(data->rx_frame + 1, PN532_ACK, PN532_ACK_LENGTH) != 0) return ERROR_IO;

    if (!wait_for_frame(data, timeout_ms)) {
        // An acknowledge from the host cancels the command
        i2c_controller_write(i2c, address, PN532_ACK, PN532_ACK_LENGTH, I2C_TIMEOUT);
        return ERROR_TIMEOUT;
    }
    // The length is only known after reading, and a second read would start at the next frame
    const size_t read_length = std::min(1 + PN532_FRAME_OVERHEAD + 1 + expected_length, sizeof(data->rx_frame));
    error = i2c_controller_read(i2c, address, data->rx_frame, read_length, I2C_TIMEOUT);
    if (error != ERROR_NONE) return error;
    return pn532_frame_decode(data->rx_frame + 1, read_length - 1, command[0], response, response_length);
}

static error_t run_simple_command(Device* device, const uint8_t* command, size_t command_length) {
    const uint8_t* response = nullptr;
    size_t response_length = 0;
    return run_command(device, command, command_length, 0, COMMAND_TIMEOUT_MS, &response, &response_length);
}

/** Runs a command whose response starts with a status byte, which is removed from the response */
static error_t run_exchange(Device* device, const uint8_t* command, size_t command_length, size_t expected_length, uint32_t timeout_ms, uint8_t* status, const uint8_t** response, size_t* response_length) {
    const error_t error = run_command(device, command, command_length, 1 + expected_length, timeout_ms, response, response_length);
    if (error != ERROR_NONE) return error;
    if (*response_length < 1) return ERROR_IO;
    *status = (*response)[0] & STATUS_MASK;
    (*response)++;
    (*response_length)--;
    return ERROR_NONE;
}

static error_t set_rf_field(Device* device, bool enabled) {
    const uint8_t command[] = {COMMAND_RF_CONFIGURATION, RF_CONFIGURATION_FIELD, static_cast<uint8_t>(enabled ? 1 : 0)};
    return run_simple_command(device, command, sizeof(command));
}

/** Sets how long the PN532 waits for the response of a tag, rounded up to 100 us times a power of 2 */
static error_t set_tag_timeout(Device* device, uint32_t timeout_ms) {
    auto* data = GET_DATA(device);
    uint8_t code = 1;
    while (code < 0x10 && (100U << (code - 1)) < timeout_ms * 1000U) {
        code++;
    }
    if (code == data->timeout_code) return ERROR_NONE;
    const uint8_t command[] = {COMMAND_RF_CONFIGURATION, RF_CONFIGURATION_TIMINGS, 0x00, 0x0B, code};
    const error_t error = run_simple_command(device, command, sizeof(command));
    data->timeout_code = error == ERROR_NONE ? code : 0;
    return error;
}

// endregion

// region Power

static error_t power_down(Device* device) {
    auto* data = GET_DATA(device);
    data->tag_selected = false;
    data->authenticated = false;
    data->field_enabled = false;
    if (data->pin_reset != nullptr) {
        return gpio_descriptor_set_level(data->pin_reset, false);
    }
    return set_rf_field(device, false);
}

static error_t reset_and_configure(Device* device) {
    auto* data = GET_DATA(device);
    data->timeout_code = 0;
    if (data->pin_reset != nullptr) {
        gpio_descriptor_set_level(data->pin_reset, false);
        delay_millis(2);
        gpio_descriptor_set_level(data->pin_reset, true);
        delay_millis(10);
    }

    // Normal mode, without the secure access module
    constexpr uint8_t sam_configuration[] = {COMMAND_SAM_CONFIGURATION, 0x01, 0x14, 0x01};
    error_t error = run_simple_command(device, sam_configuration, sizeof(sam_configuration));
    if (error != ERROR_NONE) return error;

    // Without automatic RATS, so ISO 14443-4 tags stay at the ISO 14443-3 level
    constexpr uint8_t parameters[] = {COMMAND_SET_PARAMETERS, 0x04};
    error = run_simple_command(device, parameters, sizeof(parameters));
    if (error != ERROR_NONE) return error;

    // Looks for a tag twice instead of endlessly
    constexpr uint8_t max_retries[] = {COMMAND_RF_CONFIGURATION, RF_CONFIGURATION_MAX_RETRIES, 0x00, 0x01, 0x01};
    return run_simple_command(device, max_retries, sizeof(max_retries));
}

static error_t power_up(Device* device) {
    error_t error = reset_and_configure(device);
    for (int attempt = 1; error != ERROR_NONE && attempt < START_ATTEMPTS; attempt++) {
        error = reset_and_configure(device);
    }
    return error;
}

static error_t check_identity(Device* device) {
    constexpr uint8_t command[] = {COMMAND_GET_FIRMWARE_VERSION};
    const uint8_t* response = nullptr;
    size_t response_length = 0;
    const error_t error = run_command(device, command, sizeof(command), 4, COMMAND_TIMEOUT_MS, &response, &response_length);
    if (error != ERROR_NONE) return error;
    if (response_length != 4 || response[0] != IC_PN532) return ERROR_NOT_FOUND;
    LOG_I(TAG, "Firmware %u.%u", response[1], response[2]);
    return ERROR_NONE;
}

// endregion

// region Detection

static error_t detect_iso14443a(Device* device, NfcTag* tag) {
    constexpr uint8_t command[] = {COMMAND_IN_LIST_PASSIVE_TARGET, 1, 0x00};
    const uint8_t* response = nullptr;
    size_t length = 0;
    const error_t error = run_command(device, command, sizeof(command), 32, DETECT_TIMEOUT_MS, &response, &length);
    if (error != ERROR_NONE) return error;
    if (length < 1 || response[0] == 0) return ERROR_NOT_FOUND;

    // Tag count, target number, ATQA (most significant byte first), SAK, UID length and UID
    if (length < 6) return ERROR_IO;
    const uint8_t uid_length = response[5];
    if (uid_length > NFC_UID_MAX_LENGTH || length < 6U + uid_length) return ERROR_IO;
    *tag = {};
    tag->technology = NFC_TECHNOLOGY_ISO14443A;
    tag->atqa[0] = response[3];
    tag->atqa[1] = response[2];
    tag->sak = response[4];
    tag->uid_length = uid_length;
    memcpy(tag->uid, response + 6, uid_length);
    return ERROR_NONE;
}

static error_t detect_felica(Device* device, NfcTag* tag) {
    // Polls for every system code, in one time slot
    constexpr uint8_t command[] = {COMMAND_IN_LIST_PASSIVE_TARGET, 1, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x00};
    const uint8_t* response = nullptr;
    size_t length = 0;
    const error_t error = run_command(device, command, sizeof(command), 32, DETECT_TIMEOUT_MS, &response, &length);
    if (error != ERROR_NONE) return error;
    if (length < 1 || response[0] == 0) return ERROR_NOT_FOUND;

    // Tag count, target number, response length, response code, IDm and PMm
    if (length < 20) return ERROR_IO;
    *tag = {};
    tag->technology = NFC_TECHNOLOGY_FELICA;
    tag->uid_length = 8;
    memcpy(tag->uid, response + 4, 8);
    return ERROR_NONE;
}

// endregion

extern "C" {

// region NfcApi

static error_t get_technologies(Device*, uint32_t* technologies) {
    *technologies = NFC_TECHNOLOGY_ISO14443A | NFC_TECHNOLOGY_FELICA;
    return ERROR_NONE;
}

static error_t set_field_enabled(Device* device, bool enabled) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    // Always turned off, because the field can still be on after an error
    if (!enabled) return power_down(device);
    if (data->field_enabled) return ERROR_NONE;
    error_t error = power_up(device);
    if (error == ERROR_NONE) {
        error = set_rf_field(device, true);
    }
    if (error != ERROR_NONE) {
        power_down(device);
        return error;
    }
    data->field_enabled = true;
    return ERROR_NONE;
}

static error_t detect(Device* device, uint32_t technologies, NfcTag* tag) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->field_enabled) return ERROR_INVALID_STATE;
    data->tag_selected = false;
    data->authenticated = false;
    data->field_enabled = false;

    // Tags that were selected or halted only answer again after the field was off
    error_t error = set_rf_field(device, false);
    if (error != ERROR_NONE) return error;
    delay_millis(FIELD_RESET_MS);
    error = set_rf_field(device, true);
    if (error != ERROR_NONE) return error;
    data->field_enabled = true;

    error = ERROR_NOT_FOUND;
    if ((technologies & NFC_TECHNOLOGY_ISO14443A) != 0) {
        delay_millis(ISO14443A_GUARD_MS);
        error = detect_iso14443a(device, &data->tag);
    }
    if (error == ERROR_NOT_FOUND && (technologies & NFC_TECHNOLOGY_FELICA) != 0) {
        delay_millis(FELICA_GUARD_MS);
        error = detect_felica(device, &data->tag);
    }
    if (error == ERROR_NONE) {
        data->tag_selected = true;
        *tag = data->tag;
    }
    return error;
}

static error_t transceive(Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms) {
    auto* data = GET_DATA(device);
    // The command and the target number come before the data
    uint8_t command[PN532_FRAME_MAX_DATA];
    if (tx_length == 0 || tx_length > sizeof(command) - 2) return ERROR_INVALID_ARGUMENT;

    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected) return ERROR_INVALID_STATE;
    error_t error = set_tag_timeout(device, timeout_ms);
    if (error != ERROR_NONE) return error;

    size_t offset = 0;
    if (data->authenticated) {
        command[offset++] = COMMAND_IN_DATA_EXCHANGE;
        command[offset++] = TARGET;
    } else {
        command[offset++] = COMMAND_IN_COMMUNICATE_THRU;
    }
    memcpy(command + offset, tx_data, tx_length);

    uint8_t status = 0;
    const uint8_t* response = nullptr;
    size_t response_length = 0;
    // The timeout of the PN532 is up to twice as long as requested
    error = run_exchange(device, command, offset + tx_length, rx_capacity, timeout_ms * 2 + COMMAND_TIMEOUT_MS, &status, &response, &response_length);
    if (error != ERROR_NONE) return error;
    if (status == STATUS_TIMEOUT) return ERROR_TIMEOUT;
    if (status != 0) return ERROR_IO;
    if (response_length > rx_capacity) return ERROR_BUFFER_OVERFLOW;
    memcpy(rx_data, response, response_length);
    *rx_length = response_length;
    return ERROR_NONE;
}

static error_t type2_write_page(Device* device, uint8_t page, const uint8_t page_data[4]) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected || data->tag.technology != NFC_TECHNOLOGY_ISO14443A) return ERROR_INVALID_STATE;
    error_t error = set_tag_timeout(device, 10);
    if (error != ERROR_NONE) return error;

    // InDataExchange knows this command and checks its 4 bit acknowledge
    const uint8_t command[] = {COMMAND_IN_DATA_EXCHANGE, TARGET, TYPE2_WRITE, page, page_data[0], page_data[1], page_data[2], page_data[3]};
    uint8_t status = 0;
    const uint8_t* response = nullptr;
    size_t response_length = 0;
    error = run_exchange(device, command, sizeof(command), 0, COMMAND_TIMEOUT_MS, &status, &response, &response_length);
    if (error != ERROR_NONE) return error;
    if (status == STATUS_TIMEOUT) return ERROR_TIMEOUT;
    return status == 0 ? ERROR_NONE : ERROR_NOT_ALLOWED;
}

static error_t mifare_authenticate(Device* device, uint8_t block, NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected || data->tag.technology != NFC_TECHNOLOGY_ISO14443A || data->tag.uid_length < 4) return ERROR_INVALID_STATE;
    error_t error = set_tag_timeout(device, 10);
    if (error != ERROR_NONE) return error;

    uint8_t command[4 + NFC_MIFARE_KEY_LENGTH + 4] = {
        COMMAND_IN_DATA_EXCHANGE,
        TARGET,
        key_type == NFC_MIFARE_KEY_A ? MIFARE_AUTHENTICATE_A : MIFARE_AUTHENTICATE_B,
        block
    };
    memcpy(command + 4, key, NFC_MIFARE_KEY_LENGTH);
    // Tags with a longer UID use its last 4 bytes
    memcpy(command + 4 + NFC_MIFARE_KEY_LENGTH, data->tag.uid + data->tag.uid_length - 4, 4);
    uint8_t status = 0;
    const uint8_t* response = nullptr;
    size_t response_length = 0;
    error = run_exchange(device, command, sizeof(command), 0, COMMAND_TIMEOUT_MS, &status, &response, &response_length);
    data->authenticated = error == ERROR_NONE && status == 0;
    if (data->authenticated) return ERROR_NONE;
    data->tag_selected = false;
    if (error != ERROR_NONE) return error;
    return status == STATUS_MIFARE_AUTHENTICATION ? ERROR_NOT_ALLOWED : ERROR_IO;
}

static constexpr NfcApi PN532_NFC_API = {
    .get_technologies = get_technologies,
    .set_field_enabled = set_field_enabled,
    .detect = detect,
    .transceive = transceive,
    .type2_write_page = type2_write_page,
    .mifare_authenticate = mifare_authenticate,
};

// endregion

// region Driver lifecycle

static void free_data(Device* device) {
    auto* data = GET_DATA(device);
    if (data->pin_irq != nullptr) gpio_descriptor_release(data->pin_irq);
    if (data->pin_reset != nullptr) gpio_descriptor_release(data->pin_reset);
    mutex_destruct(&data->mutex);
    device_set_driver_data(device, nullptr);
    tt::deleteObject(data);
}

static error_t start(Device* device) {
    check(device_get_type(device_get_parent(device)) == &I2C_CONTROLLER_TYPE);
    const auto* config = GET_CONFIG(device);

    auto* data = tt::newObject<Pn532Data>();
    if (data == nullptr) return ERROR_OUT_OF_MEMORY;
    mutex_construct(&data->mutex);
    device_set_driver_data(device, data);

    data->pin_irq = gpio_descriptor_acquire(config->pin_irq.gpio_controller, config->pin_irq.pin, GPIO_FLAG_DIRECTION_INPUT | GPIO_FLAG_PULL_UP, GPIO_OWNER_GPIO);
    if (config->pin_reset.gpio_controller != nullptr) {
        data->pin_reset = gpio_descriptor_acquire(config->pin_reset.gpio_controller, config->pin_reset.pin, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    }
    if (data->pin_irq == nullptr || (data->pin_reset == nullptr && config->pin_reset.gpio_controller != nullptr)) {
        LOG_E(TAG, "Failed to acquire pins");
        free_data(device);
        return ERROR_RESOURCE;
    }

    error_t error = power_up(device);
    if (error == ERROR_NONE) {
        error = check_identity(device);
    }
    const error_t power_down_error = power_down(device);
    if (error == ERROR_NONE) error = power_down_error;
    if (error != ERROR_NONE) {
        LOG_E(TAG, "No response: %s", error_to_string(error));
        free_data(device);
        return error;
    }
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    power_down(device);
    free_data(device);
    return ERROR_NONE;
}

// endregion

Driver pn532_driver = {
    .name = "pn532",
    .compatible = (const char*[]) {"nxp,pn532", nullptr},
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &PN532_NFC_API,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};
}
