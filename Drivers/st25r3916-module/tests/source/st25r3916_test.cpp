// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "fake_gpio.h"

#include <drivers/crypto1.h>
#include <drivers/nfc_checksum.h>
#include <drivers/st25r3916.h>
#include <drivers/st25r3916_registers.h>
#include <st25r3916_module.h>

#include <tactility/drivers/grove.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/nfc.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/freertos/task.h>
#include <tactility/module.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

using Bytes = std::vector<uint8_t>;

namespace {

constexpr gpio_pin_t PIN_IRQ = 0;
constexpr gpio_pin_t PIN_ENABLE = 1;

/** An ISO 14443A tag. It has as many cascade levels as its UID needs. */
struct FakeTypeA {
    Bytes uid;
    uint8_t sak;
    size_t level = 0;
    bool selected = false;

    size_t level_count() const { return uid.size() == 4 ? 1 : uid.size() == 7 ? 2
                                                                              : 3; }

    /** The UID part of the current cascade level with its checksum */
    Bytes part() const {
        Bytes result;
        if (level + 1 < level_count()) {
            result = {0x88, uid[level * 3], uid[level * 3 + 1], uid[level * 3 + 2]};
        } else {
            result.assign(uid.end() - 4, uid.end());
        }
        result.push_back(result[0] ^ result[1] ^ result[2] ^ result[3]);
        return result;
    }
};

/** What the antenna receives */
struct Response {
    Bytes data;
    uint8_t last_bits = 0;
    /** The position of a collision, from the start of the sent frame */
    int collision_bit = -1;
};

/** The encryption of a MIFARE Classic tag */
struct FakeMifare {
    Bytes key_a;
    Bytes key_b;
    uint32_t nonce = 0x6C16A482;
    Crypto1 cipher {};
    bool nonce_sent = false;
    bool authenticated = false;
    /** The authenticated sector */
    int sector = -1;
};

struct FakeChip {
    uint8_t registers[256] = {};
    Bytes fifo;
    std::vector<FakeTypeA> type_a;
    Bytes felica_response;
    Bytes iso15693_uid;
    /** The data that a selected tag answers with, without checksum */
    Bytes data_response;
    uint8_t write_response = 0x0A;
    Bytes last_frame;
    bool damage_checksum = false;
    uint8_t identity = 0x2A;
    bool field = false;
    FakeMifare mifare;
    /** Whether the chip is connected to the I2C bus */
    bool connected = true;
    /** Whether transfers on the SPI bus fail */
    bool refuse_transfers = false;
    /** Whether transfers that turn the field on fail */
    bool refuse_field = false;
};

FakeChip chip;

void raise(uint32_t interrupts) {
    for (int i = 0; i < 4; i++) {
        chip.registers[REGISTER_INTERRUPTS + i] |= static_cast<uint8_t>(interrupts >> (i * 8));
    }
    fake_gpio_levels[PIN_IRQ] = true;
}

Bytes with_crc_a(Bytes data) {
    const uint16_t crc = nfc_crc_iso14443a(data.data(), data.size());
    data.push_back(static_cast<uint8_t>(crc));
    data.push_back(static_cast<uint8_t>(crc >> 8));
    return data;
}

bool get_bit(const Bytes& data, size_t index) { return ((data[index / 8] >> (index % 8)) & 1) != 0; }

/** All tags that match the known bits answer with the rest at the same time */
bool answer_anticollision(const Bytes& frame, size_t bits, Response& response) {
    std::vector<Bytes> parts;
    const size_t level = (frame[0] - 0x93) / 2;
    CHECK_EQ(frame[1], ((bits / 8) << 4) | (bits % 8));
    for (auto& tag: chip.type_a) {
        if (tag.level != level) continue;
        const Bytes part = tag.part();
        bool matches = true;
        for (size_t i = 16; i < bits; i++) matches &= get_bit(frame, i) == get_bit(part, i - 16);
        if (matches) parts.push_back(part);
    }
    if (parts.empty()) return false;

    size_t end = 40;
    for (size_t i = bits - 16; i < 40; i++) {
        for (const auto& part: parts) {
            if (get_bit(part, i) != get_bit(parts[0], i)) end = std::min(end, i);
        }
    }
    const size_t first_byte = (bits - 16) / 8;
    const size_t last_byte = std::min<size_t>(end, 39) / 8;
    response.data.assign(parts[0].begin() + first_byte, parts[0].begin() + last_byte + 1);
    // The bits that the reader sent aren't received
    response.data[0] &= static_cast<uint8_t>(0xFF << (bits % 8));
    if (end < 40) response.collision_bit = static_cast<int>(end + 16);
    return true;
}

bool answer_iso14443a(const Bytes& frame, size_t bits, bool anticollision, Response& response) {
    if (anticollision) return answer_anticollision(frame, bits, response);

    const Bytes payload(frame.begin(), frame.end() - 2);
    CHECK_EQ(with_crc_a(payload), frame);
    chip.last_frame = payload;
    if (payload[0] >= 0x93 && payload[0] <= 0x97 && payload[1] == 0x70) {
        const size_t level = (payload[0] - 0x93) / 2;
        for (auto& tag: chip.type_a) {
            if (tag.level != level || !std::equal(payload.begin() + 2, payload.end(), tag.part().begin())) continue;
            const bool complete = level + 1 == tag.level_count();
            tag.selected = complete;
            if (!complete) tag.level++;
            response.data = with_crc_a({static_cast<uint8_t>(complete ? tag.sak : 0x04)});
            return true;
        }
        return false;
    }
    if (payload[0] == 0xA2) {
        response.data = {chip.write_response};
        response.last_bits = 4;
        return true;
    }
    if (chip.data_response.empty()) return false;
    response.data = with_crc_a(chip.data_response);
    return true;
}

uint32_t to_word(const Bytes& data, size_t offset) {
    return data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | (static_cast<uint32_t>(data[offset + 3]) << 24);
}

/** Sends a tag's encrypted answer, with a parity bit after each byte */
Response encrypt_response(const Bytes& data, uint32_t nonce_input = 0) {
    Response response;
    const size_t bits = data.size() * 9;
    response.data.assign((bits + 7) / 8, 0);
    response.last_bits = bits % 8;
    for (size_t i = 0; i < data.size(); i++) {
        const uint8_t input = static_cast<uint8_t>(i < sizeof(nonce_input) ? nonce_input >> (i * 8) : 0);
        const auto value = static_cast<uint8_t>(data[i] ^ crypto1_next(chip.mifare.cipher, input, false, 8));
        for (int bit = 0; bit < 8; bit++) response.data[(i * 9 + bit) / 8] |= static_cast<uint8_t>(((value >> bit) & 1) << ((i * 9 + bit) % 8));
    }
    return response;
}

/** A MIFARE Classic tag of which every block holds its own number */
bool answer_mifare(const Bytes& frame, size_t bits, Response& response) {
    auto& mifare = chip.mifare;
    const bool no_parity = (chip.registers[REGISTER_ISO14443A] & ISO14443A_NO_TX_PARITY) != 0;
    const bool encrypted = mifare.authenticated || mifare.nonce_sent;
    CHECK_EQ(no_parity, encrypted);
    CHECK_EQ((chip.registers[REGISTER_ISO14443A] & ISO14443A_NO_RX_PARITY) != 0, encrypted);
    Bytes data = frame;
    bool parity_valid = true;
    if (encrypted) {
        REQUIRE_EQ(bits % 9, 0);
        data.clear();
        for (size_t i = 0; i < bits / 9; i++) {
            uint8_t value = 0;
            for (int bit = 0; bit < 8; bit++) value |= static_cast<uint8_t>(get_bit(frame, i * 9 + bit) << bit);
            // The first 4 bytes after the nonce of the tag are the one of the reader
            const bool is_nonce = mifare.nonce_sent && i < 4;
            value ^= static_cast<uint8_t>(crypto1_next(mifare.cipher, is_nonce ? value : 0, is_nonce, 8));
            const bool parity = get_bit(frame, i * 9 + 8) != crypto1_peek_bit(mifare.cipher);
            parity_valid &= parity == ((std::popcount(value) & 1) == 0);
            data.push_back(value);
        }
    }
    // A tag ignores damaged frames, such as those with another key
    if (!parity_valid) {
        mifare.nonce_sent = false;
        mifare.authenticated = false;
        return false;
    }
    if (mifare.nonce_sent) {
        mifare.nonce_sent = false;
        REQUIRE_EQ(data.size(), 8);
        if (to_word(data, 4) != crypto1_advance_nonce(mifare.nonce, 64)) return false;
        const uint32_t word = crypto1_advance_nonce(mifare.nonce, 96);
        response = encrypt_response({static_cast<uint8_t>(word), static_cast<uint8_t>(word >> 8), static_cast<uint8_t>(word >> 16), static_cast<uint8_t>(word >> 24)});
        mifare.authenticated = true;
        return true;
    }

    const Bytes payload(data.begin(), data.end() - 2);
    CHECK_EQ(with_crc_a(payload), data);
    if (payload[0] == 0x60 || payload[0] == 0x61) {
        const auto& uid = chip.type_a[0].uid;
        const Bytes nonce = {static_cast<uint8_t>(mifare.nonce), static_cast<uint8_t>(mifare.nonce >> 8), static_cast<uint8_t>(mifare.nonce >> 16), static_cast<uint8_t>(mifare.nonce >> 24)};
        crypto1_init(mifare.cipher, payload[0] == 0x60 ? mifare.key_a.data() : mifare.key_b.data());
        response = encrypt_response(nonce, to_word(uid, uid.size() - 4) ^ mifare.nonce);
        if (!mifare.authenticated) response = {.data = nonce};
        mifare.authenticated = false;
        mifare.nonce_sent = true;
        mifare.sector = payload[1] / 4;
        return true;
    }
    if (!mifare.authenticated || payload[0] != 0x30) return false;
    if (payload[1] / 4 != mifare.sector) {
        response.data = {0x04};
        response.last_bits = 4;
        return true;
    }
    response = encrypt_response(with_crc_a(Bytes(16, payload[1])));
    return true;
}

Bytes decode_iso15693_request(const Bytes& coded) {
    CHECK_EQ(coded.front(), 0x21);
    CHECK_EQ(coded.back(), 0x04);
    Bytes data;
    for (size_t i = 1; i + 4 < coded.size() + 0; i += 4) {
        uint8_t value = 0;
        for (int pair = 0; pair < 4; pair++) {
            const uint8_t symbol = coded[i + pair];
            value |= static_cast<uint8_t>((symbol == 0x02 ? 0 : symbol == 0x08 ? 1
                                               : symbol == 0x20                ? 2
                                                                               : 3)
                                          << (pair * 2));
        }
        data.push_back(value);
    }
    return data;
}

Bytes encode_iso15693_response(Bytes data) {
    const uint16_t crc = nfc_crc_iso15693(data.data(), data.size());
    data.push_back(static_cast<uint8_t>(crc));
    data.push_back(static_cast<uint8_t>(crc >> 8));
    std::vector<bool> stream = {true, true, true, false, true};
    for (const uint8_t byte: data) {
        for (int bit = 0; bit < 8; bit++) {
            const bool one = ((byte >> bit) & 1) != 0;
            stream.push_back(!one);
            stream.push_back(one);
        }
    }
    for (const bool bit: {true, false, true, true, true}) stream.push_back(bit);
    Bytes coded((stream.size() + 7) / 8);
    for (size_t i = 0; i < stream.size(); i++) coded[i / 8] |= static_cast<uint8_t>(stream[i] << (i % 8));
    return coded;
}

bool answer(uint8_t command, const Bytes& frame, size_t bits, Response& response) {
    switch (chip.registers[REGISTER_MODE] & 0x78) {
        case MODE_ISO14443A:
            if (command == COMMAND_TRANSMIT_WUPA) {
                if (chip.type_a.empty()) return false;
                response.data = {0x44, 0x00};
                return true;
            }
            if (!chip.mifare.key_a.empty() && chip.type_a[0].selected) return answer_mifare(frame, bits, response);
            return answer_iso14443a(frame, bits, (chip.registers[REGISTER_ISO14443A] & ISO14443A_ANTICOLLISION) != 0, response);
        case MODE_FELICA: {
            if (chip.felica_response.empty()) return false;
            CHECK_EQ(frame[0], frame.size() - 2);
            response.data = chip.felica_response;
            const uint16_t crc = nfc_crc_felica(response.data.data(), response.data.size());
            response.data.push_back(static_cast<uint8_t>(crc >> 8));
            response.data.push_back(static_cast<uint8_t>(crc));
            return true;
        }
        case MODE_SUBCARRIER_STREAM: {
            if (chip.iso15693_uid.empty()) return false;
            const Bytes request = decode_iso15693_request(frame);
            const uint16_t crc = nfc_crc_iso15693(request.data(), request.size() - 2);
            CHECK_EQ(request[request.size() - 2], (crc & 0xFF));
            CHECK_EQ(request[request.size() - 1], (crc >> 8));
            Bytes data;
            if (request[1] == 0x01) {
                data = {0x00, 0x00};
                data.insert(data.end(), chip.iso15693_uid.rbegin(), chip.iso15693_uid.rend());
            } else {
                chip.last_frame.assign(request.begin(), request.end() - 2);
                data = chip.data_response;
            }
            response.data = encode_iso15693_response(data);
            return true;
        }
        default:
            return false;
    }
}

void transmit(uint8_t command) {
    CHECK(chip.field);
    const size_t bits = (chip.registers[REGISTER_TX_BYTES_1] << 8) | chip.registers[REGISTER_TX_BYTES_1 + 1];
    const Bytes frame = chip.fifo;
    CHECK_EQ(frame.size(), (bits + 7) / 8);
    chip.fifo.clear();
    chip.registers[REGISTER_FIFO_STATUS_1 + 1] = 0;
    Response response;
    if (!answer(command, frame, bits, response)) {
        raise(INTERRUPT_NO_RESPONSE);
        return;
    }
    if (chip.damage_checksum) response.data.back() ^= 0x01;
    chip.fifo = response.data;
    chip.registers[REGISTER_FIFO_STATUS_1 + 1] = static_cast<uint8_t>(response.last_bits << 1);
    if (response.collision_bit >= 0) {
        chip.registers[REGISTER_COLLISION] = static_cast<uint8_t>(((response.collision_bit / 8) << 4) | ((response.collision_bit % 8) << 1));
        raise(INTERRUPT_COLLISION);
    }
    raise(INTERRUPT_RX_END);
}

void run_command(uint8_t command) {
    switch (command) {
        case COMMAND_SET_DEFAULT:
            memset(chip.registers, 0, sizeof(chip.registers));
            chip.registers[REGISTER_IDENTITY] = chip.identity;
            break;
        case COMMAND_CLEAR_FIFO:
            chip.fifo.clear();
            break;
        case COMMAND_MEASURE_VDD:
            chip.registers[REGISTER_AD_RESULT] = 141;
            raise(INTERRUPT_COMMAND_DONE);
            break;
        case COMMAND_TRANSMIT_WITHOUT_CRC:
        case COMMAND_TRANSMIT_WUPA:
            transmit(command);
            break;
        default:
            break;
    }
}

uint8_t read_register(uint8_t reg) {
    if (reg == REGISTER_FIFO_STATUS_1) return static_cast<uint8_t>(chip.fifo.size());
    if (reg == REGISTER_FIFO_STATUS_1 + 1) return static_cast<uint8_t>(((chip.fifo.size() >> 8) << 6) | chip.registers[reg]);
    const uint8_t value = chip.registers[reg];
    if (reg >= REGISTER_INTERRUPTS && reg < REGISTER_INTERRUPTS + 4) {
        chip.registers[reg] = 0;
        fake_gpio_levels[PIN_IRQ] = false;
    }
    return value;
}

void write_register(uint8_t reg, uint8_t value) {
    chip.registers[reg] = value;
    if (reg == REGISTER_OPERATION_CONTROL) {
        chip.registers[REGISTER_AUXILIARY_DISPLAY] = (value & OPERATION_ENABLE) != 0 ? DISPLAY_OSCILLATOR_OK : 0;
        const bool field = (value & OPERATION_TX) != 0;
        if (!field) {
            chip.mifare.authenticated = false;
            chip.mifare.nonce_sent = false;
            for (auto& tag: chip.type_a) {
                tag.level = 0;
                tag.selected = false;
            }
        }
        chip.field = field;
    }
}

/** @param[out] rx receives a byte for each sent one */
void access_bus(const uint8_t* tx, uint8_t* rx, size_t length) {
    if (tx[0] == BUS_LOAD_FIFO) {
        chip.fifo.insert(chip.fifo.end(), tx + 1, tx + length);
    } else if (tx[0] == BUS_READ_FIFO) {
        CHECK_LE(length - 1, chip.fifo.size());
        std::copy_n(chip.fifo.begin(), length - 1, rx + 1);
        chip.fifo.erase(chip.fifo.begin(), chip.fifo.begin() + static_cast<long>(length - 1));
    } else {
        uint8_t space = 0;
        size_t offset = 0;
        if (tx[0] == COMMAND_SPACE_B_ACCESS) {
            space = SPACE_B;
            offset = 1;
        } else if (tx[0] >= 0xC0) {
            CHECK_EQ(length, 1);
            run_command(tx[0]);
            return;
        }
        const uint8_t reg = tx[offset] & 0x3F;
        const bool read = (tx[offset] & BUS_READ_REGISTER) != 0;
        for (size_t i = offset + 1; i < length; i++) {
            const auto address = static_cast<uint8_t>(space | (reg + i - offset - 1));
            if (read) rx[i] = read_register(address);
            else
                write_register(address, tx[i]);
        }
    }
}

const SpiControllerApi spi_api = {
    .lock = [](Device*) -> error_t { return ERROR_NONE; },
    .try_lock = [](Device*, TickType_t) -> error_t { return ERROR_NONE; },
    .unlock = [](Device*) -> error_t { return ERROR_NONE; },
    .add_device = [](Device*, const SpiDeviceConfig* config, SpiDevice** spi_device) -> error_t {
        CHECK_EQ(config->mode, 1);
        CHECK_EQ(config->cs_index, 3);
        *spi_device = reinterpret_cast<SpiDevice*>(&chip);
        return ERROR_NONE;
    },
    .remove_device = [](Device*, SpiDevice*) -> error_t { return ERROR_NONE; },
    .transmit = [](Device*, SpiDevice*, const void* tx_data, void* rx_data, size_t length) -> error_t {
        CHECK(fake_gpio_levels[PIN_ENABLE]);
        const auto* tx = static_cast<const uint8_t*>(tx_data);
        auto* rx = static_cast<uint8_t*>(rx_data);
        if (chip.refuse_transfers) return ERROR_TIMEOUT;
        if (chip.refuse_field && tx[0] == REGISTER_OPERATION_CONTROL && (tx[1] & OPERATION_TX) != 0) return ERROR_TIMEOUT;
        access_bus(tx, rx, length);
        return ERROR_NONE;
    },
    .acquire_bus = [](Device*, SpiDevice*) -> error_t { return ERROR_NONE; },
    .release_bus = [](Device*, SpiDevice*) -> error_t { return ERROR_NONE; },
};

Driver spi_driver = {
    .name = "fake_spi",
    .compatible = (const char*[]) {"test,spi", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &spi_api,
    .device_type = &SPI_CONTROLLER_TYPE,
    .internal = nullptr
};

error_t i2c_write_read(Device*, uint8_t address, const uint8_t* tx, size_t tx_length, uint8_t* rx, size_t rx_length, TickType_t) {
    if (!chip.connected || address != 0x50) return ERROR_TIMEOUT;
    Bytes sent(tx, tx + tx_length);
    sent.resize(tx_length + rx_length);
    Bytes received(sent.size());
    access_bus(sent.data(), received.data(), sent.size());
    std::copy(received.begin() + static_cast<long>(tx_length), received.end(), rx);
    return ERROR_NONE;
}

const I2cControllerApi i2c_api = {
    .read = nullptr,
    .write = [](Device* device, uint8_t address, const uint8_t* data, uint16_t length, TickType_t timeout) -> error_t {
        return i2c_write_read(device, address, data, length, nullptr, 0, timeout);
    },
    .write_read = i2c_write_read,
    .read_register = nullptr,
    .write_register = nullptr,
    .probe = [](Device*, uint8_t address, TickType_t) -> error_t { return chip.connected && address == 0x50 ? ERROR_NONE : ERROR_NOT_FOUND; },
};

Driver i2c_driver = {
    .name = "fake_i2c",
    .compatible = (const char*[]) {"test,i2c", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &i2c_api,
    .device_type = &I2C_CONTROLLER_TYPE,
    .internal = nullptr
};

Driver grove_driver = {
    .name = "fake_grove",
    .compatible = (const char*[]) {"test,grove", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = nullptr,
    .device_type = &GROVE_TYPE,
    .internal = nullptr
};

/** Starts the driver on a fake bus */
struct Fixture {
    Device gpio {.name = "st25r3916_gpio", .config = nullptr, .parent = nullptr};
    Device spi {.name = "st25r3916_spi", .config = nullptr, .parent = nullptr};
    St25r3916Config config {.reg = 3, .spi_frequency_khz = 5000, .pin_irq = {&gpio, PIN_IRQ, GPIO_FLAG_NONE}, .pin_enable = {&gpio, PIN_ENABLE, GPIO_FLAG_NONE}};
    Device nfc {.address = 3, .name = "st25r3916_nfc", .config = &config, .parent = &spi};
    error_t start_error = ERROR_NONE;

    explicit Fixture(uint8_t identity = 0x2A) {
        chip = {};
        chip.identity = identity;
        fake_gpio_levels[PIN_IRQ] = false;
        REQUIRE_EQ(driver_construct_add(&fake_gpio_driver), ERROR_NONE);
        REQUIRE_EQ(driver_construct_add(&spi_driver), ERROR_NONE);
        REQUIRE_EQ(module_construct_add_start(&st25r3916_module), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&gpio, "test,gpio"), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&spi, "test,spi"), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&nfc, "st,st25r3916"), ERROR_NONE);
        start_error = device_start(&nfc);
    }

    ~Fixture() {
        for (auto* device: {&nfc, &spi, &gpio}) {
            if (device_is_ready(device)) CHECK_EQ(device_stop(device), ERROR_NONE);
            CHECK_EQ(device_remove(device), ERROR_NONE);
            CHECK_EQ(device_destruct(device), ERROR_NONE);
        }
        CHECK_EQ(module_stop(&st25r3916_module), ERROR_NONE);
        CHECK_EQ(module_remove(&st25r3916_module), ERROR_NONE);
        CHECK_EQ(module_destruct(&st25r3916_module), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&spi_driver), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&fake_gpio_driver), ERROR_NONE);
    }
};

