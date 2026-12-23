// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "fake_gpio.h"

#include <drivers/pn532.h>
#include <drivers/pn532_frame.h>
#include <pn532_module.h>

#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/nfc.h>
#include <tactility/module.h>

#include <cstring>
#include <deque>
#include <vector>

using Bytes = std::vector<uint8_t>;

namespace {

constexpr gpio_pin_t PIN_IRQ = 0;
constexpr gpio_pin_t PIN_RESET = 1;

/** Answers the commands like a PN532 with a tag in its field */
struct FakePn532 {
    std::deque<Bytes> frames;
    std::vector<Bytes> commands;
    Bytes iso14443a_target;
    Bytes felica_target;
    /** The answer to InDataExchange and InCommunicateThru, with its status byte */
    Bytes exchange_response = {0x00};
    bool field = false;
    int field_changes = 0;
    bool present = true;
    /** The number of writes before each command that aren't acknowledged */
    int busy_writes = 0;
    int refused_writes = 0;
    /** The number of commands that get no answer */
    int lost_commands = 0;
    /** Whether commands that turn the field on fail */
    bool refuse_field = false;
};

FakePn532 chip;

void update_irq() {
    fake_gpio_levels[PIN_IRQ] = chip.frames.empty();
}

void respond(uint8_t command, const Bytes& data) {
    Bytes frame = {0x00, 0x00, 0xFF, static_cast<uint8_t>(data.size() + 2), 0, 0xD5, static_cast<uint8_t>(command + 1)};
    frame[4] = static_cast<uint8_t>(-frame[3]);
    frame.insert(frame.end(), data.begin(), data.end());
    uint8_t sum = 0;
    for (size_t i = 5; i < frame.size(); i++) sum += frame[i];
    frame.push_back(static_cast<uint8_t>(-sum));
    frame.push_back(0x00);
    chip.frames.push_back(frame);
}

void handle(const Bytes& command) {
    chip.commands.push_back(command);
    switch (command[0]) {
        case 0x02:
            respond(0x02, {0x32, 0x01, 0x06, 0x07});
            break;
        case 0x32:
            if (command[1] == 0x01) {
                chip.field = command[2] != 0;
                chip.field_changes++;
            }
            respond(0x32, {});
            break;
        case 0x4A: {
            const Bytes& target = command[2] == 0 ? chip.iso14443a_target : chip.felica_target;
            respond(0x4A, target.empty() ? Bytes {0x00} : target);
            break;
        }
        case 0x40:
        case 0x42:
            respond(command[0], chip.exchange_response);
            break;
        default:
            respond(command[0], {});
            break;
    }
}

const I2cControllerApi i2c_api = {
    .read = [](Device*, uint8_t address, uint8_t* data, size_t length, TickType_t) -> error_t {
        CHECK_EQ(address, 0x24);
        memset(data, 0, length);
        if (chip.frames.empty()) return ERROR_NONE;
        const Bytes frame = chip.frames.front();
        chip.frames.pop_front();
        update_irq();
        data[0] = 0x01;
        memcpy(data + 1, frame.data(), std::min(length - 1, frame.size()));
        return ERROR_NONE;
    },
    .write = [](Device*, uint8_t, const uint8_t* data, uint16_t length, TickType_t) -> error_t {
        if (!chip.present) return ERROR_TIMEOUT;
        if (chip.refused_writes < chip.busy_writes) {
            chip.refused_writes++;
            return ERROR_UNDEFINED;
        }
        chip.refused_writes = 0;
        if (chip.lost_commands > 0) {
            chip.lost_commands--;
            return ERROR_NONE;
        }
        if (length == PN532_ACK_LENGTH) {
            chip.frames.clear();
            update_irq();
            return ERROR_NONE;
        }
        CHECK(fake_gpio_levels[PIN_RESET]);
        if (chip.refuse_field && data[6] == 0x32 && data[7] == 0x01 && data[8] == 1) return ERROR_TIMEOUT;
        CHECK_EQ(data[3], length - 7);
        CHECK_EQ(data[5], 0xD4);
        chip.frames.push_back(Bytes(PN532_ACK, PN532_ACK + PN532_ACK_LENGTH));
        handle(Bytes(data + 6, data + length - 2));
        update_irq();
        return ERROR_NONE;
    },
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

/** Starts the driver on a fake bus */
struct Fixture {
    Device gpio {.name = "pn532_gpio", .config = nullptr, .parent = nullptr};
    Device i2c {.name = "pn532_i2c", .config = nullptr, .parent = nullptr};
    Pn532Config config {.address = 0x24, .pin_irq = {&gpio, PIN_IRQ, GPIO_FLAG_NONE}, .pin_reset = {&gpio, PIN_RESET, GPIO_FLAG_NONE}};
    Device nfc {.name = "pn532_nfc", .config = &config, .parent = &i2c};
    error_t start_error = ERROR_NONE;

    explicit Fixture(bool present = true, bool has_reset_pin = true) {
        chip = {};
        fake_gpio_levels[PIN_RESET] = !has_reset_pin;
        if (!has_reset_pin) config.pin_reset = {};
        chip.present = present;
        update_irq();
        REQUIRE_EQ(driver_construct_add(&fake_gpio_driver), ERROR_NONE);
        REQUIRE_EQ(driver_construct_add(&i2c_driver), ERROR_NONE);
        REQUIRE_EQ(module_construct_add_start(&pn532_module), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&gpio, "test,gpio"), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&i2c, "test,i2c"), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&nfc, "nxp,pn532"), ERROR_NONE);
        start_error = device_start(&nfc);
    }

    ~Fixture() {
        for (auto* device: {&nfc, &i2c, &gpio}) {
            if (device_is_ready(device)) CHECK_EQ(device_stop(device), ERROR_NONE);
            CHECK_EQ(device_remove(device), ERROR_NONE);
            CHECK_EQ(device_destruct(device), ERROR_NONE);
        }
        CHECK_EQ(module_stop(&pn532_module), ERROR_NONE);
        CHECK_EQ(module_remove(&pn532_module), ERROR_NONE);
        CHECK_EQ(module_destruct(&pn532_module), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&i2c_driver), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&fake_gpio_driver), ERROR_NONE);
    }
};

