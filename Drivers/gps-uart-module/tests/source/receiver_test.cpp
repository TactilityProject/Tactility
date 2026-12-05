// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <gps_uart/private/receiver.h>

#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

using namespace gps_uart;

namespace {

constexpr uint32_t NMEA_INTERVAL_MS = 1000;
constexpr const char* NMEA_SENTENCE = "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n";

/** Simulates a receiver on a UART with a virtual clock */
class FakeReceiver final : public SerialPort {
public:
    enum class Kind { Absent, Nmea, Ublox };

    Kind kind = Kind::Absent;
    GpsModel generation = GPS_MODEL_UNKNOWN;
    bool reject_configuration = false;
    bool drop_port_acknowledgement = false;
    uint32_t cancel_at_ms = UINT32_MAX;

    // Configuration database of u-blox 9 and 10
    std::map<uint32_t, uint8_t> values = {
        { 0x209100bb, 1 }, { 0x209100ac, 1 }, { 0x209100c0, 1 }, { 0x209100c5, 1 },
        { 0x209100ca, 1 }, { 0x209100b1, 1 }, { 0x20920007, 0x07 }, { 0x10740002, 1 },
    };
    uint8_t valset_layers = 0;
    // NMEA rates per message and port, and NMEA information masks per port, of u-blox 6, 7 and 8
    std::map<uint8_t, std::array<uint8_t, 6>> rates = {
        { 0x00, { 1, 1, 1, 1, 1, 0 } }, { 0x01, { 1, 1, 1, 1, 1, 0 } }, { 0x02, { 1, 1, 1, 1, 1, 0 } },
        { 0x03, { 1, 1, 1, 1, 1, 0 } }, { 0x04, { 1, 1, 1, 1, 1, 0 } }, { 0x05, { 1, 1, 1, 1, 1, 0 } },
    };
    std::array<uint8_t, 6> information_masks = { 0x07, 0x07, 0x07, 0x07, 0x07, 0 };
    // UBX-CFG-PRT of UART1: 38400 baud, 8N1, UBX and NMEA in, UBX and NMEA out
    std::array<uint8_t, 20> uart1 = { 1, 0, 0, 0, 0xC0, 0x08, 0, 0, 0x00, 0x96, 0, 0, 0x03, 0, 0x03, 0, 0, 0, 0, 0 };
    int saves = 0;
    uint8_t save_mask = 0;

    std::vector<std::pair<uint8_t, uint8_t>> received;
    size_t bytes_written = 0;
    uint32_t time_ms = 0;

    static FakeReceiver ublox(GpsModel generation) {
        FakeReceiver receiver;
        receiver.kind = Kind::Ublox;
        receiver.generation = generation;
        return receiver;
    }

    static FakeReceiver nmea() {
        FakeReceiver receiver;
        receiver.kind = Kind::Nmea;
        return receiver;
    }

    bool write(const uint8_t* data, size_t size) override {
        bytes_written += size;
        for (size_t i = 0; i < size; i++) {
            if (input.feed(data[i])) {
                handle(input.packet());
            }
        }
        return true;
    }

    bool read_byte(uint8_t& out, uint32_t timeout_ms) override {
        if (output.empty()) {
            time_ms += timeout_ms;
            if (kind != Kind::Absent && outputs_nmea() && time_ms - last_nmea_ms >= NMEA_INTERVAL_MS) {
                last_nmea_ms = time_ms;
                output.insert(output.end(), NMEA_SENTENCE, NMEA_SENTENCE + strlen(NMEA_SENTENCE));
            }
            if (output.empty()) {
                return false;
            }
        }
        out = output.front();
        output.pop_front();
        return true;
    }

    uint32_t millis() override { return time_ms; }

    bool is_cancelled() override { return time_ms >= cancel_at_ms; }

    bool outputs_nmea() const {
        if (kind != Kind::Ublox) {
            return true;
        }
        return ubx_has_configuration_database(generation) ? values.at(0x10740002) != 0 : (uart1[14] & 0x02) != 0;
    }

