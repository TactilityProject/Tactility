// SPDX-License-Identifier: Apache-2.0
//
// u-blox receiver identification and configuration, following:
// - u-blox 8 / u-blox M8 Receiver description including protocol specification (UBX-13003221)
//   for UBX framing, UBX-ACK, UBX-MON-VER, UBX-CFG-PRT, UBX-CFG-MSG, UBX-CFG-INF and UBX-CFG-CFG (u-blox 6, 7 and 8)
// - u-blox M10 SPG 5.10 Interface description (UBX-21035062)
//   for UBX-CFG-VALGET, UBX-CFG-VALSET and the configuration keys (u-blox 9 and 10)
#include <gps_uart/private/receiver.h>

#include <tactility/log.h>

#include <cstring>

namespace gps_uart {

constexpr auto* TAG = "gps_ublox";

// The receivers answer within one second
constexpr uint32_t REPLY_TIMEOUT_MS = 1100;
constexpr uint32_t READ_SLICE_MS = 50;

// UBX-CFG-PRT, UBX-CFG-MSG and UBX-CFG-INF keep a setting per I/O port. Receivers are connected with UART1.
constexpr size_t UART1_PORT = 1;
constexpr size_t PRT_SIZE = 20;
constexpr size_t PRT_OUT_PROTO_MASK_OFFSET = 14;
constexpr uint8_t PRT_OUT_NMEA = 0x02;
constexpr uint8_t NMEA_CLASS = 0xF0;
constexpr uint8_t INF_PROTOCOL_NMEA = 1;
constexpr size_t INF_MASK_OFFSET = 4;
constexpr size_t INF_BLOCK_SIZE = 10;
// UBX-CFG-CFG saveMask bits of the port (PRT), message (MSG) and information (INF) configuration sections
constexpr uint8_t SAVE_MASK_PRT = 0x01;
constexpr uint8_t SAVE_MASK_MSG_INF = 0x06;

constexpr uint8_t VALSET_LAYERS_RAM_BBR = 0x03;
constexpr uint8_t VALGET_LAYER_RAM = 0x00;

// The receivers output GGA, GLL, GSA, GSV, RMC and VTG and information messages by default.
// The driver needs GGA, GSA, GSV and RMC.
struct MessageRate {
    uint8_t nmea_id;
    uint8_t rate;
};

constexpr MessageRate MESSAGE_RATES[] = {
    { 0x00, 1 }, // GGA
    { 0x04, 1 }, // RMC
    { 0x02, 1 }, // GSA
    { 0x03, 1 }, // GSV
    { 0x01, 0 }, // GLL
    { 0x05, 0 }, // VTG
};

struct ConfigurationValue {
    uint32_t key;
    uint8_t value;
};

constexpr ConfigurationValue CONFIGURATION_VALUES[] = {
    { 0x10740002, 1 }, // CFG-UART1OUTPROT-NMEA
    { 0x209100bb, 1 }, // CFG-MSGOUT-NMEA_ID_GGA_UART1
    { 0x209100ac, 1 }, // CFG-MSGOUT-NMEA_ID_RMC_UART1
    { 0x209100c0, 1 }, // CFG-MSGOUT-NMEA_ID_GSA_UART1
    { 0x209100c5, 1 }, // CFG-MSGOUT-NMEA_ID_GSV_UART1
    { 0x209100ca, 0 }, // CFG-MSGOUT-NMEA_ID_GLL_UART1
    { 0x209100b1, 0 }, // CFG-MSGOUT-NMEA_ID_VTG_UART1
    { 0x20920007, 0 }, // CFG-INFMSG-NMEA_UART1
};

constexpr size_t CONFIGURATION_VALUE_COUNT = sizeof(CONFIGURATION_VALUES) / sizeof(CONFIGURATION_VALUES[0]);

enum class Reply { Ok, Nak, Timeout };

static bool send(SerialPort& port, uint8_t msg_class, uint8_t msg_id, const uint8_t* payload, size_t payload_size) {
    uint8_t frame[64];
    const size_t size = ubx_encode(msg_class, msg_id, payload, payload_size, frame, sizeof(frame));
    return size > 0 && port.write(frame, size);
}

/**
 * Waits for the reply to a message. A poll is answered with a packet of the same class and ID, which parser.packet()
 * holds when this returns Reply::Ok. Other messages are answered with UBX-ACK-ACK.
 */
static Reply wait_reply(SerialPort& port, UbxParser& parser, uint8_t msg_class, uint8_t msg_id, bool poll) {
    parser.reset();
    const uint32_t start = port.millis();
    while (!port.is_cancelled()) {
        const uint32_t elapsed = port.millis() - start;
        if (elapsed >= REPLY_TIMEOUT_MS) {
            break;
        }
        const uint32_t remaining = REPLY_TIMEOUT_MS - elapsed;
        uint8_t byte;
        if (!port.read_byte(byte, remaining < READ_SLICE_MS ? remaining : READ_SLICE_MS) || !parser.feed(byte)) {
            continue;
        }
        const auto& packet = parser.packet();
        const UbxAck ack = ubx_parse_ack(packet, msg_class, msg_id);
        if (ack == UbxAck::Nak) {
            return Reply::Nak;
        }
        if (poll ? (packet.msg_class == msg_class && packet.msg_id == msg_id) : ack == UbxAck::Ack) {
            return Reply::Ok;
        }
    }
    return Reply::Timeout;
}

static Reply poll(SerialPort& port, UbxParser& parser, uint8_t msg_class, uint8_t msg_id, const uint8_t* payload, size_t payload_size) {
    if (!send(port, msg_class, msg_id, payload, payload_size)) {
        return Reply::Timeout;
    }
    return wait_reply(port, parser, msg_class, msg_id, true);
}

static bool command(SerialPort& port, UbxParser& parser, uint8_t msg_class, uint8_t msg_id, const uint8_t* payload, size_t payload_size) {
    if (!send(port, msg_class, msg_id, payload, payload_size)) {
        return false;
    }
    const Reply reply = wait_reply(port, parser, msg_class, msg_id, false);
    if (reply != Reply::Ok) {
        LOG_W(TAG, "Message 0x%02X 0x%02X %s", msg_class, msg_id, reply == Reply::Nak ? "rejected" : "not acknowledged");
    }
    return reply == Reply::Ok;
}

static void write_u32(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value >> 16);
    out[3] = static_cast<uint8_t>(value >> 24);
}