const Bytes NTAG_TARGET = {1, 1, 0x00, 0x44, 0x00, 7, 0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
const Bytes CLASSIC_TARGET = {1, 1, 0x00, 0x04, 0x08, 4, 0xDE, 0xAD, 0xBE, 0xEF};

} // namespace

TEST_CASE("pn532_frame_encode makes the frame of the user manual") {
    const uint8_t command[] = {0x02};
    uint8_t frame[sizeof(command) + PN532_FRAME_OVERHEAD];
    CHECK_EQ(pn532_frame_encode(command, sizeof(command), frame), sizeof(frame));
    const uint8_t expected[] = {0x00, 0x00, 0xFF, 0x02, 0xFE, 0xD4, 0x02, 0x2A, 0x00};
    CHECK_EQ(memcmp(frame, expected, sizeof(expected)), 0);
}

TEST_CASE("pn532_frame_decode checks the frame") {
    const uint8_t frame[] = {0x00, 0x00, 0xFF, 0x06, 0xFA, 0xD5, 0x03, 0x32, 0x01, 0x06, 0x07, 0xE8, 0x00};
    const uint8_t* data = nullptr;
    size_t length = 0;
    CHECK_EQ(pn532_frame_decode(frame, sizeof(frame), 0x02, &data, &length), ERROR_NONE);
    CHECK_EQ(length, 4);
    CHECK_EQ(data[0], 0x32);

    CHECK_EQ(pn532_frame_decode(frame, sizeof(frame), 0x04, &data, &length), ERROR_IO);
    CHECK_EQ(pn532_frame_decode(frame, 10, 0x02, &data, &length), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(pn532_frame_decode(frame, sizeof(frame) - 1, 0x02, &data, &length), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(pn532_frame_decode(frame, 3, 0x02, &data, &length), ERROR_IO);
    for (size_t i = 2; i < sizeof(frame) - 1; i++) {
        uint8_t damaged[sizeof(frame)];
        memcpy(damaged, frame, sizeof(frame));
        damaged[i] ^= 0x10;
        CHECK_NE(pn532_frame_decode(damaged, sizeof(damaged), 0x02, &data, &length), ERROR_NONE);
    }
}

TEST_CASE("pn532 fails to start without a chip") {
    Fixture fixture(false);
    CHECK_NE(fixture.start_error, ERROR_NONE);
    CHECK_FALSE(fake_gpio_levels[PIN_RESET]);
}

TEST_CASE("pn532 is powered down while the field is off") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    CHECK_FALSE(fake_gpio_levels[PIN_RESET]);

    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_INVALID_STATE);
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK_FALSE(fake_gpio_levels[PIN_RESET]);
}

TEST_CASE("pn532 can turn the field off and on after errors") {
    Fixture fixture(true, false);
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);

    chip.present = false;
    CHECK_NE(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK(chip.field);
    chip.present = true;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, false), ERROR_NONE);
    CHECK_FALSE(chip.field);

    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    chip.refuse_field = true;
    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_TIMEOUT);
    CHECK_FALSE(chip.field);
    chip.refuse_field = false;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
}

