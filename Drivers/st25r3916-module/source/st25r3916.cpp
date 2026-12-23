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
#include <tactility/drivers/spi_controller.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/time.h>

#include <drivers/crypto1.h>
#include <drivers/iso15693_coding.h>
#include <drivers/nfc_checksum.h>
#include <drivers/st25r3916.h>
#include <drivers/st25r3916_registers.h>

#include <algorithm>
#include <bit>
#include <cstring>

#define TAG "ST25R3916"
#define GET_CONFIG(device) (static_cast<const St25r3916Config*>((device)->config))
#define GET_DATA(device) (static_cast<St25r3916Data*>(device_get_driver_data(device)))

constexpr size_t FIFO_LENGTH = 512;
constexpr size_t CHECKSUM_LENGTH = 2;
/** The longest frame without checksum. ISO 15693 needs 4 bytes in the FIFO per byte. */
constexpr size_t MAX_TX_LENGTH = 124;
constexpr size_t MAX_RX_LENGTH = FIFO_LENGTH;
/** The longest transfer is a FIFO load with its command byte */
constexpr size_t BUS_BUFFER_LENGTH = FIFO_LENGTH + 1;
/** A full FIFO takes 46 ms at 100 kHz */
constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(150);

/** Tags forget their state after 5 ms without a field */
constexpr uint32_t FIELD_RESET_MS = 6;
/** ISO 14443A and ISO 15693 tags are ready within 5 ms after the field turns on, FeliCa tags after 20 ms */
constexpr uint32_t GUARD_MS = 5;
constexpr uint32_t FELICA_GUARD_MS = 20;
constexpr uint32_t ANTICOLLISION_TIMEOUT_MS = 2;
constexpr uint32_t DETECT_TIMEOUT_MS = 10;
constexpr uint32_t WRITE_TIMEOUT_MS = 10;
constexpr uint32_t MIFARE_TIMEOUT_MS = 5;

constexpr uint8_t CASCADE_LEVELS[] = {0x93, 0x95, 0x97};
constexpr uint8_t SAK_CASCADE = 0x04;
constexpr uint8_t TYPE2_WRITE = 0xA2;
constexpr uint8_t TYPE2_ACKNOWLEDGE = 0x0A;
constexpr uint8_t MIFARE_AUTHENTICATE_A = 0x60;
constexpr uint8_t MIFARE_AUTHENTICATE_B = 0x61;
/** Encrypted frames have a parity bit after each byte */
constexpr size_t PARITY_BYTE_BITS = 9;

struct St25r3916Data {
    Mutex mutex {};
    /** Null on an I2C bus */
    SpiDevice* spi_device = nullptr;
    /** Null when the interrupt line isn't connected, so the interrupts are polled */
    GpioDescriptor* pin_irq = nullptr;
    GpioDescriptor* pin_enable = nullptr;
    bool field_enabled = false;
    bool tag_selected = false;
    NfcTechnology technology = NFC_TECHNOLOGY_ISO14443A;
    /** The part of the UID that MIFARE Classic tags use for the encryption */
    uint32_t mifare_uid = 0;
    /** The frames of the selected tag are encrypted */
    bool encrypted = false;
    Crypto1 cipher {};
    // In internal RAM, because the SPI DMA can't keep up when it reads from external RAM
    uint8_t* bus_tx = nullptr;
    uint8_t* bus_rx = nullptr;
    uint8_t frame[MAX_TX_LENGTH + CHECKSUM_LENGTH] {};
    uint8_t coded[FIFO_LENGTH] {};
    uint8_t received[MAX_RX_LENGTH] {};
};

/** What was received by exchange() */
struct Reception {
    size_t length = 0;
    /** The number of bits in the last byte when it's incomplete, otherwise 0 */
    uint8_t last_bits = 0;
    bool collision = false;
};

// region Bus

/** Sends the first bytes of bus_tx, then receives bytes at the start of bus_rx */
static error_t transfer(Device* device, size_t tx_length, size_t rx_length) {
    auto* data = GET_DATA(device);
    auto* bus = device_get_parent(device);
    if (data->spi_device == nullptr) {
        const auto address = static_cast<uint8_t>(device->address);
        if (rx_length == 0) return i2c_controller_write(bus, address, data->bus_tx, tx_length, I2C_TIMEOUT);
        return i2c_controller_write_read(bus, address, data->bus_tx, tx_length, data->bus_rx, rx_length, I2C_TIMEOUT);
    }
    error_t error = spi_controller_lock(bus);
    if (error != ERROR_NONE) return error;
    memset(data->bus_tx + tx_length, 0, rx_length);
    error = spi_controller_transmit(bus, data->spi_device, data->bus_tx, data->bus_rx, tx_length + rx_length);
    spi_controller_unlock(bus);
    memmove(data->bus_rx, data->bus_rx + tx_length, rx_length);
    return error;
}

/** Puts the bytes that address a register in bus_tx. @return how many there are */
static size_t address_register(St25r3916Data* data, uint8_t reg, uint8_t operation) {
    size_t length = 0;
    if ((reg & SPACE_B) != 0) {
        data->bus_tx[length++] = COMMAND_SPACE_B_ACCESS;
    }
    data->bus_tx[length++] = operation | (reg & ~SPACE_B);
    return length;
}

static error_t read_registers(Device* device, uint8_t reg, uint8_t* values, size_t count) {
    auto* data = GET_DATA(device);
    const error_t error = transfer(device, address_register(data, reg, BUS_READ_REGISTER), count);
    if (error == ERROR_NONE) memcpy(values, data->bus_rx, count);
    return error;
}

