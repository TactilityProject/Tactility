// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <nfc/tag.h>

#include <tactility/device.h>
#include <tactility/driver.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;

namespace {

/** A tag of which the memory is organised in blocks of 4 bytes */
struct FakeTag {
    NfcTag tag {};
    Bytes memory;
    /** The answer to GET_VERSION, or empty for tags that don't know it */
    Bytes version;
    bool selected = true;
    /** Writes fail after this many */
    int writes_left = 1000;
    size_t last_write = 0;
};

FakeTag fake;

error_t transceive(Device*, const uint8_t* tx, size_t tx_length, uint8_t* rx, size_t rx_capacity, size_t* rx_length, uint32_t) {
    if (!fake.selected) return ERROR_TIMEOUT;
    Bytes response;
    const size_t block_count = fake.memory.size() / 4;
    if (fake.tag.technology == NFC_TECHNOLOGY_ISO14443A) {
        if (tx[0] == 0x60 && !fake.version.empty()) {
            response = fake.version;
        } else if (tx[0] == 0x30) {
            // Reading past the end continues at the start
            for (size_t i = 0; i < 16; i++) response.push_back(fake.memory[(tx[1] * 4 + i) % fake.memory.size()]);
        } else {
            fake.selected = false;
            return ERROR_TIMEOUT;
        }
    } else {
        CHECK_EQ(tx[0], 0x22);
        CHECK(std::equal(tx + 2, tx + 10, std::make_reverse_iterator(fake.tag.uid + 8)));
        if (tx[1] == 0x20) {
            if (tx[10] >= block_count) response = {0x01, 0x10};
            else {
                response = {0x00};
                response.insert(response.end(), &fake.memory[tx[10] * 4], &fake.memory[tx[10] * 4] + 4);
            }
        } else if (tx[1] == 0x21) {
            CHECK_EQ(tx_length, 15);
            memcpy(&fake.memory[tx[10] * 4], tx + 11, 4);
            response = {0x00};
        } else if (tx[1] == 0x2B) {
            response = {0x00, 0x0F, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x00, static_cast<uint8_t>(block_count - 1), 0x03, 0x01};
        }
    }
    if (response.size() > rx_capacity) return ERROR_BUFFER_OVERFLOW;
    std::copy(response.begin(), response.end(), rx);
    *rx_length = response.size();
    return ERROR_NONE;
}

const NfcApi api = {
    .get_technologies = nullptr,
    .set_field_enabled = nullptr,
    .detect = [](Device*, uint32_t, NfcTag* tag) -> error_t {
        fake.selected = true;
        *tag = fake.tag;
        return ERROR_NONE;
    },
    .transceive = transceive,
    .type2_write_page = [](Device*, uint8_t page, const uint8_t data[4]) -> error_t {
        // The capability container and everything before it can't be overwritten
        REQUIRE_GE(page, 4);
        REQUIRE_LT(page * 4U, fake.memory.size());
        if (fake.writes_left-- <= 0) return ERROR_TIMEOUT;
        memcpy(&fake.memory[page * 4], data, 4);
        fake.last_write = page;
        return ERROR_NONE;
    },
    .mifare_authenticate = nullptr,
};

Driver driver = {
    .name = "fake_nfc",
    .compatible = (const char*[]) {"test,nfc", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &api,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};

struct Fixture {
    Device device {.name = "fake_nfc", .config = nullptr, .parent = nullptr};

    Fixture() {
        REQUIRE_EQ(driver_construct_add(&driver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&device, "test,nfc"), ERROR_NONE);
    }

    ~Fixture() {
        CHECK_EQ(device_stop(&device), ERROR_NONE);
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&driver), ERROR_NONE);
    }
};

/** A new tag with the capability container of the size in units of 8 bytes and the pages of its configuration */
void insert_type2(uint8_t size, const Bytes& data = {0x03, 0x00, 0xFE}) {
    fake = {};
    fake.tag = {.technology = NFC_TECHNOLOGY_ISO14443A, .uid = {4, 1, 2, 3, 4, 5, 6}, .uid_length = 7, .atqa = {0x44, 0}, .sak = 0};
    fake.memory.assign(16 + size * 8 + 20, 0);
    const uint8_t capability[] = {0xE1, 0x10, size, 0x00};
    memcpy(&fake.memory[12], capability, 4);
    memcpy(&fake.memory[16], data.data(), data.size());
}