    /** Matches the driver's message configuration, but without NMEA output */
    void configure_messages_without_nmea_output() {
        for (auto key : { 0x209100ca, 0x209100b1, 0x20920007 }) {
            values[key] = 0;
        }
        values[0x10740002] = 0;
        rates.at(0x01)[1] = 0;
        rates.at(0x05)[1] = 0;
        information_masks[1] = 0;
        uart1[14] = 0x01;
    }

    int count(uint8_t msg_class, uint8_t msg_id) const {
        int result = 0;
        for (const auto& message : received) {
            result += message.first == msg_class && message.second == msg_id;
        }
        return result;
    }

private:
    UbxParser input;
    std::deque<uint8_t> output;
    uint32_t last_nmea_ms = 0;

    void reply(uint8_t msg_class, uint8_t msg_id, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> frame(payload.size() + UBX_FRAME_OVERHEAD);
        frame.resize(ubx_encode(msg_class, msg_id, payload.data(), payload.size(), frame.data(), frame.size()));
        output.insert(output.end(), frame.begin(), frame.end());
    }

    void acknowledge(const UbxPacket& packet, bool ok) {
        reply(UBX_CLASS_ACK, ok ? UBX_ID_ACK_ACK : UBX_ID_ACK_NAK, { packet.msg_class, packet.msg_id });
    }

    static uint32_t read_u32(const uint8_t* in) {
        return in[0] | (in[1] << 8) | (in[2] << 16) | (static_cast<uint32_t>(in[3]) << 24);
    }

    void handle(const UbxPacket& packet) {
        if (kind != Kind::Ublox) {
            return;
        }
        received.emplace_back(packet.msg_class, packet.msg_id);
        const bool database = ubx_has_configuration_database(generation);

        if (packet.msg_class == UBX_CLASS_MON && packet.msg_id == UBX_ID_MON_VER) {
            std::vector<uint8_t> payload(70, 0);
            const char* protocol = generation == GPS_MODEL_UBLOX10 ? "PROTVER=34.10" : generation == GPS_MODEL_UBLOX9 ? "PROTVER=32.01" : "PROTVER=18.00";
            memcpy(&payload[40], protocol, strlen(protocol));
            reply(UBX_CLASS_MON, UBX_ID_MON_VER, payload);
        } else if (packet.msg_class != UBX_CLASS_CFG) {
            acknowledge(packet, false);
        } else if (database && packet.msg_id == UBX_ID_CFG_VALGET) {
            std::vector<uint8_t> payload = { 0x01, packet.payload[1], 0, 0 };
            for (size_t offset = 4; offset + 4 <= packet.length; offset += 4) {
                const uint32_t key = read_u32(&packet.payload[offset]);
                payload.insert(payload.end(), &packet.payload[offset], &packet.payload[offset + 4]);
                payload.push_back(values.at(key));
            }
            reply(UBX_CLASS_CFG, UBX_ID_CFG_VALGET, payload);
            acknowledge(packet, true);
        } else if (database && packet.msg_id == UBX_ID_CFG_VALSET) {
            if (!reject_configuration) {
                valset_layers = packet.payload[1];
                for (size_t offset = 4; offset + 5 <= packet.length; offset += 5) {
                    values[read_u32(&packet.payload[offset])] = packet.payload[offset + 4];
                }
            }
            acknowledge(packet, !reject_configuration);
        } else if (!database && packet.msg_id == UBX_ID_CFG_MSG && packet.length == 2) {
            const auto& port_rates = rates.at(packet.payload[1]);
            std::vector<uint8_t> payload = { packet.payload[0], packet.payload[1] };
            payload.insert(payload.end(), port_rates.begin(), port_rates.end());
            reply(UBX_CLASS_CFG, UBX_ID_CFG_MSG, payload);
            acknowledge(packet, true);
        } else if (!database && packet.msg_id == UBX_ID_CFG_MSG && packet.length == 3) {
            if (!reject_configuration) {
                rates.at(packet.payload[1])[1] = packet.payload[2];
            }
            acknowledge(packet, !reject_configuration);
        } else if (!database && packet.msg_id == UBX_ID_CFG_INF && packet.length == 1) {
            std::vector<uint8_t> payload = { 1, 0, 0, 0 };
            payload.insert(payload.end(), information_masks.begin(), information_masks.end());
            reply(UBX_CLASS_CFG, UBX_ID_CFG_INF, payload);
            acknowledge(packet, true);
        } else if (!database && packet.msg_id == UBX_ID_CFG_INF && packet.length == 10) {
            memcpy(information_masks.data(), &packet.payload[4], 6);
            acknowledge(packet, true);
        } else if (!database && packet.msg_id == UBX_ID_CFG_PRT && packet.length == 1 && packet.payload[0] == 1) {
            reply(UBX_CLASS_CFG, UBX_ID_CFG_PRT, std::vector<uint8_t>(uart1.begin(), uart1.end()));
            acknowledge(packet, true);
        } else if (!database && packet.msg_id == UBX_ID_CFG_PRT && packet.length == 20 && packet.payload[0] == 1) {
            memcpy(uart1.data(), packet.payload, uart1.size());
            if (!drop_port_acknowledgement) {
                acknowledge(packet, true);
            }
        } else if (!database && packet.msg_id == UBX_ID_CFG_CFG) {
            saves++;
            save_mask = packet.payload[4];
            acknowledge(packet, true);
        } else {
            acknowledge(packet, false);
        }
    }
};

PrepareResult prepare(FakeReceiver& receiver, GpsModel configured_model, ReceiverState& state) {
    UbxParser parser;
    return receiver_prepare(receiver, parser, configured_model, state);
}

} // namespace