static error_t write_registers(Device* device, uint8_t reg, const uint8_t* values, size_t count) {
    auto* data = GET_DATA(device);
    const size_t offset = address_register(data, reg, BUS_WRITE_REGISTER);
    memcpy(data->bus_tx + offset, values, count);
    return transfer(device, offset + count, 0);
}

static error_t write_register(Device* device, uint8_t reg, uint8_t value) {
    return write_registers(device, reg, &value, 1);
}

static error_t change_register(Device* device, uint8_t reg, uint8_t clear_mask, uint8_t set_mask) {
    uint8_t value = 0;
    const error_t error = read_registers(device, reg, &value, 1);
    if (error != ERROR_NONE) return error;
    return write_register(device, reg, (value & ~clear_mask) | set_mask);
}

static error_t run_command(Device* device, uint8_t command) {
    GET_DATA(device)->bus_tx[0] = command;
    return transfer(device, 1, 0);
}

static error_t load_fifo(Device* device, const uint8_t* bytes, size_t length) {
    auto* data = GET_DATA(device);
    data->bus_tx[0] = BUS_LOAD_FIFO;
    memcpy(data->bus_tx + 1, bytes, length);
    return transfer(device, length + 1, 0);
}

static error_t read_fifo(Device* device, uint8_t* bytes, size_t length) {
    auto* data = GET_DATA(device);
    data->bus_tx[0] = BUS_READ_FIFO;
    const error_t error = transfer(device, 1, length);
    if (error == ERROR_NONE) memcpy(bytes, data->bus_rx, length);
    return error;
}

/** Reads the interrupts, which clears them */
static error_t read_interrupts(Device* device, uint32_t* interrupts) {
    uint8_t values[4] = {};
    const error_t error = read_registers(device, REGISTER_INTERRUPTS, values, sizeof(values));
    *interrupts = values[0] | (values[1] << 8) | (values[2] << 16) | (static_cast<uint32_t>(values[3]) << 24);
    return error;
}

// endregion

// region Frames

/** Collects interrupts until one of the mask occurs */
static error_t wait_for_interrupt(Device* device, uint32_t mask, uint32_t timeout_ms, uint32_t* interrupts) {
    auto* data = GET_DATA(device);
    const TickType_t start_time = get_ticks();
    *interrupts = 0;
    while (true) {
        bool active = true;
        error_t error = ERROR_NONE;
        if (data->pin_irq != nullptr) error = gpio_descriptor_get_level(data->pin_irq, &active);
        if (error != ERROR_NONE) return error;
        if (active) {
            uint32_t occurred = 0;
            error = read_interrupts(device, &occurred);
            if (error != ERROR_NONE) return error;
            *interrupts |= occurred;
            if ((*interrupts & mask) != 0) return ERROR_NONE;
            if (occurred != 0) continue;
        }
        const TickType_t elapsed = get_ticks() - start_time;
        if (elapsed > pdMS_TO_TICKS(timeout_ms)) return ERROR_TIMEOUT;
        // Most tags respond within a millisecond
        if (elapsed < pdMS_TO_TICKS(2)) {
            delay_micros(50);
        } else {
            delay_millis(1);
        }
    }
}

/**
 * Sends a frame and receives the response in St25r3916Data::received.
 * @param[in] command the command that starts the transmission
 * @param[in] bytes the frame, which can be empty when the command has one of its own
 * @param[in] bits the length of the frame in bits
 * @param[in] iso14443a the value of REGISTER_ISO14443A
 */
static error_t exchange(Device* device, uint8_t command, const uint8_t* bytes, size_t bits, uint8_t iso14443a, uint32_t timeout_ms, Reception* reception) {
    auto* data = GET_DATA(device);
    *reception = {};

    // The timer starts at the end of the transmission
    const uint32_t steps = std::min<uint32_t>(timeout_ms * 1000 / 302 + 1, UINT16_MAX);
    const uint8_t timer[] = {static_cast<uint8_t>(steps >> 8), static_cast<uint8_t>(steps)};
    const uint8_t tx_bits[] = {static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits)};
    uint32_t interrupts = 0;
    error_t error = run_command(device, COMMAND_CLEAR_FIFO);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_ISO14443A, iso14443a);
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_NO_RESPONSE_TIMER_1, timer, sizeof(timer));
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_TX_BYTES_1, tx_bits, sizeof(tx_bits));
    if (error == ERROR_NONE) error = read_interrupts(device, &interrupts);
    if (error == ERROR_NONE && bits > 0) error = load_fifo(device, bytes, (bits + 7) / 8);
    if (error == ERROR_NONE) error = run_command(device, command);
    if (error != ERROR_NONE) return error;

    // Longer than the timer, as sending and receiving take time too
    error = wait_for_interrupt(device, INTERRUPT_RX_END | INTERRUPT_NO_RESPONSE, timeout_ms + 100, &interrupts);
    if (error != ERROR_NONE) {
        run_command(device, COMMAND_STOP);
        return error;
    }
    if ((interrupts & INTERRUPT_RX_END) == 0) return ERROR_TIMEOUT;

    uint8_t status[2] = {};
    error = read_registers(device, REGISTER_FIFO_STATUS_1, status, sizeof(status));
    if (error != ERROR_NONE) return error;
    const size_t length = ((status[1] & 0xC0) << 2) | status[0];
    if (length > MAX_RX_LENGTH) return ERROR_BUFFER_OVERFLOW;
    if (length > 0) {
        error = read_fifo(device, data->received, length);
        if (error != ERROR_NONE) return error;
    }
    reception->length = length;
    reception->last_bits = (status[1] >> 1) & 0x07;
    reception->collision = (interrupts & INTERRUPT_COLLISION) != 0;
    if (!reception->collision && (interrupts & (INTERRUPT_PARITY_ERROR | INTERRUPT_HARD_FRAMING_ERROR)) != 0) return ERROR_IO;
    return ERROR_NONE;
}

