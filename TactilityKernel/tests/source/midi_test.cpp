#include "doctest.h"

#include <tactility/drivers/midi.h>

#include <vector>

namespace {

struct Sysex {
    uint8_t flags;
    std::vector<uint8_t> data;
};

struct Parsed {
    MidiParser parser {};
    std::vector<std::vector<uint8_t>> messages;
    std::vector<Sysex> sysex;

    bool feed(const std::vector<uint8_t>& data) {
        const MidiParserCallbacks callbacks = {
            .on_message = [](void* context, uint8_t status, uint8_t data1, uint8_t data2) {
                static_cast<Parsed*>(context)->messages.push_back({ status, data1, data2 });
            },
            .on_sysex = [](void* context, uint8_t flags, const uint8_t* data, size_t length) {
                static_cast<Parsed*>(context)->sysex.push_back({ flags, { data, data + length } });
            },
        };
        return midi_parser_feed(&parser, data.data(), data.size(), &callbacks, this);
    }
};

using Messages = std::vector<std::vector<uint8_t>>;

} // namespace

TEST_CASE("The MIDI parser splits a stream into messages") {
    Parsed parsed;

    SUBCASE("messages have 0 to 2 data bytes") {
        CHECK(parsed.feed({ 0x90, 60, 100, 0xC3, 7, 0xD0, 9, 0xF1, 1, 0xF2, 2, 3, 0xF6 }));
        CHECK_EQ(parsed.messages, Messages { { 0x90, 60, 100 }, { 0xC3, 7, 0 }, { 0xD0, 9, 0 }, { 0xF1, 1, 0 }, { 0xF2, 2, 3 }, { 0xF6, 0, 0 } });
        CHECK(midi_parser_is_idle(&parsed.parser));
    }

    SUBCASE("a message can arrive in parts") {
        CHECK(parsed.feed({ 0x90 }));
        CHECK_FALSE(midi_parser_is_idle(&parsed.parser));
        CHECK(parsed.feed({ 60 }));
        CHECK(parsed.messages.empty());
        CHECK(parsed.feed({ 100 }));
        CHECK_EQ(parsed.messages, Messages { { 0x90, 60, 100 } });
    }

    SUBCASE("running status repeats the status of a channel message") {
        CHECK(parsed.feed({ 0x90, 60, 100, 62, 101 }));
        CHECK_EQ(parsed.messages, Messages { { 0x90, 60, 100 }, { 0x90, 62, 101 } });
        CHECK(midi_parser_is_idle(&parsed.parser));
        parsed.feed({ 64 });
        CHECK_FALSE(midi_parser_is_idle(&parsed.parser));
    }

    SUBCASE("a system common message ends running status") {
        CHECK_FALSE(parsed.feed({ 0x90, 60, 100, 0xF6, 62, 101 }));
        CHECK_EQ(parsed.messages, Messages { { 0x90, 60, 100 }, { 0xF6, 0, 0 } });
    }

    SUBCASE("real-time messages can be inside other messages") {
        CHECK(parsed.feed({ 0x90, 0xF8, 60, 0xFA, 100, 62, 0xF8, 101 }));
        CHECK_EQ(parsed.messages, Messages { { 0xF8, 0, 0 }, { 0xFA, 0, 0 }, { 0x90, 60, 100 }, { 0xF8, 0, 0 }, { 0x90, 62, 101 } });
    }

    SUBCASE("bytes without a message are ignored") {
        CHECK_FALSE(parsed.feed({ 60, 0xF4, 1, 0xF7, 0xF9, 0xFD }));
        CHECK(parsed.messages.empty());
        CHECK(midi_parser_is_idle(&parsed.parser));
    }

    SUBCASE("a new status aborts a message") {
        CHECK_FALSE(parsed.feed({ 0x90, 60, 0x80, 61, 0 }));
        CHECK_EQ(parsed.messages, Messages { { 0x80, 61, 0 } });
    }
}

TEST_CASE("The MIDI parser splits SysEx messages into chunks") {
    Parsed parsed;

    SUBCASE("a short message is one chunk") {
        CHECK(parsed.feed({ 0xF0, 1, 0xF8, 2, 0xF7 }));
        REQUIRE_EQ(parsed.sysex.size(), 1);
        CHECK_EQ(parsed.sysex[0].flags, MIDI_SYSEX_FLAG_FIRST | MIDI_SYSEX_FLAG_LAST);
        CHECK_EQ(parsed.sysex[0].data, std::vector<uint8_t> { 0xF0, 1, 2, 0xF7 });
        CHECK_EQ(parsed.messages, Messages { { 0xF8, 0, 0 } });
    }

    SUBCASE("a long message has a first, middle and last chunk") {
        std::vector<uint8_t> message(2 * MIDI_SYSEX_CHUNK_SIZE + 1, 5);
        message.front() = 0xF0;
        message.back() = 0xF7;
        CHECK(parsed.feed(message));
        REQUIRE_EQ(parsed.sysex.size(), 3);
        CHECK_EQ(parsed.sysex[0].flags, MIDI_SYSEX_FLAG_FIRST);
        CHECK_EQ(parsed.sysex[1].flags, 0);
        CHECK_EQ(parsed.sysex[2].flags, MIDI_SYSEX_FLAG_LAST);
        std::vector<uint8_t> joined;
        for (const auto& chunk : parsed.sysex) {
            joined.insert(joined.end(), chunk.data.begin(), chunk.data.end());
        }
        CHECK_EQ(joined, message);
        CHECK(midi_parser_is_idle(&parsed.parser));
    }

    SUBCASE("the end can fill a chunk") {
        std::vector<uint8_t> message(MIDI_SYSEX_CHUNK_SIZE, 5);
        message.front() = 0xF0;
        message.back() = 0xF7;
        CHECK(parsed.feed(message));
        REQUIRE_EQ(parsed.sysex.size(), 1);
        CHECK_EQ(parsed.sysex[0].flags, MIDI_SYSEX_FLAG_FIRST | MIDI_SYSEX_FLAG_LAST);
    }

    SUBCASE("another status aborts it") {
        CHECK_FALSE(parsed.feed({ 0xF0, 1, 2, 0x90, 60, 100 }));
        CHECK(parsed.sysex.empty());
        CHECK_EQ(parsed.messages, Messages { { 0x90, 60, 100 } });
    }
}

TEST_CASE("MIDI events leave out Active Sensing") {
    EventSubscription* subscription = nullptr;
    REQUIRE_EQ(event_subscribe_queue(midi_event_channel(), nullptr, nullptr, 4, &subscription), ERROR_NONE);
    MidiParser parser {};
    const uint8_t data[] = { 0xFE, 0xB1, 7, 127 };
    midi_parser_receive(&parser, nullptr, 3, data, sizeof(data));

    MidiEvent event {};
    REQUIRE_EQ(event_poll(subscription, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.cable, 3);
    CHECK_EQ(event.status, 0xB1);
    CHECK_EQ(event.data1, 7);
    CHECK_EQ(event.data2, 127);
    CHECK_EQ(event_poll(subscription, nullptr, &event, sizeof(event), nullptr), ERROR_TIMEOUT);
    event_unsubscribe(subscription);
}