constexpr uint32_t ALL = NFC_TECHNOLOGY_ISO14443A | NFC_TECHNOLOGY_FELICA | NFC_TECHNOLOGY_ISO15693;

} // namespace

TEST_CASE("st25r3916 fails to start when another chip answers") {
    Fixture fixture(0x00);
    CHECK_NE(fixture.start_error, ERROR_NONE);
    CHECK_FALSE(fake_gpio_levels[PIN_ENABLE]);
}

TEST_CASE("st25r3916 only turns the field on when asked") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    CHECK_FALSE(chip.field);
    // The fake chip measures 3.3 V
    CHECK((chip.registers[REGISTER_IO_CONFIGURATION_2] & IO2_SUPPLY_3V) != 0);

    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_INVALID_STATE);
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
    CHECK_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NOT_FOUND);
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK_FALSE(chip.field);
    CHECK_EQ(chip.registers[REGISTER_OPERATION_CONTROL], 0);
}

TEST_CASE("st25r3916 can turn the field off and on after errors") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);

    chip.refuse_transfers = true;
    CHECK_NE(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK(chip.field);
    chip.refuse_transfers = false;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK_FALSE(chip.field);

    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    chip.refuse_field = true;
    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_TIMEOUT);
    CHECK_FALSE(chip.field);
    chip.refuse_field = false;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
}