static uint32_t read_u32(const uint8_t* in) {
    return in[0] | (in[1] << 8) | (in[2] << 16) | (static_cast<uint32_t>(in[3]) << 24);
}

// Bits 28 to 30 of a key encode the size of its value
static size_t value_size_of_key(uint32_t key) {
    switch ((key >> 28) & 0x07) {
        case 1:
        case 2: return 1;
        case 3: return 2;
        case 4: return 4;
        case 5: return 8;
        default: return 0;
    }
}

static const ConfigurationValue* find_configuration_value(uint32_t key) {
    for (const auto& item : CONFIGURATION_VALUES) {
        if (item.key == key) {
            return &item;
        }
    }
    return nullptr;
}

static CheckResult check_database(SerialPort& port, UbxParser& parser) {
    uint8_t payload[4 + CONFIGURATION_VALUE_COUNT * 4] = { 0x00, VALGET_LAYER_RAM, 0x00, 0x00 };
    for (size_t i = 0; i < CONFIGURATION_VALUE_COUNT; i++) {
        write_u32(&payload[4 + i * 4], CONFIGURATION_VALUES[i].key);
    }
    const Reply reply = poll(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_VALGET, payload, sizeof(payload));
    if (reply != Reply::Ok) {
        return reply == Reply::Timeout ? CheckResult::NoResponse : CheckResult::NotConfigured;
    }

    const auto& packet = parser.packet();
    size_t matches = 0;
    size_t offset = 4;
    while (offset + 4 <= packet.length) {
        const uint32_t key = read_u32(&packet.payload[offset]);
        const size_t value_size = value_size_of_key(key);
        offset += 4;
        if (value_size == 0 || offset + value_size > packet.length) {
            return CheckResult::NotConfigured;
        }
        const auto* expected = find_configuration_value(key);
        if (expected == nullptr || value_size != 1 || packet.payload[offset] != expected->value) {
            return CheckResult::NotConfigured;
        }
        matches++;
        offset += value_size;
    }
    return matches == CONFIGURATION_VALUE_COUNT ? CheckResult::Configured : CheckResult::NotConfigured;
}

static bool configure_database(SerialPort& port, UbxParser& parser) {
    uint8_t payload[4 + CONFIGURATION_VALUE_COUNT * 5] = { 0x00, VALSET_LAYERS_RAM_BBR, 0x00, 0x00 };
    for (size_t i = 0; i < CONFIGURATION_VALUE_COUNT; i++) {
        write_u32(&payload[4 + i * 5], CONFIGURATION_VALUES[i].key);
        payload[8 + i * 5] = CONFIGURATION_VALUES[i].value;
    }
    return command(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_VALSET, payload, sizeof(payload));
}

static Reply poll_nmea_information(SerialPort& port, UbxParser& parser) {
    const uint8_t payload[] = { INF_PROTOCOL_NMEA };
    const Reply reply = poll(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_INF, payload, sizeof(payload));
    if (reply == Reply::Ok && (parser.packet().length < INF_BLOCK_SIZE || parser.packet().payload[0] != INF_PROTOCOL_NMEA)) {
        return Reply::Nak;
    }
    return reply;
}