static void append_crc_a(uint8_t* bytes, size_t length) {
    const uint16_t crc = nfc_crc_iso14443a(bytes, length);
    bytes[length] = static_cast<uint8_t>(crc);
    bytes[length + 1] = static_cast<uint8_t>(crc >> 8);
}

/** Sends a frame of the current technology and receives the response, with the checksum of both */
static error_t exchange_frame(Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms) {
    auto* data = GET_DATA(device);
    if (tx_length == 0 || tx_length > MAX_TX_LENGTH) return ERROR_INVALID_ARGUMENT;

    const NfcTechnology technology = data->technology;
    const auto get_checksum = [technology](const uint8_t* bytes, size_t length, uint8_t checksum[CHECKSUM_LENGTH]) {
        if (technology == NFC_TECHNOLOGY_FELICA) {
            const uint16_t crc = nfc_crc_felica(bytes, length);
            checksum[0] = static_cast<uint8_t>(crc >> 8);
            checksum[1] = static_cast<uint8_t>(crc);
        } else {
            const uint16_t crc = technology == NFC_TECHNOLOGY_ISO15693 ? nfc_crc_iso15693(bytes, length) : nfc_crc_iso14443a(bytes, length);
            checksum[0] = static_cast<uint8_t>(crc);
            checksum[1] = static_cast<uint8_t>(crc >> 8);
        }
    };

    memcpy(data->frame, tx_data, tx_length);
    get_checksum(tx_data, tx_length, data->frame + tx_length);
    size_t frame_length = tx_length + CHECKSUM_LENGTH;
    const uint8_t* frame = data->frame;
    if (technology == NFC_TECHNOLOGY_ISO15693) {
        iso15693_encode(data->frame, frame_length, data->coded);
        frame = data->coded;
        frame_length = iso15693_coded_tx_length(frame_length);
    }

    Reception reception;
    error_t error = exchange(device, COMMAND_TRANSMIT_WITHOUT_CRC, frame, frame_length * 8, 0, timeout_ms, &reception);
    if (error != ERROR_NONE) return error;

    size_t length = reception.length;
    if (technology == NFC_TECHNOLOGY_ISO15693) {
        // The decoded bytes never overtake the coded ones
        error = iso15693_decode(data->received, reception.length, data->received, sizeof(data->received), &length);
        if (error != ERROR_NONE) return error;
    } else if (reception.last_bits != 0) {
        return ERROR_IO;
    }

    if (length < CHECKSUM_LENGTH) return ERROR_IO;
    length -= CHECKSUM_LENGTH;
    uint8_t checksum[CHECKSUM_LENGTH];
    get_checksum(data->received, length, checksum);
    if (memcmp(checksum, data->received + length, CHECKSUM_LENGTH) != 0) return ERROR_IO;
    if (length > rx_capacity) return ERROR_BUFFER_OVERFLOW;
    memcpy(rx_data, data->received, length);
    *rx_length = length;
    return ERROR_NONE;
}

// endregion

// region MIFARE Classic

static bool get_parity(uint8_t value) {
    return (std::popcount(value) & 1) == 0;
}