TEST_CASE("st25r3916 selects ISO 14443A tags with every UID length") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    const Bytes uids[] = {
        {0xDE, 0xAD, 0xBE, 0xEF},
        {0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66},
        {0x04, 1, 2, 3, 4, 5, 6, 7, 8, 9},
    };
    for (const auto& uid: uids) {
        chip.type_a = {{uid, 0x08}};
        // Detection also works again for a tag that is already selected
        for (int i = 0; i < 2; i++) {
            NfcTag tag;
            REQUIRE_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);
            CHECK_EQ(tag.technology, NFC_TECHNOLOGY_ISO14443A);
            CHECK_EQ(Bytes(tag.uid, tag.uid + tag.uid_length), uid);
            CHECK_EQ(tag.sak, 0x08);
            CHECK_EQ(tag.atqa[0], 0x44);
            CHECK(chip.type_a[0].selected);
        }
    }
}

TEST_CASE("st25r3916 selects one of several ISO 14443A tags") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    const std::vector<std::vector<FakeTypeA>> groups = {
        // The collisions are in the first bit, in a later byte, in the last bit and at several positions
        {{{0x10, 0, 0, 0}, 0}, {{0x11, 0, 0, 0}, 0}},
        {{{0x10, 0x20, 0x08, 0}, 0}, {{0x10, 0x20, 0x28, 0}, 0}},
        {{{0x10, 0x20, 0x30, 0x80}, 0}, {{0x10, 0x20, 0x30, 0x00}, 0}},
        {{{0x01, 0x20, 0x30, 0x80}, 0}, {{0x03, 0x21, 0x30, 0x00}, 0}, {{0x03, 0x21, 0x32, 0x40}, 0}},
        {{{0x04, 1, 2, 3, 4, 5, 6}, 0}, {{0x04, 1, 2, 3, 4, 5, 7}, 0}},
    };
    for (const auto& group: groups) {
        chip.type_a = group;
        NfcTag tag;
        REQUIRE_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);
        const auto selected = std::count_if(chip.type_a.begin(), chip.type_a.end(), [](const auto& item) { return item.selected; });
        CHECK_EQ(selected, 1);
        for (const auto& item: chip.type_a) {
            if (item.selected) CHECK_EQ(Bytes(tag.uid, tag.uid + tag.uid_length), item.uid);
        }
    }
}

