// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <gps_uart/private/ubx.h>

#include <algorithm>
#include <cstring>
#include <vector>

using namespace gps_uart;

static std::vector<uint8_t> encode(uint8_t msg_class, uint8_t msg_id, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> frame(payload.size() + UBX_FRAME_OVERHEAD);
    const size_t size = ubx_encode(msg_class, msg_id, payload.data(), payload.size(), frame.data(), frame.size());
    frame.resize(size);
    return frame;
}

static int feed_all(UbxParser& parser, const std::vector<uint8_t>& bytes) {
    int packets = 0;
    for (auto byte : bytes) {
        if (parser.feed(byte)) {
            packets++;
        }
    }
    return packets;
}

static std::vector<uint8_t> mon_ver(const char* software, const char* hardware, const std::vector<const char*>& extensions) {
    std::vector<uint8_t> payload(40 + extensions.size() * 30, 0);
    strncpy(reinterpret_cast<char*>(&payload[0]), software, 30);
    strncpy(reinterpret_cast<char*>(&payload[30]), hardware, 10);
    for (size_t i = 0; i < extensions.size(); i++) {
        strncpy(reinterpret_cast<char*>(&payload[40 + i * 30]), extensions[i], 30);
    }
    return payload;
}

TEST_CASE("ubx_encode creates a frame with sync characters, length and checksum") {
    const auto frame = encode(UBX_CLASS_MON, UBX_ID_MON_VER, {});
    const std::vector<uint8_t> expected = { 0xB5, 0x62, 0x0A, 0x04, 0x00, 0x00, 0x0E, 0x34 };
    CHECK_EQ(frame, expected);

    const auto with_payload = encode(UBX_CLASS_CFG, UBX_ID_CFG_MSG, { 0xF0, 0x01, 0x00 });
    REQUIRE_EQ(with_payload.size(), 11);
    CHECK_EQ(with_payload[4], 3);
    CHECK_EQ(with_payload[5], 0);
    uint8_t ck_a, ck_b;
    ubx_checksum(&with_payload[2], 7, ck_a, ck_b);
    CHECK_EQ(with_payload[9], ck_a);
    CHECK_EQ(with_payload[10], ck_b);
}

TEST_CASE("ubx_encode fails when the output is too small") {
    uint8_t out[8];
    const uint8_t payload[1] = { 1 };
    CHECK_EQ(ubx_encode(UBX_CLASS_CFG, UBX_ID_CFG_MSG, payload, 1, out, sizeof(out)), 0);
}

TEST_CASE("UbxParser finds packets between NMEA sentences") {
    UbxParser parser;
    std::vector<uint8_t> stream;
    const char* nmea = "$GPGGA,,,,,,0,,,,,,,,*66\r\n";
    stream.insert(stream.end(), nmea, nmea + strlen(nmea));
    const auto ack = encode(UBX_CLASS_ACK, UBX_ID_ACK_ACK, { UBX_CLASS_CFG, UBX_ID_CFG_VALSET });
    stream.insert(stream.end(), ack.begin(), ack.end());
    stream.insert(stream.end(), nmea, nmea + strlen(nmea));

    CHECK_EQ(feed_all(parser, stream), 1);
    CHECK_EQ(parser.packet().msg_class, UBX_CLASS_ACK);
    CHECK_EQ(parser.packet().length, 2);
}

TEST_CASE("UbxParser rejects a packet with a wrong checksum") {
    UbxParser parser;
    auto frame = encode(UBX_CLASS_ACK, UBX_ID_ACK_ACK, { UBX_CLASS_CFG, UBX_ID_CFG_VALSET });
    frame.back() ^= 0xFF;
    CHECK_EQ(feed_all(parser, frame), 0);

    // It recovers for the next packet
    CHECK_EQ(feed_all(parser, encode(UBX_CLASS_ACK, UBX_ID_ACK_ACK, { 1, 2 })), 1);
}

TEST_CASE("UbxParser handles a repeated first sync character and empty payloads") {
    UbxParser parser;
    auto frame = encode(UBX_CLASS_MON, UBX_ID_MON_VER, {});
    frame.insert(frame.begin(), UBX_SYNC_1);
    CHECK_EQ(feed_all(parser, frame), 1);
    CHECK_EQ(parser.packet().msg_id, UBX_ID_MON_VER);
    CHECK_EQ(parser.packet().length, 0);
}

TEST_CASE("UbxParser skips packets that are larger than its buffer") {
    UbxParser parser;
    const std::vector<uint8_t> payload(UBX_MAX_PAYLOAD + 1, 0x55);
    CHECK_EQ(feed_all(parser, encode(UBX_CLASS_MON, UBX_ID_MON_VER, payload)), 0);
    CHECK_EQ(feed_all(parser, encode(UBX_CLASS_ACK, UBX_ID_ACK_NAK, { 1, 2 })), 1);
}