void insert_type5(size_t block_count) {
    fake = {};
    fake.tag = {.technology = NFC_TECHNOLOGY_ISO15693, .uid = {0xE0, 4, 1, 2, 3, 4, 5, 6}, .uid_length = 8, .atqa = {}, .sak = 0};
    fake.memory.assign(block_count * 4, 0);
}

Bytes make_message(size_t length) {
    Bytes message(length);
    for (size_t i = 0; i < length; i++) message[i] = static_cast<uint8_t>(i * 7 + 1);
    return message;
}

void check_round_trip(Device* device, size_t length) {
    CAPTURE(length);
    const Bytes message = make_message(length);
    REQUIRE_EQ(nfc_tag_write_ndef(device, &fake.tag, message.data(), length), ERROR_NONE);
    uint8_t result[NFC_TAG_NDEF_MAX_LENGTH];
    size_t result_length = 0;
    REQUIRE_EQ(nfc_tag_read_ndef(device, &fake.tag, result, sizeof(result), &result_length), ERROR_NONE);
    CHECK_EQ(Bytes(result, result + result_length), message);
}

} // namespace

TEST_CASE("nfc_tag_get_info identifies tags") {
    Fixture fixture;
    NfcTagInfo info;

    // NTAG213
    insert_type2(0x12);
    fake.version = {0x00, 0x04, 0x04, 0x02, 0x01, 0x00, 0x0F, 0x03};
    REQUIRE_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
    CHECK_EQ(std::string(info.name), "NTAG213");
    CHECK(info.supports_ndef);
    CHECK(info.writable);
    CHECK_EQ(info.capacity, 142);

    // The tag has to be selected again after an unknown command
    fake.version.clear();
    REQUIRE_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
    CHECK_EQ(std::string(info.name), "NFC Forum Type 2");
    CHECK_EQ(info.capacity, 142);

    // Read-only
    fake.memory[15] = 0x0F;
    REQUIRE_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
    CHECK_FALSE(info.writable);

    insert_type5(28);
    REQUIRE_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
    CHECK(info.supports_ndef);
    CHECK(info.writable);

    fake.tag = {.technology = NFC_TECHNOLOGY_ISO14443A, .uid = {1, 2, 3, 4}, .uid_length = 4, .atqa = {4, 0}, .sak = 0x08};
    REQUIRE_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
    CHECK_EQ(std::string(info.name), "MIFARE Classic 1K");
    CHECK_FALSE(info.supports_ndef);
}

TEST_CASE("messages of every length are written to and read from a Type 2 tag") {
    Fixture fixture;
    insert_type2(0x6D);
    for (const size_t length: {1, 2, 3, 4, 5, 253, 254, 255, 256, 700, 868}) {
        check_round_trip(&fixture.device, length);
    }
    const Bytes message = make_message(869);
    CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, message.data(), message.size()), ERROR_BUFFER_OVERFLOW);
}

TEST_CASE("the TLV blocks before the message stay on the tag") {
    Fixture fixture;
    // The lock control TLV of a new NTAG213
    insert_type2(0x12, {0x01, 0x03, 0xA0, 0x0C, 0x34, 0x03, 0x00, 0xFE});
    for (const size_t length: {1, 5, 137}) {
        check_round_trip(&fixture.device, length);
        const uint8_t expected[] = {0x01, 0x03, 0xA0, 0x0C, 0x34, 0x03};
        CHECK_EQ(memcmp(&fake.memory[16], expected, sizeof(expected)), 0);
    }
    // The pages after the data area aren't touched
    CHECK(std::all_of(fake.memory.begin() + 16 + 144, fake.memory.end(), [](uint8_t value) { return value == 0; }));
}