static uint32_t to_word(const uint8_t bytes[4]) {
    return bytes[0] | (bytes[1] << 8) | (bytes[2] << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

/** Appends a value with a parity bit to a stream of bits that starts with zeros */
static void append_byte(uint8_t* stream, size_t index, uint8_t value, bool parity) {
    const size_t position = index * PARITY_BYTE_BITS;
    const uint32_t bits = (value | (parity ? 1U << 8 : 0)) << (position % 8);
    stream[position / 8] |= static_cast<uint8_t>(bits);
    stream[position / 8 + 1] |= static_cast<uint8_t>(bits >> 8);
}

/** Gets a value without its parity bit, which is in bit 8 */
static uint16_t extract_byte(const uint8_t* stream, size_t index) {
    const size_t position = index * PARITY_BYTE_BITS;
    const uint32_t bits = stream[position / 8] | (stream[position / 8 + 1] << 8);
    return (bits >> (position % 8)) & 0x1FF;
}

/** Encrypts a frame that includes its checksum and appends it to St25r3916Data::coded */
static void encrypt(St25r3916Data* data, size_t index, const uint8_t* bytes, size_t length, bool is_nonce) {
    for (size_t i = 0; i < length; i++) {
        // The nonce of the reader becomes part of the cipher's state
        const auto key = static_cast<uint8_t>(crypto1_next(data->cipher, is_nonce ? bytes[i] : 0, false, 8));
        append_byte(data->coded, index + i, bytes[i] ^ key, get_parity(bytes[i]) != crypto1_peek_bit(data->cipher));
    }
}

/**
 * Sends the frame in St25r3916Data::coded and receives an encrypted response in St25r3916Data::received.
 * @param[out] length the number of bytes that were received, without their parity bits
 */
static error_t exchange_encrypted(Device* device, size_t tx_length, uint32_t timeout_ms, size_t* length) {
    Reception reception;
    const error_t error = exchange(device, COMMAND_TRANSMIT_WITHOUT_CRC, GET_DATA(device)->coded, tx_length * PARITY_BYTE_BITS, ISO14443A_NO_TX_PARITY | ISO14443A_NO_RX_PARITY, timeout_ms, &reception);
    if (error != ERROR_NONE) return error;
    const size_t bits = reception.length * 8 - (reception.last_bits != 0 ? 8 - reception.last_bits : 0);
    // The chip can leave out the last parity bit
    *length = (bits + 1) / PARITY_BYTE_BITS;
    return ERROR_NONE;
}

/** exchange_frame() for an authenticated tag */
static error_t exchange_mifare_frame(Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms) {
    auto* data = GET_DATA(device);
    if (tx_length == 0 || tx_length > MAX_TX_LENGTH) return ERROR_INVALID_ARGUMENT;
    memcpy(data->frame, tx_data, tx_length);
    append_crc_a(data->frame, tx_length);
    memset(data->coded, 0, sizeof(data->coded));
    encrypt(data, 0, data->frame, tx_length + CHECKSUM_LENGTH, false);

    size_t length = 0;
    const error_t error = exchange_encrypted(device, tx_length + CHECKSUM_LENGTH, timeout_ms, &length);
    if (error != ERROR_NONE) return error;
    // A tag refuses a command with 4 bits
    if (length < CHECKSUM_LENGTH) return ERROR_IO;
    for (size_t i = 0; i < length; i++) {
        // The decrypted bytes never overtake the encrypted ones
        data->received[i] = static_cast<uint8_t>(extract_byte(data->received, i) ^ crypto1_next(data->cipher, 0, false, 8));
    }
    length -= CHECKSUM_LENGTH;
    const uint16_t crc = nfc_crc_iso14443a(data->received, length);
    if (data->received[length] != (crc & 0xFF) || data->received[length + 1] != (crc >> 8)) return ERROR_IO;
    if (length > rx_capacity) return ERROR_BUFFER_OVERFLOW;
    memcpy(rx_data, data->received, length);
    *rx_length = length;
    return ERROR_NONE;
}

/** Proves to the tag that the reader has the key, and the other way around */
static error_t authenticate(Device* device, uint8_t block, NfcMifareKeyType key_type, const uint8_t* key) {
    auto* data = GET_DATA(device);
    uint8_t request[2 + CHECKSUM_LENGTH] = {key_type == NFC_MIFARE_KEY_A ? MIFARE_AUTHENTICATE_A : MIFARE_AUTHENTICATE_B, block};
    append_crc_a(request, 2);

    // The request and the nonce of the tag are encrypted when another sector was authenticated before
    const bool nested = data->encrypted;
    uint8_t tag_nonce_bytes[4];
    if (nested) {
        memset(data->coded, 0, sizeof(data->coded));
        encrypt(data, 0, request, sizeof(request), false);
        size_t length = 0;
        const error_t error = exchange_encrypted(device, sizeof(request), MIFARE_TIMEOUT_MS, &length);
        if (error != ERROR_NONE) return error;
        if (length != sizeof(tag_nonce_bytes)) return ERROR_IO;
        for (size_t i = 0; i < length; i++) tag_nonce_bytes[i] = static_cast<uint8_t>(extract_byte(data->received, i));
    } else {
        Reception reception;
        const error_t error = exchange(device, COMMAND_TRANSMIT_WITHOUT_CRC, request, sizeof(request) * 8, 0, MIFARE_TIMEOUT_MS, &reception);
        if (error != ERROR_NONE) return error;
        if (reception.length != sizeof(tag_nonce_bytes) || reception.last_bits != 0) return ERROR_IO;
        memcpy(tag_nonce_bytes, data->received, sizeof(tag_nonce_bytes));
    }

    crypto1_init(data->cipher, key);
    uint32_t tag_nonce = to_word(tag_nonce_bytes);
    const uint32_t key_stream = crypto1_next(data->cipher, data->mifare_uid ^ tag_nonce, nested, 32);
    if (nested) tag_nonce ^= key_stream;

    const uint32_t reader_nonce = get_ticks();
    const uint32_t answer = crypto1_advance_nonce(tag_nonce, 64);
    uint8_t values[8];
    for (int i = 0; i < 4; i++) {
        values[i] = static_cast<uint8_t>(reader_nonce >> (i * 8));
        values[4 + i] = static_cast<uint8_t>(answer >> (i * 8));
    }
    memset(data->coded, 0, sizeof(data->coded));
    encrypt(data, 0, values, 4, true);
    encrypt(data, 4, values + 4, 4, false);

    size_t length = 0;
    const error_t error = exchange_encrypted(device, sizeof(values), MIFARE_TIMEOUT_MS, &length);
    // The tag doesn't answer when the key is wrong
    if (error == ERROR_TIMEOUT) return ERROR_NOT_ALLOWED;
    if (error != ERROR_NONE) return error;
    if (length != 4) return ERROR_IO;
    uint8_t tag_answer[4];
    for (size_t i = 0; i < length; i++) tag_answer[i] = static_cast<uint8_t>(extract_byte(data->received, i));
    const uint32_t decrypted = to_word(tag_answer) ^ crypto1_next(data->cipher, 0, false, 32);
    return decrypted == crypto1_advance_nonce(tag_nonce, 96) ? ERROR_NONE : ERROR_NOT_ALLOWED;
}

// endregion

// region Setup

struct TechnologySettings {
    uint8_t mode;
    uint8_t bit_rate;
    uint8_t stream_mode;
    uint8_t receiver[4];
    uint8_t correlator[2];
    /** The overshoot and undershoot patterns */
    uint8_t shaping[4];
};

constexpr TechnologySettings ISO14443A_SETTINGS = {
    .mode = MODE_ISO14443A,
    .bit_rate = BIT_RATE_106,
    .stream_mode = 0x00,
    .receiver = {0x08, 0x2D, 0x00, 0x00},
    .correlator = {0x51, 0x00},
    .shaping = {0x40, 0x03, 0x40, 0x03},
};

constexpr TechnologySettings FELICA_SETTINGS = {
    .mode = MODE_FELICA | MODE_AM,
    .bit_rate = BIT_RATE_212,
    .stream_mode = 0x00,
    .receiver = {0x13, 0x2D, 0x00, 0x00},
    .correlator = {0x58, 0x00},
    .shaping = {0x00, 0x00, 0x00, 0x00},
};

constexpr TechnologySettings ISO15693_SETTINGS = {
    .mode = MODE_SUBCARRIER_STREAM,
    .bit_rate = BIT_RATE_106,
    // 424 kHz subcarrier with 8 pulses per received bit, and sent bits of 9.44 us
    .stream_mode = 0x38,
    .receiver = {0x13, 0x2D, 0x00, 0x00},
    .correlator = {0x13, 0x01},
    .shaping = {0x00, 0x00, 0x00, 0x00},
};

static error_t set_technology(Device* device, NfcTechnology technology) {
    const auto& settings = technology == NFC_TECHNOLOGY_FELICA ? FELICA_SETTINGS
        : technology == NFC_TECHNOLOGY_ISO15693                ? ISO15693_SETTINGS
                                                               : ISO14443A_SETTINGS;
    GET_DATA(device)->technology = technology;
    error_t error = run_command(device, COMMAND_STOP);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_MODE, settings.mode);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_BIT_RATE, settings.bit_rate);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_STREAM_MODE, settings.stream_mode);
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_RECEIVER_1, settings.receiver, sizeof(settings.receiver));
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_CORRELATOR_1, settings.correlator, sizeof(settings.correlator));
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_OVERSHOOT_1, settings.shaping, sizeof(settings.shaping));
    return error;
}

