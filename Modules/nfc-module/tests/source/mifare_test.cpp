// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <nfc/mifare.h>

#include <tactility/device.h>
#include <tactility/driver.h>

#include <cstring>
#include <vector>

using Key = std::vector<uint8_t>;

namespace {

const Key FACTORY_KEY(6, 0xFF);
const Key DIRECTORY_KEY = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
const Key SECRET_KEY = {1, 2, 3, 4, 5, 6};

/** A tag with the same keys for every sector, of which every block holds its own number */
struct FakeClassic {
    NfcTag tag {};
    Key key_a = FACTORY_KEY;
    Key key_b = FACTORY_KEY;
    /** The blocks within a sector that only the B key can read */
    uint16_t only_b = 0;
    /** The blocks within a sector that no key can read */
    uint16_t protected_blocks = 0;
    bool present = true;
    bool selected = true;
    int first_block = -1;
    bool with_b = false;
};

FakeClassic fake;

int first_block_of(int block) { return block < 128 ? block / 4 * 4 : block / 16 * 16; }

const NfcApi api = {
    .get_technologies = nullptr,
    .set_field_enabled = nullptr,
    .detect = [](Device*, uint32_t, NfcTag* tag) -> error_t {
        if (!fake.present) return ERROR_NOT_FOUND;
        fake.selected = true;
        fake.first_block = -1;
        *tag = fake.tag;
        return ERROR_NONE;
    },
    .transceive = [](Device*, const uint8_t* tx, size_t tx_length, uint8_t* rx, size_t rx_capacity, size_t* rx_length, uint32_t) -> error_t {
        CHECK_EQ(tx_length, 2);
        CHECK_EQ(tx[0], 0x30);
        CHECK_EQ(rx_capacity, 16);
        const int block = tx[1] - fake.first_block;
        const bool allowed = ((fake.protected_blocks >> block) & 1) == 0 && (fake.with_b || ((fake.only_b >> block) & 1) == 0);
        if (!fake.selected || first_block_of(tx[1]) != fake.first_block || !allowed) {
            fake.selected = false;
            return ERROR_IO;
        }
        memset(rx, tx[1], 16);
        *rx_length = 16;
        return ERROR_NONE;
    },
    .type2_write_page = nullptr,
    .mifare_authenticate = [](Device*, uint8_t block, NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]) -> error_t {
        if (!fake.selected) return ERROR_INVALID_STATE;
        fake.with_b = key_type == NFC_MIFARE_KEY_B;
        const Key& expected = fake.with_b ? fake.key_b : fake.key_a;
        fake.selected = memcmp(key, expected.data(), expected.size()) == 0;
        fake.first_block = fake.selected ? first_block_of(block) : -1;
        return fake.selected ? ERROR_NONE : ERROR_NOT_ALLOWED;
    },
};

Driver driver = {
    .name = "fake_classic",
    .compatible = (const char*[]) {"test,classic", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &api,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};

struct Fixture {
    Device device {.name = "nfc_mifare_test", .config = nullptr, .parent = nullptr};
    NfcMifareSector sector {};

    explicit Fixture(uint8_t sak = 0x08) {
        fake = {};
        fake.tag.technology = NFC_TECHNOLOGY_ISO14443A;
        fake.tag.uid_length = 4;
        fake.tag.sak = sak;
        REQUIRE_EQ(driver_construct_add(&driver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&device, "test,classic"), ERROR_NONE);
    }

    ~Fixture() {
        CHECK_EQ(device_stop(&device), ERROR_NONE);
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&driver), ERROR_NONE);
    }

    error_t read(uint8_t index) { return nfc_mifare_read_sector(&device, &fake.tag, index, &sector); }
};

} // namespace

TEST_CASE("MIFARE Classic sectors have the layout of the tag") {
    Fixture fixture(0x18);
    CHECK_EQ(nfc_mifare_get_sector_count(&fake.tag), 40);
    const struct {
        uint8_t sector;
        uint8_t first_block;
        uint8_t block_count;
    } expected[] = {{0, 0, 4}, {31, 124, 4}, {32, 128, 16}, {39, 240, 16}};
    for (const auto& item: expected) {
        REQUIRE_EQ(fixture.read(item.sector), ERROR_NONE);
        CHECK_EQ(fixture.sector.first_block, item.first_block);
        CHECK_EQ(fixture.sector.block_count, item.block_count);
        CHECK_EQ(fixture.sector.blocks_read, (1 << item.block_count) - 1);
        CHECK_EQ(fixture.sector.data[item.block_count - 1][15], item.first_block + item.block_count - 1);
    }
    CHECK_EQ(fixture.read(40), ERROR_INVALID_ARGUMENT);

    fake.tag.sak = 0x08;
    CHECK_EQ(nfc_mifare_get_sector_count(&fake.tag), 16);
    fake.tag.sak = 0x00;
    CHECK_EQ(nfc_mifare_get_sector_count(&fake.tag), 0);
    CHECK_EQ(fixture.read(0), ERROR_NOT_SUPPORTED);
}

TEST_CASE("MIFARE Classic sectors are opened with the known keys") {
    Fixture fixture;
    fake.key_a = DIRECTORY_KEY;
    fake.key_b = SECRET_KEY;
    REQUIRE_EQ(fixture.read(0), ERROR_NONE);
    CHECK_EQ(fixture.sector.key_type, NFC_MIFARE_KEY_A);
    CHECK_EQ(memcmp(fixture.sector.key, DIRECTORY_KEY.data(), 6), 0);

    fake.key_a = SECRET_KEY;
    fake.key_b = FACTORY_KEY;
    REQUIRE_EQ(fixture.read(1), ERROR_NONE);
    CHECK_EQ(fixture.sector.key_type, NFC_MIFARE_KEY_B);

    fake.key_b = SECRET_KEY;
    CHECK_EQ(fixture.read(2), ERROR_NOT_ALLOWED);
    CHECK_EQ(fixture.sector.blocks_read, 0);
    CHECK_EQ(fixture.sector.block_count, 4);
}

TEST_CASE("MIFARE Classic blocks that the access rights protect are left out") {
    Fixture fixture;
    fake.only_b = 0b0001;
    fake.protected_blocks = 0b0100;
    REQUIRE_EQ(fixture.read(1), ERROR_NONE);
    CHECK_EQ(fixture.sector.blocks_read, 0b1011);
    CHECK_EQ(fixture.sector.key_type, NFC_MIFARE_KEY_A);
    CHECK_EQ(fixture.sector.data[0][0], 4);
    CHECK_EQ(fixture.sector.data[2][0], 0);
    CHECK_EQ(fixture.sector.data[3][0], 7);
}

TEST_CASE("Reading a MIFARE Classic sector stops when the tag is gone") {
    Fixture fixture;
    fake.present = false;
    fake.selected = false;
    CHECK_EQ(fixture.read(0), ERROR_TIMEOUT);
}