static Reply poll_uart1_port(SerialPort& port, UbxParser& parser) {
    const uint8_t payload[] = { static_cast<uint8_t>(UART1_PORT) };
    const Reply reply = poll(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_PRT, payload, sizeof(payload));
    if (reply == Reply::Ok && (parser.packet().length < PRT_SIZE || parser.packet().payload[0] != UART1_PORT)) {
        return Reply::Nak;
    }
    return reply;
}

static bool has_nmea_output(const UbxPacket& port_configuration) {
    return (port_configuration.payload[PRT_OUT_PROTO_MASK_OFFSET] & PRT_OUT_NMEA) != 0;
}

static CheckResult check_messages(SerialPort& port, UbxParser& parser) {
    const Reply port_reply = poll_uart1_port(port, parser);
    if (port_reply == Reply::Timeout) {
        return CheckResult::NoResponse;
    }
    if (port_reply != Reply::Ok || !has_nmea_output(parser.packet())) {
        return CheckResult::NotConfigured;
    }
    for (const auto& message : MESSAGE_RATES) {
        const uint8_t payload[] = { NMEA_CLASS, message.nmea_id };
        const Reply reply = poll(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_MSG, payload, sizeof(payload));
        const auto& packet = parser.packet();
        if (reply != Reply::Ok || packet.length < 2 + UART1_PORT + 1 || packet.payload[2 + UART1_PORT] != message.rate) {
            return CheckResult::NotConfigured;
        }
    }
    if (poll_nmea_information(port, parser) != Reply::Ok || parser.packet().payload[INF_MASK_OFFSET + UART1_PORT] != 0) {
        return CheckResult::NotConfigured;
    }
    return CheckResult::Configured;
}

/** Adds NMEA to the output protocols of UART1. @return false when that failed, enabled tells whether it changed */
static bool enable_nmea_output(SerialPort& port, UbxParser& parser, bool& enabled) {
    enabled = false;
    if (poll_uart1_port(port, parser) != Reply::Ok) {
        return false;
    }
    if (has_nmea_output(parser.packet())) {
        return true;
    }
    // The other fields are written as polled, so the baud rate, mode and other protocols stay the same
    uint8_t configuration[PRT_SIZE];
    memcpy(configuration, parser.packet().payload, PRT_SIZE);
    configuration[PRT_OUT_PROTO_MASK_OFFSET] |= PRT_OUT_NMEA;
    enabled = true;
    if (command(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_PRT, configuration, sizeof(configuration))) {
        return true;
    }
    // Writing the port configuration resets the port, which can corrupt the acknowledgement
    return poll_uart1_port(port, parser) == Reply::Ok && has_nmea_output(parser.packet());
}

static bool configure_messages(SerialPort& port, UbxParser& parser) {
    bool port_changed;
    if (!enable_nmea_output(port, parser, port_changed)) {
        return false;
    }

    for (const auto& message : MESSAGE_RATES) {
        // Without a port list, the rate applies to the port that receives the message
        const uint8_t payload[] = { NMEA_CLASS, message.nmea_id, message.rate };
        if (!command(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_MSG, payload, sizeof(payload))) {
            return false;
        }
    }

    if (poll_nmea_information(port, parser) != Reply::Ok) {
        return false;
    }
    uint8_t information[INF_BLOCK_SIZE];
    memcpy(information, parser.packet().payload, INF_BLOCK_SIZE);
    information[INF_MASK_OFFSET + UART1_PORT] = 0;
    if (!command(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_INF, information, sizeof(information))) {
        return false;
    }

    // Without a device mask, it's saved to all non-volatile memories that are available
    const uint8_t save_mask = port_changed ? SAVE_MASK_MSG_INF | SAVE_MASK_PRT : SAVE_MASK_MSG_INF;
    const uint8_t save[12] = { 0, 0, 0, 0, save_mask, 0, 0, 0, 0, 0, 0, 0 };
    return command(port, parser, UBX_CLASS_CFG, UBX_ID_CFG_CFG, save, sizeof(save));
}

GpsModel ublox_identify(SerialPort& port, UbxParser& parser, int attempts) {
    for (int attempt = 0; attempt < attempts && !port.is_cancelled(); attempt++) {
        if (poll(port, parser, UBX_CLASS_MON, UBX_ID_MON_VER, nullptr, 0) == Reply::Ok) {
            const auto& packet = parser.packet();
            return ubx_model_from_mon_ver(packet.payload, packet.length);
        }
    }
    return GPS_MODEL_UNKNOWN;
}

CheckResult ublox_check(SerialPort& port, UbxParser& parser, GpsModel model) {
    return ubx_has_configuration_database(model) ? check_database(port, parser) : check_messages(port, parser);
}

bool ublox_configure(SerialPort& port, UbxParser& parser, GpsModel model) {
    return ubx_has_configuration_database(model) ? configure_database(port, parser) : configure_messages(port, parser);
}

} // namespace gps_uart