static error_t enable_oscillator(Device* device) {
    error_t error = write_register(device, REGISTER_OPERATION_CONTROL, OPERATION_ENABLE);
    for (int i = 0; error == ERROR_NONE && i < 20; i++) {
        uint8_t display = 0;
        error = read_registers(device, REGISTER_AUXILIARY_DISPLAY, &display, 1);
        if (error == ERROR_NONE && (display & DISPLAY_OSCILLATOR_OK) != 0) return ERROR_NONE;
        delay_millis(1);
    }
    return error != ERROR_NONE ? error : ERROR_TIMEOUT;
}

/** The chip needs to know whether it runs on 3.3 V or 5 V */
static error_t configure_supply(Device* device) {
    uint32_t interrupts = 0;
    uint8_t result = 0;
    error_t error = change_register(device, REGISTER_REGULATOR_CONTROL, REGULATOR_MEASURE_MASK, 0);
    if (error == ERROR_NONE) error = read_interrupts(device, &interrupts);
    if (error == ERROR_NONE) error = run_command(device, COMMAND_MEASURE_VDD);
    if (error == ERROR_NONE) error = wait_for_interrupt(device, INTERRUPT_COMMAND_DONE, 20, &interrupts);
    if (error == ERROR_NONE) error = read_registers(device, REGISTER_AD_RESULT, &result, 1);
    if (error != ERROR_NONE) return error;

    const uint32_t millivolts = result * 234U / 10U;
    LOG_I(TAG, "Supply %u mV", static_cast<unsigned>(millivolts));
    error = change_register(device, REGISTER_IO_CONFIGURATION_2, IO2_SUPPLY_3V, millivolts < 3600 ? IO2_SUPPLY_3V : 0);
    // Setting and clearing the manual mode resets the regulators before they are adjusted
    if (error == ERROR_NONE) error = change_register(device, REGISTER_REGULATOR_CONTROL, 0, REGULATOR_MANUAL);
    if (error == ERROR_NONE) error = change_register(device, REGISTER_REGULATOR_CONTROL, REGULATOR_MANUAL, 0);
    if (error == ERROR_NONE) error = run_command(device, COMMAND_ADJUST_REGULATORS);
    delay_millis(6);
    return error;
}

static bool is_st25r3916(uint8_t identity) {
    return (identity & IDENTITY_TYPE_MASK) == IDENTITY_TYPE_ST25R3916;
}

static error_t initialize(Device* device) {
    error_t error = run_command(device, COMMAND_SET_DEFAULT);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_IO_CONFIGURATION_2, IO2_STRONG_DRIVER);
    uint8_t identity = 0;
    if (error == ERROR_NONE) error = read_registers(device, REGISTER_IDENTITY, &identity, 1);
    if (error != ERROR_NONE) return error;
    if (!is_st25r3916(identity)) {
        LOG_E(TAG, "Unknown identity %02X", identity);
        return ERROR_NOT_FOUND;
    }

    constexpr uint8_t interrupt_masks[4] = {};
    constexpr uint8_t antenna_tuning[2] = {0x82, 0x82};
    error = write_register(device, REGISTER_IO_CONFIGURATION_1, IO1_CLOCK_OUTPUT_OFF);
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_MASK_INTERRUPTS, interrupt_masks, sizeof(interrupt_masks));
    if (error == ERROR_NONE) error = enable_oscillator(device);
    if (error == ERROR_NONE) error = configure_supply(device);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_AUXILIARY, AUXILIARY_NO_RX_CRC);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_TIMER_CONTROL, TIMER_NO_RESPONSE_STEP_4096);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_TX_DRIVER, TX_DRIVER_AM_10_PERCENT);
    if (error == ERROR_NONE) error = write_registers(device, REGISTER_ANTENNA_TUNING_A, antenna_tuning, sizeof(antenna_tuning));
    if (error == ERROR_NONE) error = change_register(device, REGISTER_RESISTIVE_AM, 0, RESISTIVE_AM_MINIMUM_NON_OVERLAP);
    if (error == ERROR_NONE) error = change_register(device, REGISTER_AUXILIARY_MODULATION, MODULATION_REGULATOR_AM_OFF | MODULATION_RESISTIVE_AM, 0);
    if (error == ERROR_NONE) error = change_register(device, REGISTER_EMD_SUPPRESSION, 0, EMD_START_ON_4_BITS);
    return error;
}