TEST_CASE("st25r3916 exchanges frames with an ISO 14443A tag") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    const uint8_t request[] = {0x30, 0x04};
    uint8_t response[16];
    size_t length = 0;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_INVALID_STATE);

    chip.type_a = {{{0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 0x00}};
    NfcTag tag;
    REQUIRE_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_TIMEOUT);

    chip.data_response = Bytes(16, 0x5A);
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_NONE);
    CHECK_EQ(chip.last_frame, Bytes {0x30, 0x04});
    CHECK_EQ(length, 16);
    CHECK_EQ(response[15], 0x5A);
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, 8, &length, 10), ERROR_BUFFER_OVERFLOW);
    chip.damage_checksum = true;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_IO);
    chip.damage_checksum = false;

    // Longer than one byte of the FIFO status can hold
    uint8_t long_response[300];
    chip.data_response = Bytes(300, 0x77);
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), long_response, sizeof(long_response), &length, 10), ERROR_NONE);
    CHECK_EQ(length, 300);

    const uint8_t page[4] = {1, 2, 3, 4};
    CHECK_EQ(nfc_type2_write_page(&fixture.nfc, 5, page), ERROR_NONE);
    CHECK_EQ(chip.last_frame, Bytes {0xA2, 0x05, 1, 2, 3, 4});
    chip.write_response = 0x00;
    CHECK_EQ(nfc_type2_write_page(&fixture.nfc, 2, page), ERROR_NOT_ALLOWED);
}

