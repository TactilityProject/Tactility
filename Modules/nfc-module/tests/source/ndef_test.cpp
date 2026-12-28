// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <nfc/ndef.h>

#include <cstring>
#include <string>

namespace {

NdefRecord read_first(const uint8_t* message, size_t length) {
    size_t offset = 0;
    NdefRecord record {};
    REQUIRE_EQ(ndef_read_record(message, length, &offset, &record), ERROR_NONE);
    CHECK_EQ(offset, length);
    return record;
}

} // namespace

TEST_CASE("ndef_create_uri shortens the URI and ndef_get_uri restores it") {
    uint8_t message[64];
    size_t length = 0;
    REQUIRE_EQ(ndef_create_uri("https://www.example.com", message, sizeof(message), &length), ERROR_NONE);
    const uint8_t expected[] = {0xD1, 0x01, 0x0C, 'U', 0x02, 'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm'};
    REQUIRE_EQ(length, sizeof(expected));
    CHECK_EQ(memcmp(message, expected, length), 0);

    for (const char* uri: {"https://www.example.com", "http://a.b", "urn:epc:id:1", "geo:1,2", "tel:112", ""}) {
        REQUIRE_EQ(ndef_create_uri(uri, message, sizeof(message), &length), ERROR_NONE);
        const auto record = read_first(message, length);
        CHECK_EQ(record.kind, NDEF_RECORD_URI);
        char text[64];
        CHECK_EQ(ndef_get_uri(&record, text, sizeof(text)), ERROR_NONE);
        CHECK_EQ(std::string(text), uri);
        CHECK_EQ(ndef_get_uri(&record, text, 4), ERROR_NONE);
        CHECK_EQ(std::string(text), std::string(uri).substr(0, 3));
        CHECK_EQ(ndef_get_text(&record, text, sizeof(text)), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("text records keep UTF-8 and use the long format when needed") {
    uint8_t message[400];
    size_t length = 0;
    for (const std::string& text: {std::string("Hall\xC3\xB6"), std::string(300, 'x'), std::string()}) {
        REQUIRE_EQ(ndef_create_text(text.c_str(), message, sizeof(message), &length), ERROR_NONE);
        const auto record = read_first(message, length);
        CHECK_EQ(record.kind, NDEF_RECORD_TEXT);
        char result[320];
        CHECK_EQ(ndef_get_text(&record, result, sizeof(result)), ERROR_NONE);
        CHECK_EQ(std::string(result), text);
    }
    CHECK_EQ(ndef_create_text(std::string(400, 'x').c_str(), message, sizeof(message), &length), ERROR_BUFFER_OVERFLOW);

    // A character that doesn't fit is left out as a whole
    REQUIRE_EQ(ndef_create_text("Hall\xC3\xB6", message, sizeof(message), &length), ERROR_NONE);
    const auto record = read_first(message, length);
    char result[6];
    CHECK_EQ(ndef_get_text(&record, result, sizeof(result)), ERROR_NONE);
    CHECK_EQ(std::string(result), "Hall");
}

TEST_CASE("Wi-Fi records hold the name and password") {
    uint8_t message[200];
    size_t length = 0;
    NdefWifi wifi = {.ssid = "12345678901234567890123456789012", .password = "secret123"};
    REQUIRE_EQ(ndef_create_wifi(&wifi, message, sizeof(message), &length), ERROR_NONE);
    auto record = read_first(message, length);
    CHECK_EQ(record.kind, NDEF_RECORD_WIFI);
    NdefWifi result;
    REQUIRE_EQ(ndef_get_wifi(&record, &result), ERROR_NONE);
    CHECK_EQ(std::string(result.ssid), wifi.ssid);
    CHECK_EQ(std::string(result.password), wifi.password);

    wifi = {.ssid = "Open", .password = ""};
    REQUIRE_EQ(ndef_create_wifi(&wifi, message, sizeof(message), &length), ERROR_NONE);
    record = read_first(message, length);
    REQUIRE_EQ(ndef_get_wifi(&record, &result), ERROR_NONE);
    CHECK_EQ(std::string(result.ssid), "Open");
    CHECK_EQ(std::string(result.password), "");

    record.payload_length = 10;
    CHECK_EQ(ndef_get_wifi(&record, &result), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("ndef_read_record reads several records and skips the ID") {
    const uint8_t message[] = {
        0x91, 0x01, 0x03, 'U', 0x04, 'a', 'b', // The first record
        0x5A, 0x03, 0x02, 0x01, 'a', '/', 'b', 'i', 1, 2, // A MIME type record with an ID
        0xFF // Not part of the message
    };
    size_t offset = 0;
    NdefRecord record;
    REQUIRE_EQ(ndef_read_record(message, sizeof(message), &offset, &record), ERROR_NONE);
    CHECK_EQ(record.kind, NDEF_RECORD_URI);
    REQUIRE_EQ(ndef_read_record(message, sizeof(message), &offset, &record), ERROR_NONE);
    CHECK_EQ(record.kind, NDEF_RECORD_OTHER);
    CHECK_EQ(record.type_length, 3);
    CHECK_EQ(record.payload_length, 2);
    CHECK_EQ(record.payload[0], 1);
    CHECK_EQ(ndef_read_record(message, sizeof(message), &offset, &record), ERROR_NOT_FOUND);
}

TEST_CASE("ndef_read_record rejects damaged messages") {
    uint8_t message[64];
    size_t length = 0;
    REQUIRE_EQ(ndef_create_uri("https://a.b", message, sizeof(message), &length), ERROR_NONE);
    NdefRecord record;
    for (size_t shortened = 1; shortened < length; shortened++) {
        size_t offset = 0;
        CHECK_EQ(ndef_read_record(message, shortened, &offset, &record), ERROR_INVALID_ARGUMENT);
    }
    const uint8_t huge[] = {0xC1, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 'T', 0};
    size_t offset = 0;
    CHECK_EQ(ndef_read_record(huge, sizeof(huge), &offset, &record), ERROR_INVALID_ARGUMENT);
    const uint8_t chunk[] = {0xB1, 0x01, 0x01, 'T', 0};
    offset = 0;
    CHECK_EQ(ndef_read_record(chunk, sizeof(chunk), &offset, &record), ERROR_NOT_SUPPORTED);
}

TEST_CASE("ndef_create_empty makes the message of an erased tag") {
    uint8_t message[3];
    size_t length = 0;
    REQUIRE_EQ(ndef_create_empty(message, sizeof(message), &length), ERROR_NONE);
    const uint8_t expected[] = {0xD0, 0x00, 0x00};
    CHECK_EQ(length, 3);
    CHECK_EQ(memcmp(message, expected, 3), 0);
    CHECK_EQ(read_first(message, length).kind, NDEF_RECORD_EMPTY);
    CHECK_EQ(ndef_create_empty(message, 2, &length), ERROR_BUFFER_OVERFLOW);
}