TEST_CASE("tags with reserved bytes within the data aren't supported") {
    Fixture fixture;
    const uint8_t message[4] = {};
    uint8_t result[16];
    size_t length = 0;
    // Memory control and lock control of the bytes from 80 on
    for (const Bytes& data: {Bytes {0x02, 0x03, 0xA0, 0x04, 0x03, 0x03, 0x00, 0xFE}, Bytes {0x01, 0x03, 0xA0, 0x0C, 0x33, 0x03, 0x00, 0xFE}}) {
        insert_type2(0x12, data);
        const Bytes memory = fake.memory;
        CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, result, sizeof(result), &length), ERROR_NOT_SUPPORTED);
        CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, message, sizeof(message)), ERROR_NOT_SUPPORTED);
        CHECK_EQ(fake.memory, memory);
        NfcTagInfo info;
        CHECK_EQ(nfc_tag_get_info(&fixture.device, &fake.tag, &info), ERROR_NONE);
        CHECK_FALSE(info.supports_ndef);
    }
}

TEST_CASE("an empty message is only written when it fits") {
    Fixture fixture;
    for (const uint8_t padding: {140, 141, 142}) {
        CAPTURE(padding);
        insert_type2(0x12, {0xFD, padding});
        const Bytes memory = fake.memory;
        const bool fits = padding == 140;
        CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, nullptr, 0), fits ? ERROR_NONE : ERROR_BUFFER_OVERFLOW);
        CHECK_EQ(fake.memory != memory, fits);
    }
}

TEST_CASE("an interrupted write leaves an empty message") {
    Fixture fixture;
    for (const Bytes& data: {Bytes {0x03, 0x00, 0xFE}, Bytes {0x01, 0x03, 0xE8, 0x0E, 0x66, 0x03, 0x00, 0xFE}, Bytes {0x00, 0x00, 0x00, 0x03, 0x00, 0xFE}}) {
        for (const size_t length: {size_t(20), size_t(300)}) {
            insert_type2(0x6D, data);
            check_round_trip(&fixture.device, 40);
            const Bytes message = make_message(length);
            uint8_t result[NFC_TAG_NDEF_MAX_LENGTH];
            size_t result_length = 0;
            for (int writes = 1;; writes++) {
                fake.writes_left = writes;
                if (nfc_tag_write_ndef(&fixture.device, &fake.tag, message.data(), length) == ERROR_NONE) break;
                fake.writes_left = 1000;
                CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, result, sizeof(result), &result_length), ERROR_NOT_FOUND);
            }
        }
    }
}

TEST_CASE("nfc_tag_read_ndef reports tags without a message") {
    Fixture fixture;
    uint8_t message[16];
    size_t length = 0;
    insert_type2(0x12);
    CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, message, sizeof(message), &length), ERROR_NOT_FOUND);
    // Not formatted
    fake.memory[12] = 0;
    CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, message, sizeof(message), &length), ERROR_NOT_SUPPORTED);
    CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, message, 4), ERROR_NOT_SUPPORTED);
    // A length beyond the memory
    insert_type2(0x12, {0x03, 0xF0});
    CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, message, sizeof(message), &length), ERROR_INVALID_ARGUMENT);
    // Longer than the buffer
    insert_type2(0x12, {0x03, 0x20});
    CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, message, sizeof(message), &length), ERROR_BUFFER_OVERFLOW);
    // Read-only
    insert_type2(0x12);
    fake.memory[15] = 0x0F;
    CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, message, 4), ERROR_NOT_ALLOWED);
}

TEST_CASE("a blank ISO 15693 tag is formatted when a message is written") {
    Fixture fixture;
    insert_type5(28);
    uint8_t message[16];
    size_t length = 0;
    CHECK_EQ(nfc_tag_read_ndef(&fixture.device, &fake.tag, message, sizeof(message), &length), ERROR_NOT_FOUND);
    check_round_trip(&fixture.device, 50);
    const uint8_t capability[] = {0xE1, 0x40, 13, 0x00};
    CHECK_EQ(memcmp(fake.memory.data(), capability, 4), 0);
    check_round_trip(&fixture.device, 102);
    const Bytes too_long = make_message(103);
    CHECK_EQ(nfc_tag_write_ndef(&fixture.device, &fake.tag, too_long.data(), too_long.size()), ERROR_BUFFER_OVERFLOW);
}
