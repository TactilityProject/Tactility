#include "doctest.h"

#include <tactility/drivers/ble_midi_packet.h>

#include <vector>

namespace {

using Packets = std::vector<std::vector<uint8_t>>;

// 0x1234 ms: the high 6 bits of the 13 are 0x24, the low 7 bits 0x34
constexpr uint32_t TIMESTAMP = 0x1234;
constexpr uint8_t HEADER = 0xA4;
constexpr uint8_t TIME = 0xB4;

Packets encode(const std::vector<uint8_t>& data, size_t packet_size) {
    Packets packets;
    CHECK_EQ(ble_midi_encode(data.data(), data.size(), packet_size, TIMESTAMP, [](void* context, const uint8_t* packet, size_t length) -> error_t {
        static_cast<Packets*>(context)->emplace_back(packet, packet + length);
        return ERROR_NONE;
    }, &packets), ERROR_NONE);
    return packets;
}

struct Received {
    EventSubscription* messages = nullptr;
    EventSubscription* sysex = nullptr;
    MidiParser parser {};

    Received() {
        REQUIRE_EQ(event_subscribe_queue(midi_event_channel(), nullptr, nullptr, 16, &messages), ERROR_NONE);
        REQUIRE_EQ(event_subscribe_queue(midi_sysex_event_channel(), nullptr, nullptr, 16, &sysex), ERROR_NONE);
    }
    ~Received() {
        event_unsubscribe(messages);
        event_unsubscribe(sysex);
    }

    void receive(const std::vector<uint8_t>& packet) {
        ble_midi_receive(&parser, nullptr, packet.data(), packet.size());
    }

    Packets takeMessages() {
        Packets result;
        MidiEvent event {};
        while (event_poll(messages, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            result.push_back({ event.status, event.data1, event.data2 });
        }
        return result;
    }

    std::vector<uint8_t> takeSysex() {
        std::vector<uint8_t> result;
        MidiSysexEvent event {};
        while (event_poll(sysex, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            result.insert(result.end(), event.data, event.data + event.length);
        }
        return result;
    }
};

} // namespace

TEST_CASE("BLE MIDI packets have a timestamp before every status byte") {
    CHECK_EQ(encode({ 0x90, 60, 100, 0xC1, 5, 0xF8 }, 20), Packets { { HEADER, TIME, 0x90, 60, 100, TIME, 0xC1, 5, TIME, 0xF8 } });
    CHECK_EQ(encode({ 0xF0, 1, 2, 0xF7 }, 20), Packets { { HEADER, TIME, 0xF0, 1, 2, TIME, 0xF7 } });
}

TEST_CASE("BLE MIDI messages are split over packets") {
    // A message that doesn't fit goes in the next packet
    CHECK_EQ(encode({ 0x90, 60, 100, 0x90, 62, 101 }, 8), Packets { { HEADER, TIME, 0x90, 60, 100 }, { HEADER, TIME, 0x90, 62, 101 } });
    // SysEx continues without a timestamp
    CHECK_EQ(encode({ 0xF0, 1, 2, 3, 4, 5, 0xF7 }, 5), Packets { { HEADER, TIME, 0xF0, 1, 2 }, { HEADER, 3, 4, 5 }, { HEADER, TIME, 0xF7 } });

    const uint8_t data[] = { 0xF8 };
    CHECK_EQ(ble_midi_encode(data, 1, 4, 0, [](void*, const uint8_t*, size_t) -> error_t { return ERROR_NONE; }, nullptr), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("BLE MIDI encoding reports an incomplete message") {
    const auto writer = [](void* context, const uint8_t*, size_t length) -> error_t {
        *static_cast<size_t*>(context) += length;
        return ERROR_NONE;
    };
    size_t written = 0;
    const uint8_t data[] = { 0x90, 60, 100, 0x90, 62 };
    CHECK_EQ(ble_midi_encode(data, sizeof(data), 20, 0, writer, &written), ERROR_INVALID_ARGUMENT);
    // The header, a timestamp and the first message
    CHECK_EQ(written, 5);
}

TEST_CASE("A failed packet ends BLE MIDI encoding") {
    int count = 0;
    const uint8_t data[] = { 0x90, 60, 100, 0x90, 62, 101 };
    CHECK_EQ(ble_midi_encode(data, sizeof(data), 5, 0, [](void* context, const uint8_t*, size_t) -> error_t {
        (*static_cast<int*>(context))++;
        return ERROR_TIMEOUT;
    }, &count), ERROR_TIMEOUT);
    CHECK_EQ(count, 1);
}

TEST_CASE("Received BLE MIDI packets become events") {
    Received received;

    SUBCASE("several messages, running status and a timestamp that looks like a status byte") {
        received.receive({ 0x80, 0xF0, 0x90, 60, 100, 62, 101, 0xF8, 0xB0, 7, 127 });
        CHECK_EQ(received.takeMessages(), Packets { { 0x90, 60, 100 }, { 0x90, 62, 101 }, { 0xB0, 7, 127 } });
    }

    SUBCASE("a timestamp before running status") {
        received.receive({ 0x80, 0x81, 0x90, 60, 100, 0x82, 62, 101 });
        CHECK_EQ(received.takeMessages(), Packets { { 0x90, 60, 100 }, { 0x90, 62, 101 } });
    }

    SUBCASE("SysEx over packets, with a real-time message inside") {
        received.receive({ 0x80, 0x81, 0xF0, 1, 2 });
        received.receive({ 0x80, 3, 0x82, 0xF8, 4 });
        received.receive({ 0x80, 0x83, 0xF7 });
        CHECK_EQ(received.takeSysex(), std::vector<uint8_t> { 0xF0, 1, 2, 3, 4, 0xF7 });
        CHECK_EQ(received.takeMessages(), Packets { { 0xF8, 0, 0 } });
    }

    SUBCASE("packets without a header are ignored") {
        received.receive({});
        received.receive({ 0x00, 0x80, 0x90, 60, 100 });
        CHECK(received.takeMessages().empty());
    }

    SUBCASE("what was encoded") {
        std::vector<uint8_t> message(300, 5);
        message.front() = 0xF0;
        message.back() = 0xF7;
        for (const size_t packet_size : { 5, 20, 128, 500 }) {
            for (const auto& packet : encode(message, packet_size)) {
                CHECK_LE(packet.size(), packet_size);
                received.receive(packet);
            }
            CHECK_EQ(received.takeSysex(), message);
        }
    }
}