static error_t disable_field(Device* device) {
    auto* data = GET_DATA(device);
    data->field_enabled = false;
    data->tag_selected = false;
    run_command(device, COMMAND_STOP);
    // Also stops the oscillator. The registers keep their values.
    return write_register(device, REGISTER_OPERATION_CONTROL, 0);
}

// endregion

// region Detection

static error_t detect_iso14443a(Device* device, NfcTag* tag) {
    auto* data = GET_DATA(device);
    Reception reception;
    error_t error = exchange(device, COMMAND_TRANSMIT_WUPA, nullptr, 0, ISO14443A_ANTICOLLISION, ANTICOLLISION_TIMEOUT_MS, &reception);
    if (error != ERROR_NONE) return error;
    if (reception.length < 2) return ERROR_IO;

    *tag = {};
    tag->technology = NFC_TECHNOLOGY_ISO14443A;
    tag->atqa[0] = data->received[0];
    tag->atqa[1] = data->received[1];

    for (const uint8_t select: CASCADE_LEVELS) {
        // The select code, the number of valid bits, 4 bytes of the UID and their checksum
        uint8_t frame[7] = {select};
        size_t bytes = 2;
        uint8_t bits = 0;
        while (true) {
            frame[1] = static_cast<uint8_t>((bytes << 4) | bits);
            const auto known_mask = static_cast<uint8_t>((1 << bits) - 1);
            const uint8_t known_bits = frame[bytes] & known_mask;
            error = exchange(device, COMMAND_TRANSMIT_WITHOUT_CRC, frame, bytes * 8 + bits, ISO14443A_ANTICOLLISION, ANTICOLLISION_TIMEOUT_MS, &reception);
            if (error != ERROR_NONE) return error;
            const size_t copied = std::min(reception.length, sizeof(frame) - bytes);
            if (copied == 0) return ERROR_IO;
            memcpy(frame + bytes, data->received, copied);
            frame[bytes] = static_cast<uint8_t>((frame[bytes] & ~known_mask) | known_bits);
            if (!reception.collision) {
                if (bytes + copied != sizeof(frame)) return ERROR_IO;
                break;
            }

            // Continues with the tags that have a 1 at the position of the collision
            uint8_t collision = 0;
            error = read_registers(device, REGISTER_COLLISION, &collision, 1);
            if (error != ERROR_NONE) return error;
            const size_t collision_byte = collision >> 4;
            const uint8_t collision_bit = (collision >> 1) & 0x07;
            const size_t previous_position = bytes * 8 + bits;
            const size_t position = collision_byte * 8 + collision_bit;
            if (position < previous_position || collision_byte >= sizeof(frame) - 1) return ERROR_IO;
            frame[collision_byte] = static_cast<uint8_t>((frame[collision_byte] & ((1 << collision_bit) - 1)) | (1 << collision_bit));
            bytes = (position + 1) / 8;
            bits = (position + 1) % 8;
            if (bytes == sizeof(frame) - 1) {
                // All bits of the UID are known
                frame[6] = frame[2] ^ frame[3] ^ frame[4] ^ frame[5];
                break;
            }
        }
        if ((frame[2] ^ frame[3] ^ frame[4] ^ frame[5]) != frame[6]) return ERROR_IO;

        frame[1] = 0x70;
        size_t length = 0;
        error = exchange_frame(device, frame, sizeof(frame), &tag->sak, 1, &length, ANTICOLLISION_TIMEOUT_MS);
        if (error != ERROR_NONE) return error;
        if (length != 1) return ERROR_IO;

        // An incomplete UID starts with a cascade tag that isn't part of it
        const bool complete = (tag->sak & SAK_CASCADE) == 0;
        const size_t skipped = complete ? 0 : 1;
        memcpy(tag->uid + tag->uid_length, frame + 2 + skipped, 4 - skipped);
        tag->uid_length += 4 - skipped;
        if (complete) return ERROR_NONE;
    }
    return ERROR_IO;
}

static error_t detect_felica(Device* device, NfcTag* tag) {
    // Polls for every system code, in one time slot
    constexpr uint8_t request[] = {0x06, 0x00, 0xFF, 0xFF, 0x00, 0x00};
    uint8_t response[20] = {};
    size_t length = 0;
    const error_t error = exchange_frame(device, request, sizeof(request), response, sizeof(response), &length, DETECT_TIMEOUT_MS);
    if (error != ERROR_NONE) return error;
    if (length < 18 || response[1] != 0x01) return ERROR_IO;
    *tag = {};
    tag->technology = NFC_TECHNOLOGY_FELICA;
    tag->uid_length = 8;
    memcpy(tag->uid, response + 2, 8);
    return ERROR_NONE;
}