TEST_CASE("UbxParser ignores a packet inside the payload of an oversized packet") {
    UbxParser parser;
    std::vector<uint8_t> payload(UBX_MAX_PAYLOAD + 1, 0x55);
    const auto embedded = encode(UBX_CLASS_ACK, UBX_ID_ACK_ACK, { UBX_CLASS_CFG, UBX_ID_CFG_VALSET });
    std::copy(embedded.begin(), embedded.end(), payload.begin() + 10);
    CHECK_EQ(feed_all(parser, encode(UBX_CLASS_MON, UBX_ID_MON_VER, payload)), 0);

    // The checksum of the oversized packet doesn't start a new packet
    CHECK_EQ(feed_all(parser, encode(UBX_CLASS_ACK, UBX_ID_ACK_NAK, { 1, 2 })), 1);
    CHECK_EQ(parser.packet().msg_id, UBX_ID_ACK_NAK);
}

TEST_CASE("ubx_parse_ack recognizes ACK and NAK for a message") {
    UbxParser parser;
    REQUIRE_EQ(feed_all(parser, encode(UBX_CLASS_ACK, UBX_ID_ACK_ACK, { UBX_CLASS_CFG, UBX_ID_CFG_VALSET })), 1);
    CHECK_EQ(ubx_parse_ack(parser.packet(), UBX_CLASS_CFG, UBX_ID_CFG_VALSET), UbxAck::Ack);
    CHECK_EQ(ubx_parse_ack(parser.packet(), UBX_CLASS_CFG, UBX_ID_CFG_MSG), UbxAck::None);

    REQUIRE_EQ(feed_all(parser, encode(UBX_CLASS_ACK, UBX_ID_ACK_NAK, { UBX_CLASS_CFG, UBX_ID_CFG_MSG })), 1);
    CHECK_EQ(ubx_parse_ack(parser.packet(), UBX_CLASS_CFG, UBX_ID_CFG_MSG), UbxAck::Nak);

    REQUIRE_EQ(feed_all(parser, encode(UBX_CLASS_MON, UBX_ID_MON_VER, { UBX_CLASS_CFG, UBX_ID_CFG_MSG })), 1);
    CHECK_EQ(ubx_parse_ack(parser.packet(), UBX_CLASS_CFG, UBX_ID_CFG_MSG), UbxAck::None);
}

TEST_CASE("ubx_model_from_mon_ver maps the protocol version") {
    auto expect_model = [](const std::vector<uint8_t>& payload, GpsModel expected) {
        CHECK_EQ(ubx_model_from_mon_ver(payload.data(), payload.size()), expected);
    };
    expect_model(mon_ver("ROM SPG 5.10 (7b202e)", "000A0000", { "ROM BASE 0x118B2060", "FWVER=SPG 5.10", "PROTVER=34.10", "MOD=MAX-M10S" }), GPS_MODEL_UBLOX10);
    expect_model(mon_ver("EXT CORE 4.04 (7f89f7)", "00190000", { "FWVER=SPG 4.04", "PROTVER=32.01" }), GPS_MODEL_UBLOX9);
    expect_model(mon_ver("ROM CORE 3.01 (107888)", "00080000", { "FWVER=SPG 3.01", "PROTVER=18.00" }), GPS_MODEL_UBLOX8);
    expect_model(mon_ver("2.01 (75350)", "00080000", { "PROTVER 15.00", "GPS;SBAS;GLO;BDS;QZSS" }), GPS_MODEL_UBLOX8);
    expect_model(mon_ver("1.00 (59842)", "00070000", { "PROTVER 14.00" }), GPS_MODEL_UBLOX7);
}

TEST_CASE("ubx_model_from_mon_ver uses the hardware version without protocol version") {
    auto expect_model = [](const char* hardware, GpsModel expected) {
        const auto payload = mon_ver("7.03 (45969)", hardware, {});
        CHECK_EQ(ubx_model_from_mon_ver(payload.data(), payload.size()), expected);
    };
    expect_model("00040007", GPS_MODEL_UBLOX6);
    expect_model("00070000", GPS_MODEL_UBLOX7);
    expect_model("00080000", GPS_MODEL_UBLOX8);
    expect_model("00190000", GPS_MODEL_UBLOX9);
    expect_model("000A0000", GPS_MODEL_UBLOX10);
    expect_model("12345678", GPS_MODEL_UNKNOWN);
    expect_model("", GPS_MODEL_UNKNOWN);
}

TEST_CASE("ubx_model_from_mon_ver rejects a short payload") {
    const auto payload = mon_ver("ROM SPG 5.10", "000A0000", {});
    CHECK_EQ(ubx_model_from_mon_ver(payload.data(), 39), GPS_MODEL_UNKNOWN);
}