TEST_CASE("st25r3916 detects FeliCa tags") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    chip.felica_response = {18, 0x01, 1, 2, 3, 4, 5, 6, 7, 8, 9, 9, 9, 9, 9, 9, 9, 9};
    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NOT_FOUND);
    REQUIRE_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);
    CHECK_EQ(tag.technology, NFC_TECHNOLOGY_FELICA);
    CHECK_EQ(Bytes(tag.uid, tag.uid + tag.uid_length), Bytes {1, 2, 3, 4, 5, 6, 7, 8});
}

TEST_CASE("st25r3916 exchanges frames with an ISO 15693 tag") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    chip.iso15693_uid = {0xE0, 0x04, 1, 2, 3, 4, 5, 6};
    NfcTag tag;
    REQUIRE_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);
    CHECK_EQ(tag.technology, NFC_TECHNOLOGY_ISO15693);
    CHECK_EQ(Bytes(tag.uid, tag.uid + tag.uid_length), chip.iso15693_uid);

    chip.data_response = {0x00, 0xE1, 0x40, 0x0E, 0x01};
    const uint8_t request[] = {0x02, 0x20, 0x00};
    uint8_t response[8];
    size_t length = 0;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 20), ERROR_NONE);
    CHECK_EQ(chip.last_frame, Bytes(request, request + sizeof(request)));
    CHECK_EQ(Bytes(response, response + length), chip.data_response);

    const uint8_t page[4] = {};
    CHECK_EQ(nfc_type2_write_page(&fixture.nfc, 5, page), ERROR_INVALID_STATE);
}