TEST_CASE("receiver_prepare does nothing when the receiver is configured") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    ReceiverState state { GPS_MODEL_UBLOX10, true };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK_EQ(receiver.bytes_written, 0);
    CHECK_EQ(receiver.time_ms, 0);
    CHECK(state.configured);
}

TEST_CASE("receiver_prepare configures a u-blox 10 once and then only checks it") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX10);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALGET), 1);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALSET), 1);
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 0);
    CHECK_EQ(receiver.valset_layers, 0x03);
    CHECK_EQ(receiver.values.at(0x209100ca), 0);
    CHECK_EQ(receiver.values.at(0x209100b1), 0);
    CHECK_EQ(receiver.values.at(0x20920007), 0);
    CHECK_EQ(receiver.values.at(0x209100bb), 1);

    // The ESP32 restarted, the receiver kept its configuration
    receiver.received.clear();
    state = { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALGET), 1);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALSET), 0);
}

TEST_CASE("receiver_prepare configures a u-blox 8 with messages and saves it") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX8, state), PrepareResult::Ready);
    CHECK(state.configured);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK_EQ(receiver.rates.at(0x01)[1], 0);
    CHECK_EQ(receiver.rates.at(0x05)[1], 0);
    CHECK_EQ(receiver.rates.at(0x00)[1], 1);
    CHECK_EQ(receiver.information_masks[1], 0);
    CHECK_EQ(receiver.information_masks[3], 0x07);
    CHECK_EQ(receiver.saves, 1);

    receiver.received.clear();
    state = { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX8, state), PrepareResult::Ready);
    CHECK(state.configured);
    CHECK_EQ(receiver.saves, 1);
}

TEST_CASE("receiver_prepare uses other known models without configuration") {
    auto receiver = FakeReceiver::nmea();
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_MTK, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_MTK);
    CHECK(state.configured);
    CHECK_EQ(receiver.bytes_written, 0);
}

TEST_CASE("receiver_prepare detects a u-blox receiver") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 1);
    CHECK_EQ(receiver.saves, 1);
}

TEST_CASE("receiver_prepare uses a receiver that doesn't speak UBX as plain NMEA") {
    auto receiver = FakeReceiver::nmea();
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UNKNOWN);
    CHECK(state.configured);
}

TEST_CASE("receiver_prepare detects again when the check of a known model gets no response") {
    auto receiver = FakeReceiver::nmea();
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UNKNOWN);
    CHECK(state.configured);
}

TEST_CASE("receiver_prepare detects again when a cached model was swapped") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UBLOX10, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 1);
    CHECK_EQ(receiver.saves, 1);
}

TEST_CASE("receiver_prepare prefers the cached model over the configured model") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UBLOX8, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 0);
}