static error_t detect_iso15693(Device* device, NfcTag* tag) {
    // Inventory with one time slot at the high data rate
    constexpr uint8_t request[] = {0x26, 0x01, 0x00};
    uint8_t response[10] = {};
    size_t length = 0;
    const error_t error = exchange_frame(device, request, sizeof(request), response, sizeof(response), &length, DETECT_TIMEOUT_MS);
    if (error != ERROR_NONE) return error;
    if (length != sizeof(response) || (response[0] & 0x01) != 0) return ERROR_IO;
    *tag = {};
    tag->technology = NFC_TECHNOLOGY_ISO15693;
    tag->uid_length = 8;
    // The UID is sent with its last byte first
    std::reverse_copy(response + 2, response + 10, tag->uid);
    return ERROR_NONE;
}

// endregion

extern "C" {

// region NfcApi

static error_t get_technologies(Device*, uint32_t* technologies) {
    *technologies = NFC_TECHNOLOGY_ISO14443A | NFC_TECHNOLOGY_FELICA | NFC_TECHNOLOGY_ISO15693;
    return ERROR_NONE;
}

static error_t set_field_enabled(Device* device, bool enabled) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    // Always turned off, because the field can still be on after an error
    if (!enabled) return disable_field(device);
    if (data->field_enabled) return ERROR_NONE;
    error_t error = enable_oscillator(device);
    if (error == ERROR_NONE) error = write_register(device, REGISTER_OPERATION_CONTROL, OPERATION_ENABLE | OPERATION_RX | OPERATION_TX);
    if (error != ERROR_NONE) {
        disable_field(device);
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
    data->encrypted = false;
    data->field_enabled = false;

    // Tags that were selected or halted only answer again after the field was off
    error_t error = write_register(device, REGISTER_OPERATION_CONTROL, OPERATION_ENABLE);
    if (error != ERROR_NONE) return error;
    delay_millis(FIELD_RESET_MS);
    error = write_register(device, REGISTER_OPERATION_CONTROL, OPERATION_ENABLE | OPERATION_RX | OPERATION_TX);
    if (error != ERROR_NONE) return error;
    data->field_enabled = true;
    delay_millis(GUARD_MS);

    struct Detector {
        NfcTechnology technology;
        error_t (*detect)(Device* device, NfcTag* tag);
        uint32_t guard_ms;
    };
    constexpr Detector detectors[] = {
        {NFC_TECHNOLOGY_ISO14443A, detect_iso14443a, 0},
        {NFC_TECHNOLOGY_ISO15693, detect_iso15693, 0},
        {NFC_TECHNOLOGY_FELICA, detect_felica, FELICA_GUARD_MS - GUARD_MS},
    };
    for (const auto& detector: detectors) {
        if ((technologies & detector.technology) == 0) continue;
        error = set_technology(device, detector.technology);
        if (error != ERROR_NONE) return error;
        delay_millis(detector.guard_ms);
        NfcTag found;
        error = detector.detect(device, &found);
        if (error == ERROR_NONE) {
            data->tag_selected = true;
            if (found.technology == NFC_TECHNOLOGY_ISO14443A) data->mifare_uid = to_word(found.uid + found.uid_length - 4);
            *tag = found;
            return ERROR_NONE;
        }
        // A damaged response can come from a tag of this technology that is still too far away, or from noise
        if (error != ERROR_TIMEOUT && error != ERROR_IO) return error;
    }
    return ERROR_NOT_FOUND;
}

static error_t transceive(Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected) return ERROR_INVALID_STATE;
    const auto exchange_function = data->encrypted ? exchange_mifare_frame : exchange_frame;
    return exchange_function(device, tx_data, tx_length, rx_data, rx_capacity, rx_length, timeout_ms);
}

static error_t type2_write_page(Device* device, uint8_t page, const uint8_t page_data[4]) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected || data->technology != NFC_TECHNOLOGY_ISO14443A) return ERROR_INVALID_STATE;

    uint8_t frame[6 + CHECKSUM_LENGTH] = {TYPE2_WRITE, page, page_data[0], page_data[1], page_data[2], page_data[3]};
    append_crc_a(frame, 6);
    Reception reception;
    const error_t error = exchange(device, COMMAND_TRANSMIT_WITHOUT_CRC, frame, sizeof(frame) * 8, 0, WRITE_TIMEOUT_MS, &reception);
    if (error != ERROR_NONE) return error;
    if (reception.length != 1 || reception.last_bits != 4) return ERROR_IO;
    return (data->received[0] & 0x0F) == TYPE2_ACKNOWLEDGE ? ERROR_NONE : ERROR_NOT_ALLOWED;
}

static error_t mifare_authenticate(Device* device, uint8_t block, NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]) {
    auto* data = GET_DATA(device);
    const tt::MutexGuard guard(data->mutex);
    if (!data->tag_selected || data->technology != NFC_TECHNOLOGY_ISO14443A) return ERROR_INVALID_STATE;
    const error_t error = authenticate(device, block, key_type, key);
    data->encrypted = error == ERROR_NONE;
    data->tag_selected = error == ERROR_NONE;
    return error;
}

static constexpr NfcApi ST25R3916_NFC_API = {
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
    if (data->spi_device != nullptr) spi_controller_remove_device(device_get_parent(device), data->spi_device);
    if (data->pin_irq != nullptr) gpio_descriptor_release(data->pin_irq);
    if (data->pin_enable != nullptr) {
        gpio_descriptor_set_level(data->pin_enable, false);
        gpio_descriptor_release(data->pin_enable);
    }
    memory_free(data->bus_tx);
    memory_free(data->bus_rx);
    mutex_destruct(&data->mutex);
    device_set_driver_data(device, nullptr);
    tt::deleteObject(data);
}

