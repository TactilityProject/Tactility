// SPDX-License-Identifier: Apache-2.0
#include <gps_uart/private/ubx.h>

#include <cstdlib>
#include <cstring>

namespace gps_uart {

constexpr size_t MON_VER_SW_SIZE = 30;
constexpr size_t MON_VER_HW_SIZE = 10;
constexpr size_t MON_VER_EXTENSION_SIZE = 30;

void ubx_checksum(const uint8_t* data, size_t size, uint8_t& ck_a, uint8_t& ck_b) {
    ck_a = 0;
    ck_b = 0;
    for (size_t i = 0; i < size; i++) {
        ck_a = static_cast<uint8_t>(ck_a + data[i]);
        ck_b = static_cast<uint8_t>(ck_b + ck_a);
    }
}

size_t ubx_encode(uint8_t msg_class, uint8_t msg_id, const uint8_t* payload, size_t payload_size, uint8_t* out, size_t out_size) {
    const size_t frame_size = payload_size + UBX_FRAME_OVERHEAD;
    if (frame_size > out_size || payload_size > 0xFFFF) {
        return 0;
    }
    out[0] = UBX_SYNC_1;
    out[1] = UBX_SYNC_2;
    out[2] = msg_class;
    out[3] = msg_id;
    out[4] = static_cast<uint8_t>(payload_size & 0xFF);
    out[5] = static_cast<uint8_t>(payload_size >> 8);
    if (payload_size > 0) {
        memcpy(&out[6], payload, payload_size);
    }
    ubx_checksum(&out[2], payload_size + 4, out[6 + payload_size], out[7 + payload_size]);
    return frame_size;
}

void UbxParser::add_to_checksum(uint8_t byte) {
    ck_a = static_cast<uint8_t>(ck_a + byte);
    ck_b = static_cast<uint8_t>(ck_b + ck_a);
}

bool UbxParser::feed(uint8_t byte) {
    switch (state) {
        case State::Sync1:
            if (byte == UBX_SYNC_1) {
                state = State::Sync2;
            }
            return false;
        case State::Sync2:
            if (byte == UBX_SYNC_2) {
                state = State::Class;
            } else {
                state = byte == UBX_SYNC_1 ? State::Sync2 : State::Sync1;
            }
            return false;
        case State::Class:
            ck_a = 0;
            ck_b = 0;
            add_to_checksum(byte);
            current.msg_class = byte;
            state = State::Id;
            return false;
        case State::Id:
            add_to_checksum(byte);
            current.msg_id = byte;
            state = State::Length1;
            return false;
        case State::Length1:
            add_to_checksum(byte);
            current.length = byte;
            state = State::Length2;
            return false;
        case State::Length2:
            add_to_checksum(byte);
            current.length = static_cast<uint16_t>(current.length | (byte << 8));
            received = 0;
            if (current.length > UBX_MAX_PAYLOAD) {
                skip_remaining = current.length + 2;
                state = State::Skip;
            } else {
                state = current.length == 0 ? State::ChecksumA : State::Payload;
            }
            return false;
        case State::Payload:
            add_to_checksum(byte);
            current.payload[received++] = byte;
            if (received == current.length) {
                state = State::ChecksumA;
            }
            return false;
        case State::ChecksumA:
            expected_ck_a = byte;
            state = State::ChecksumB;
            return false;
        case State::ChecksumB:
            state = State::Sync1;
            return expected_ck_a == ck_a && byte == ck_b;
        case State::Skip:
            if (--skip_remaining == 0) {
                state = State::Sync1;
            }
            return false;
    }
    return false;
}

UbxAck ubx_parse_ack(const UbxPacket& packet, uint8_t msg_class, uint8_t msg_id) {
    if (packet.msg_class != UBX_CLASS_ACK || packet.length != 2 || packet.payload[0] != msg_class || packet.payload[1] != msg_id) {
        return UbxAck::None;
    }
    if (packet.msg_id == UBX_ID_ACK_ACK) {
        return UbxAck::Ack;
    }
    if (packet.msg_id == UBX_ID_ACK_NAK) {
        return UbxAck::Nak;
    }
    return UbxAck::None;
}

// Copies a fixed size, possibly unterminated, string field
static void copy_field(const uint8_t* field, size_t size, char* out, size_t out_size) {
    size_t length = 0;
    while (length < size && length + 1 < out_size && field[length] != 0) {
        out[length] = static_cast<char>(field[length]);
        length++;
    }
    out[length] = 0;
}

// Reads the major version of "PROTVER=18.00" (protocol 18 and later) or "PROTVER 15.00" (older)
static int parse_protocol_version(const char* extension) {
    constexpr const char* PREFIX = "PROTVER";
    const size_t prefix_length = strlen(PREFIX);
    if (strncmp(extension, PREFIX, prefix_length) != 0) {
        return -1;
    }
    const char* value = extension + prefix_length;
    while (*value == '=' || *value == ' ') {
        value++;
    }
    char* end = nullptr;
    const long major = strtol(value, &end, 10);
    return end == value ? -1 : static_cast<int>(major);
}

static GpsModel model_from_protocol_version(int major) {
    if (major >= 34) {
        return GPS_MODEL_UBLOX10;
    }
    if (major >= 24) {
        return GPS_MODEL_UBLOX9;
    }
    if (major >= 15) {
        return GPS_MODEL_UBLOX8;
    }
    if (major == 14) {
        return GPS_MODEL_UBLOX7;
    }
    return GPS_MODEL_UBLOX6;
}

static GpsModel model_from_hardware_version(const char* hardware) {
    char* end = nullptr;
    const unsigned long version = strtoul(hardware, &end, 16);
    if (end == hardware) {
        return GPS_MODEL_UNKNOWN;
    }
    switch (version >> 16) {
        case 0x000A: return GPS_MODEL_UBLOX10;
        case 0x0019: return GPS_MODEL_UBLOX9;
        case 0x0008: return GPS_MODEL_UBLOX8;
        case 0x0007: return GPS_MODEL_UBLOX7;
        case 0x0004: return GPS_MODEL_UBLOX6;
        default: return GPS_MODEL_UNKNOWN;
    }
}

GpsModel ubx_model_from_mon_ver(const uint8_t* payload, size_t size) {
    if (size < MON_VER_SW_SIZE + MON_VER_HW_SIZE) {
        return GPS_MODEL_UNKNOWN;
    }
    for (size_t offset = MON_VER_SW_SIZE + MON_VER_HW_SIZE; offset + MON_VER_EXTENSION_SIZE <= size; offset += MON_VER_EXTENSION_SIZE) {
        char extension[MON_VER_EXTENSION_SIZE + 1];
        copy_field(&payload[offset], MON_VER_EXTENSION_SIZE, extension, sizeof(extension));
        const int major = parse_protocol_version(extension);
        if (major >= 0) {
            return model_from_protocol_version(major);
        }
    }
    char hardware[MON_VER_HW_SIZE + 1];
    copy_field(&payload[MON_VER_SW_SIZE], MON_VER_HW_SIZE, hardware, sizeof(hardware));
    return model_from_hardware_version(hardware);
}

bool ubx_is_ublox(GpsModel model) {
    switch (model) {
        case GPS_MODEL_UBLOX6:
        case GPS_MODEL_UBLOX7:
        case GPS_MODEL_UBLOX8:
        case GPS_MODEL_UBLOX9:
        case GPS_MODEL_UBLOX10:
            return true;
        default:
            return false;
    }
}

bool ubx_has_configuration_database(GpsModel model) {
    return model == GPS_MODEL_UBLOX9 || model == GPS_MODEL_UBLOX10;
}

} // namespace gps_uart