TEST_CASE("st25r3916 reads MIFARE Classic tags") {
    Fixture fixture;
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    const uint8_t key_a[NFC_MIFARE_KEY_LENGTH] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t key_b[NFC_MIFARE_KEY_LENGTH] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
    chip.mifare.key_a.assign(key_a, key_a + sizeof(key_a));
    chip.mifare.key_b.assign(key_b, key_b + sizeof(key_b));
    const Bytes uids[] = {{0x9C, 0x59, 0x9B, 0x32}, {0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66}};
    CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 0, NFC_MIFARE_KEY_A, key_a), ERROR_INVALID_STATE);
    for (const auto& uid: uids) {
        chip.type_a = {{uid, 0x08}};
        NfcTag tag;
        REQUIRE_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);

        const auto read_block = [&fixture](uint8_t block) {
            const uint8_t request[] = {0x30, block};
            uint8_t response[16];
            size_t length = 0;
            const error_t error = nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10);
            if (error == ERROR_NONE) CHECK_EQ(Bytes(response, response + length), Bytes(16, block));
            return error;
        };
        // The second and third sector are authenticated while the first one is
        CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 0, NFC_MIFARE_KEY_A, key_a), ERROR_NONE);
        for (uint8_t block = 0; block < 4; block++) CHECK_EQ(read_block(block), ERROR_NONE);
        CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 4, NFC_MIFARE_KEY_B, key_b), ERROR_NONE);
        CHECK_EQ(read_block(5), ERROR_NONE);
        CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 8, NFC_MIFARE_KEY_A, key_a), ERROR_NONE);
        CHECK_EQ(read_block(9), ERROR_NONE);
        CHECK_EQ(read_block(4), ERROR_IO);

        CHECK_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);
        CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 0, NFC_MIFARE_KEY_A, key_b), ERROR_NOT_ALLOWED);
        CHECK_EQ(read_block(0), ERROR_INVALID_STATE);
        CHECK_EQ(nfc_detect(&fixture.nfc, ALL, &tag), ERROR_NONE);
        CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 0, NFC_MIFARE_KEY_B, key_b), ERROR_NONE);
        CHECK_EQ(read_block(1), ERROR_NONE);
    }
}