static error_t allocate_buffers(St25r3916Data* data) {
    constexpr MemoryPolicy dma_policy = {.required = MEMORY_CAPABILITY_INTERNAL | MEMORY_CAPABILITY_DMA, .desired = 0, .alignment = 0};
    data->bus_tx = static_cast<uint8_t*>(memory_calloc_with_policy(1, BUS_BUFFER_LENGTH, &dma_policy));
    data->bus_rx = static_cast<uint8_t*>(memory_calloc_with_policy(1, BUS_BUFFER_LENGTH, &dma_policy));
    return data->bus_tx != nullptr && data->bus_rx != nullptr ? ERROR_NONE : ERROR_OUT_OF_MEMORY;
}

/** Takes the pins and the chip-select of a chip on an SPI bus */
static error_t acquire_spi_resources(Device* device) {
    auto* data = GET_DATA(device);
    const auto* config = GET_CONFIG(device);
    data->pin_irq = gpio_descriptor_acquire(config->pin_irq.gpio_controller, config->pin_irq.pin, GPIO_FLAG_DIRECTION_INPUT, GPIO_OWNER_GPIO);
    if (data->pin_irq == nullptr) return ERROR_RESOURCE;
    if (config->pin_enable.gpio_controller != nullptr) {
        data->pin_enable = gpio_descriptor_acquire(config->pin_enable.gpio_controller, config->pin_enable.pin, GPIO_FLAG_DIRECTION_OUTPUT | (config->pin_enable.flags & GPIO_FLAG_ACTIVE_LOW), GPIO_OWNER_GPIO);
        if (data->pin_enable == nullptr) return ERROR_RESOURCE;
        const error_t error = gpio_descriptor_set_level(data->pin_enable, true);
        if (error != ERROR_NONE) return error;
        delay_millis(10);
    }
    const SpiDeviceConfig spi_config = {
        .clock_speed_hz = config->spi_frequency_khz * 1000,
        .mode = 1,
        .cs_index = config->reg,
        .half_duplex = false,
    };
    return spi_controller_add_device(device_get_parent(device), &spi_config, &data->spi_device);
}

static error_t start_with(Device* device, error_t (*acquire_resources)(Device* device)) {
    auto* data = tt::newObject<St25r3916Data>();
    if (data == nullptr) return ERROR_OUT_OF_MEMORY;
    mutex_construct(&data->mutex);
    device_set_driver_data(device, data);

    error_t error = allocate_buffers(data);
    if (error == ERROR_NONE) error = acquire_resources(device);
    if (error == ERROR_NONE) {
        error = initialize(device);
        const error_t disable_error = disable_field(device);
        if (error == ERROR_NONE) error = disable_error;
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to start: %s", error_to_string(error));
        free_data(device);
    }
    return error;
}

static bool is_address_valid(const Device* device, int32_t reg) {
    if (reg == device->address) return true;
    LOG_E(TAG, "reg (%d) does not match the node's unit address (%d)", static_cast<int>(reg), static_cast<int>(device->address));
    return false;
}

static error_t start(Device* device) {
    check(device_get_type(device_get_parent(device)) == &SPI_CONTROLLER_TYPE);
    if (!is_address_valid(device, GET_CONFIG(device)->reg)) return ERROR_INVALID_STATE;
    return start_with(device, acquire_spi_resources);
}

static error_t start_i2c(Device* device) {
    check(device_get_type(device_get_parent(device)) == &I2C_CONTROLLER_TYPE);
    if (!is_address_valid(device, static_cast<const St25r3916I2cConfig*>(device->config)->reg)) return ERROR_INVALID_STATE;
    return start_with(device, [](Device*) { return ERROR_NONE; });
}

/** Tells whether the chip is on the bus. A started chip that lost its settings was disconnected, so it has to start again. */
static error_t probe_i2c(Device* device) {
    auto* bus = device_get_parent(device);
    const auto address = static_cast<uint8_t>(device->address);
    error_t error = i2c_controller_has_device_at_address(bus, address, I2C_TIMEOUT);
    if (error != ERROR_NONE) return error;

    const auto read = [bus, address](uint8_t reg, uint8_t* value) {
        const uint8_t request = BUS_READ_REGISTER | reg;
        return i2c_controller_write_read(bus, address, &request, 1, value, 1, I2C_TIMEOUT);
    };
    uint8_t identity = 0;
    error = read(REGISTER_IDENTITY, &identity);
    if (error != ERROR_NONE) return error;
    if (!is_st25r3916(identity)) return ERROR_NOT_FOUND;
    if (!device_is_ready(device)) return ERROR_NONE;
    uint8_t configuration = 0;
    error = read(REGISTER_IO_CONFIGURATION_1, &configuration);
    if (error != ERROR_NONE) return error;
    return configuration == IO1_CLOCK_OUTPUT_OFF ? ERROR_NONE : ERROR_NOT_FOUND;
}

static error_t stop(Device* device) {
    disable_field(device);
    free_data(device);
    return ERROR_NONE;
}

// endregion

Driver st25r3916_driver = {
    .name = "st25r3916",
    .compatible = (const char*[]) {"st,st25r3916", nullptr},
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &ST25R3916_NFC_API,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};

Driver st25r3916_i2c_driver = {
    .name = "st25r3916-i2c",
    .compatible = (const char*[]) {"st,st25r3916-i2c", nullptr},
    .start_device = start_i2c,
    .stop_device = stop,
    .probe = probe_i2c,
    .api = &ST25R3916_NFC_API,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};
}
