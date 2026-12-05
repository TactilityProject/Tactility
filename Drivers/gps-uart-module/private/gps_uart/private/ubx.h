// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <gps/gps.h>

#include <cstddef>
#include <cstdint>

namespace gps_uart {

constexpr uint8_t UBX_SYNC_1 = 0xB5;
constexpr uint8_t UBX_SYNC_2 = 0x62;

constexpr uint8_t UBX_CLASS_ACK = 0x05;
constexpr uint8_t UBX_ID_ACK_NAK = 0x00;
constexpr uint8_t UBX_ID_ACK_ACK = 0x01;

constexpr uint8_t UBX_CLASS_CFG = 0x06;
constexpr uint8_t UBX_ID_CFG_PRT = 0x00;
constexpr uint8_t UBX_ID_CFG_MSG = 0x01;
constexpr uint8_t UBX_ID_CFG_INF = 0x02;
constexpr uint8_t UBX_ID_CFG_CFG = 0x09;
constexpr uint8_t UBX_ID_CFG_VALSET = 0x8A;
constexpr uint8_t UBX_ID_CFG_VALGET = 0x8B;

constexpr uint8_t UBX_CLASS_MON = 0x0A;
constexpr uint8_t UBX_ID_MON_VER = 0x04;

/** Sync characters, class, ID, length and checksum */
constexpr size_t UBX_FRAME_OVERHEAD = 8;

/** Largest payload the parser keeps. Larger packets are discarded as a whole. */
constexpr size_t UBX_MAX_PAYLOAD = 512;

struct UbxPacket {
    uint8_t msg_class;
    uint8_t msg_id;
    uint16_t length;
    uint8_t payload[UBX_MAX_PAYLOAD];
};

/** 8-bit Fletcher checksum over class, ID, length and payload */
void ubx_checksum(const uint8_t* data, size_t size, uint8_t& ck_a, uint8_t& ck_b);

/**
 * Writes a complete UBX frame into out.
 * @return the frame size, or 0 when out is too small
 */
size_t ubx_encode(uint8_t msg_class, uint8_t msg_id, const uint8_t* payload, size_t payload_size, uint8_t* out, size_t out_size);

/** Finds UBX packets in a byte stream that can also hold NMEA */
class UbxParser {
public:
    void reset() { state = State::Sync1; }

    /** @return true when the byte completed a packet with a valid checksum, which packet() then holds */
    bool feed(uint8_t byte);

    const UbxPacket& packet() const { return current; }

private:
    enum class State { Sync1, Sync2, Class, Id, Length1, Length2, Payload, ChecksumA, ChecksumB, Skip };

    State state = State::Sync1;
    size_t received = 0;
    /** Payload and checksum bytes of an oversized packet that are still to be discarded */
    size_t skip_remaining = 0;
    uint8_t ck_a = 0;
    uint8_t ck_b = 0;
    uint8_t expected_ck_a = 0;
    UbxPacket current {};

    void add_to_checksum(uint8_t byte);
};

enum class UbxAck { None, Ack, Nak };

/** @return whether the packet acknowledges or rejects the message with msg_class and msg_id */
UbxAck ubx_parse_ack(const UbxPacket& packet, uint8_t msg_class, uint8_t msg_id);

/**
 * Maps a UBX-MON-VER payload to a u-blox generation.
 * The protocol version (PROTVER extension) decides, the hardware version is used when it's absent.
 * @return GPS_MODEL_UBLOX6 to GPS_MODEL_UBLOX10, or GPS_MODEL_UNKNOWN
 */
GpsModel ubx_model_from_mon_ver(const uint8_t* payload, size_t size);

bool ubx_is_ublox(GpsModel model);

/** @return true for u-blox 9 and 10, which are configured with UBX-CFG-VALSET */
bool ubx_has_configuration_database(GpsModel model);

} // namespace gps_uart