TEST_CASE("pn532 retries while the chip doesn't acknowledge its address") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    chip.busy_writes = 5;
    chip.iso14443a_target = NTAG_TARGET;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);
}

TEST_CASE("pn532 starts again when the chip loses commands") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    chip.lost_commands = 2;
    CHECK_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    CHECK(chip.field);
}

TEST_CASE("pn532 detects tags") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    constexpr uint32_t all = NFC_TECHNOLOGY_ISO14443A | NFC_TECHNOLOGY_FELICA | NFC_TECHNOLOGY_ISO15693;

    NfcTag tag;
    CHECK_EQ(nfc_detect(&fixture.nfc, all, &tag), ERROR_NOT_FOUND);

    chip.iso14443a_target = NTAG_TARGET;
    REQUIRE_EQ(nfc_detect(&fixture.nfc, all, &tag), ERROR_NONE);
    CHECK_EQ(tag.technology, NFC_TECHNOLOGY_ISO14443A);
    CHECK_EQ(tag.uid_length, 7);
    CHECK_EQ(tag.uid[6], 0x66);
    CHECK_EQ(tag.atqa[0], 0x44);
    CHECK_EQ(tag.atqa[1], 0x00);
    CHECK_EQ(tag.sak, 0x00);

    // A UID length beyond the response
    chip.iso14443a_target[5] = 9;
    CHECK_EQ(nfc_detect(&fixture.nfc, all, &tag), ERROR_IO);

    chip.iso14443a_target.clear();
    chip.felica_target = {1, 1, 18, 0x01, 1, 2, 3, 4, 5, 6, 7, 8, 9, 9, 9, 9, 9, 9, 9, 9};
    CHECK_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NOT_FOUND);
    REQUIRE_EQ(nfc_detect(&fixture.nfc, all, &tag), ERROR_NONE);
    CHECK_EQ(tag.technology, NFC_TECHNOLOGY_FELICA);
    CHECK_EQ(tag.uid_length, 8);
    CHECK_EQ(tag.uid[0], 1);
    CHECK_EQ(tag.uid[7], 8);
}

TEST_CASE("pn532 exchanges frames with the selected tag") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);

    const uint8_t request[] = {0x30, 0x04};
    uint8_t response[16];
    size_t length = 0;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_INVALID_STATE);

    chip.iso14443a_target = NTAG_TARGET;
    NfcTag tag;
    REQUIRE_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);

    chip.exchange_response = Bytes(17, 0xAB);
    chip.exchange_response[0] = 0x00;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_NONE);
    CHECK_EQ(length, 16);
    CHECK_EQ(response[15], 0xAB);
    CHECK_EQ(chip.commands.back(), Bytes {0x42, 0x30, 0x04});
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, 8, &length, 10), ERROR_BUFFER_OVERFLOW);

    chip.exchange_response = {0x01};
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_TIMEOUT);

    const uint8_t page[4] = {1, 2, 3, 4};
    chip.exchange_response = {0x00};
    CHECK_EQ(nfc_type2_write_page(&fixture.nfc, 5, page), ERROR_NONE);
    CHECK_EQ(chip.commands.back(), Bytes {0x40, 0x01, 0xA2, 0x05, 1, 2, 3, 4});
    chip.exchange_response = {0x02};
    CHECK_EQ(nfc_type2_write_page(&fixture.nfc, 5, page), ERROR_NOT_ALLOWED);
}

TEST_CASE("pn532 encrypts the frames of an authenticated MIFARE Classic tag") {
    Fixture fixture;
    REQUIRE_EQ(fixture.start_error, ERROR_NONE);
    REQUIRE_EQ(nfc_set_field_enabled(&fixture.nfc, true), ERROR_NONE);
    chip.iso14443a_target = CLASSIC_TARGET;
    NfcTag tag;
    REQUIRE_EQ(nfc_detect(&fixture.nfc, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);

    const uint8_t key[NFC_MIFARE_KEY_LENGTH] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 4, NFC_MIFARE_KEY_B, key), ERROR_NONE);
    CHECK_EQ(chip.commands.back(), Bytes {0x40, 0x01, 0x61, 0x04, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xDE, 0xAD, 0xBE, 0xEF});

    const uint8_t request[] = {0x30, 0x04};
    uint8_t response[16];
    size_t length = 0;
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_NONE);
    CHECK_EQ(chip.commands.back(), Bytes {0x40, 0x01, 0x30, 0x04});

    // The tag stops responding after a wrong key
    chip.exchange_response = {0x14};
    CHECK_EQ(nfc_mifare_authenticate(&fixture.nfc, 8, NFC_MIFARE_KEY_A, key), ERROR_NOT_ALLOWED);
    CHECK_EQ(nfc_transceive(&fixture.nfc, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_INVALID_STATE);
}