TEST_CASE("receiver_prepare streams a u-blox receiver that rejects the configuration without the configured flag") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    receiver.reject_configuration = true;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX10);
    CHECK_FALSE(state.configured);
}

TEST_CASE("receiver_prepare stops detecting when it's cancelled") {
    auto receiver = FakeReceiver();
    receiver.cancel_at_ms = 10000;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Cancelled);
    CHECK_LE(receiver.time_ms, 10100);
    CHECK_FALSE(state.configured);
}

TEST_CASE("receiver_prepare stops checking when it's cancelled") {
    auto receiver = FakeReceiver();
    receiver.cancel_at_ms = 300;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX10, state), PrepareResult::Cancelled);
    CHECK_LE(receiver.time_ms, 400);
}

TEST_CASE("receiver_prepare reuses the configuration of an auto-detected receiver that answers as the same model") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UBLOX8, true };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 1);
    CHECK_EQ(receiver.received.size(), 1);
}

TEST_CASE("receiver_prepare reuses the configuration of an auto-detected plain NMEA receiver") {
    auto receiver = FakeReceiver::nmea();
    ReceiverState state { GPS_MODEL_UNKNOWN, true };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UNKNOWN);
    CHECK(state.configured);
}

TEST_CASE("receiver_prepare detects and configures an auto-detected receiver that was swapped") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    ReceiverState state { GPS_MODEL_UBLOX8, true };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX10);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALSET), 1);
    CHECK_EQ(receiver.values.at(0x209100ca), 0);

    // A plain NMEA receiver that replaced a u-blox one
    auto nmea = FakeReceiver::nmea();
    CHECK_EQ(prepare(nmea, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UNKNOWN);
    CHECK(state.configured);

    // A u-blox receiver that replaced a plain NMEA one
    auto ublox = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    CHECK_EQ(prepare(ublox, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX8);
    CHECK(state.configured);
    CHECK_EQ(ublox.saves, 1);
}

TEST_CASE("receiver_prepare identifies a u-blox receiver that doesn't output NMEA") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    receiver.values[0x10740002] = 0;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX10);
    CHECK(state.configured);
}

TEST_CASE("receiver_prepare enables NMEA output of a u-blox 10 whose messages are configured") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX10);
    receiver.configure_messages_without_nmea_output();
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UNKNOWN, state), PrepareResult::Ready);
    CHECK_EQ(state.model, GPS_MODEL_UBLOX10);
    CHECK(state.configured);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_VALSET), 1);
    CHECK_EQ(receiver.values.at(0x10740002), 1);
    CHECK(receiver.outputs_nmea());
}

TEST_CASE("receiver_prepare enables NMEA output of a u-blox 8 whose messages are configured") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    receiver.configure_messages_without_nmea_output();
    const auto before = receiver.uart1;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX8, state), PrepareResult::Ready);
    CHECK(state.configured);
    CHECK(receiver.outputs_nmea());
    // Only the NMEA output bit changed, so the baud rate and the rest of the port stay the same
    auto expected = before;
    expected[14] |= 0x02;
    CHECK_EQ(receiver.uart1, expected);
    CHECK_EQ(receiver.saves, 1);
    CHECK_EQ(receiver.save_mask, 0x07);
}

TEST_CASE("receiver_prepare verifies the port configuration when its acknowledgement is lost") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    receiver.configure_messages_without_nmea_output();
    receiver.drop_port_acknowledgement = true;
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX8, state), PrepareResult::Ready);
    CHECK(state.configured);
    CHECK(receiver.outputs_nmea());
    CHECK_EQ(receiver.count(UBX_CLASS_MON, UBX_ID_MON_VER), 0);
}

TEST_CASE("receiver_prepare doesn't save the port configuration of a u-blox 8 that outputs NMEA") {
    auto receiver = FakeReceiver::ublox(GPS_MODEL_UBLOX8);
    ReceiverState state { GPS_MODEL_UNKNOWN, false };
    CHECK_EQ(prepare(receiver, GPS_MODEL_UBLOX8, state), PrepareResult::Ready);
    CHECK_EQ(receiver.save_mask, 0x06);
    CHECK_EQ(receiver.count(UBX_CLASS_CFG, UBX_ID_CFG_PRT), 2);
}