TEST_CASE("st25r3916 is found when it is connected to a Grove port") {
    chip = {};
    chip.identity = 0x2A;
    chip.registers[REGISTER_IDENTITY] = chip.identity;
    chip.connected = false;
    fake_gpio_levels[PIN_IRQ] = false;
    for (auto* driver: {&grove_driver, &i2c_driver}) REQUIRE_EQ(driver_construct_add(driver), ERROR_NONE);
    REQUIRE_EQ(module_construct_add_start(&st25r3916_module), ERROR_NONE);
    Device grove {.name = "grove0", .config = nullptr, .parent = nullptr};
    Device i2c {.name = "grove0_i2c", .config = nullptr, .parent = &grove};
    REQUIRE_EQ(device_construct_add_start(&grove, "test,grove"), ERROR_NONE);
    REQUIRE_EQ(device_construct_add_start(&i2c, "test,i2c"), ERROR_NONE);

    const auto poll = [] {
        for (int i = 0; i < DEVICE_HOTPLUG_DEBOUNCE_COUNT; i++) device_hotplug_poll_once();
        Device* reader = nullptr;
        if (device_get_first_active_by_type(&NFC_TYPE, &reader) != ERROR_NONE) return false;
        device_put(reader);
        return true;
    };
    CHECK_FALSE(poll());
    chip.connected = true;
    // Another chip can have the same address
    chip.registers[REGISTER_IDENTITY] = 0;
    CHECK_FALSE(poll());
    chip.registers[REGISTER_IDENTITY] = chip.identity;
    CHECK(poll());

    Device* reader = nullptr;
    REQUIRE_EQ(device_get_first_active_by_type(&NFC_TYPE, &reader), ERROR_NONE);
    chip.type_a = {{{0xDE, 0xAD, 0xBE, 0xEF}, 0x08}};
    NfcTag tag;
    CHECK_EQ(nfc_set_field_enabled(reader, true), ERROR_NONE);
    CHECK_EQ(nfc_detect(reader, ALL, &tag), ERROR_NONE);
    CHECK_EQ(tag.uid[3], 0xEF);

    // A chip that was disconnected for a moment lost its settings
    // The polls of the timer would start it again before it is checked
    const UBaseType_t priority = uxTaskPriorityGet(nullptr);
    vTaskPrioritySet(nullptr, configMAX_PRIORITIES - 1);
    run_command(COMMAND_SET_DEFAULT);
    const bool found_after_reset = poll();
    vTaskPrioritySet(nullptr, priority);
    CHECK_FALSE(found_after_reset);
    CHECK(poll());

    chip.connected = false;
    CHECK_FALSE(poll());
    CHECK_EQ(nfc_detect(reader, ALL, &tag), ERROR_INVALID_STATE);
    device_put(reader);

    chip.connected = true;
    CHECK(poll());
    // Changing the mode of the port removes the bus
    CHECK_EQ(device_stop(&i2c), ERROR_NONE);
    CHECK_FALSE(poll());
    for (auto* device: {&i2c, &grove}) {
        if (device_is_ready(device)) CHECK_EQ(device_stop(device), ERROR_NONE);
        CHECK_EQ(device_remove(device), ERROR_NONE);
        CHECK_EQ(device_destruct(device), ERROR_NONE);
    }
    CHECK_EQ(module_stop(&st25r3916_module), ERROR_NONE);
    CHECK_EQ(module_remove(&st25r3916_module), ERROR_NONE);
    CHECK_EQ(module_destruct(&st25r3916_module), ERROR_NONE);
    for (auto* driver: {&i2c_driver, &grove_driver}) CHECK_EQ(driver_remove_destruct(driver), ERROR_NONE);
}
