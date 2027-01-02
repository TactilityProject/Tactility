#include "doctest.h"

#include <mesh_meshtastic/meshtastic_backend.h>
#include <mesh_meshtastic/meshtastic_protocol.h>

#include <mesh/mesh.h>
#include <mesh/mesh_service.h>
#include <mesh/mesh_settings.h>

#include <service/manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/radio.h>
#include <tactility/paths.h>

#include <mock/mock_radio.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace {

/** Releases what a test acquired in reverse order, also when a REQUIRE ends the test early */
class Teardown {
    std::vector<std::function<void()>> steps;

public:
    Teardown() = default;
    Teardown(const Teardown&) = delete;
    Teardown& operator=(const Teardown&) = delete;
    ~Teardown() {
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            (*step)();
        }
    }
    void add(std::function<void()> step) { steps.push_back(std::move(step)); }
};

bool waitFor(const std::function<bool()>& condition, int steps = 300) {
    for (int i = 0; i < steps; i++) {
        if (condition()) {
            return true;
        }
        delay_millis(10);
    }
    return false;
}

/** A packet of another node on the default channel */
void sendData(Device* radio, uint32_t from, uint32_t id, const meshtastic_Data& data, const char* channel = "LongFast", uint32_t to = MESHTASTIC_BROADCAST, bool wantAck = false, uint8_t hopLimit = 0) {
    const uint8_t psk = 1;
    MeshtasticChannelKey key {};
    REQUIRE(meshtastic_expand_psk(&psk, 1, &key));
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Data_fields, &data, plaintext, sizeof(plaintext), &length));
    MeshtasticHeader header;
    header.to = to;
    header.from = from;
    header.id = id;
    header.wantAck = wantAck;
    header.hopLimit = hopLimit;
    header.channelHash = meshtastic_channel_hash(channel, key);
    uint8_t frame[MESHTASTIC_HEADER_SIZE + MESHTASTIC_MAX_PAYLOAD_SIZE];
    meshtastic_write_header(header, frame);
    REQUIRE(meshtastic_crypt(key, id, from, plaintext, frame + MESHTASTIC_HEADER_SIZE, length));
    REQUIRE_EQ(radio_transmit(radio, frame, MESHTASTIC_HEADER_SIZE + length, nullptr), ERROR_NONE);
}

void sendNodeInfo(Device* radio, uint32_t from, uint32_t id, const meshtastic_User& user, const char* channel = "LongFast") {
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_NODEINFO_APP;
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_User_fields, &user, data.payload.bytes, sizeof(data.payload.bytes), &length));
    data.payload.size = static_cast<pb_size_t>(length);
    sendData(radio, from, id, data, channel);
}

void sendText(Device* radio, uint32_t from, uint32_t id, const char* text) {
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    data.payload.size = static_cast<pb_size_t>(strlen(text));
    memcpy(data.payload.bytes, text, data.payload.size);
    sendData(radio, from, id, data);
}

/** The sender name of the newest message */
std::string getNewestSender() {
    MeshMessage history[1];
    size_t count = 0;
    if (mesh_history_get(0, history, 1, &count) != ERROR_NONE || count == 0) {
        return "";
    }
    return history[0].sender_name;
}

Device local;
Device remote;
TaskEventGroup group {};
EventSubscription* remoteRx = nullptr;
RadioRxEvent event;

/** Starts the backend on the local radio, and tunes the remote radio of another node to it */
void startMesh(Teardown& teardown, size_t preset, RadioRegion region = RADIO_REGION_EU_868) {
    // The override keeps the pointer
    static char dataPath[64];
    strcpy(dataPath, "/tmp/meshtastic_backend_test_XXXXXX");
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);
    teardown.add([] {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(dataPath);
    });

    local = { .name = "radio_local", .config = nullptr, .parent = nullptr };
    remote = { .name = "radio_remote", .config = nullptr, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&local, "mock,radio"), ERROR_NONE);
    teardown.add([] {
        device_remove(&local);
        device_destruct(&local);
    });
    REQUIRE_EQ(device_construct_add(&remote, "mock,radio"), ERROR_NONE);
    teardown.add([] {
        device_remove(&remote);
        device_destruct(&remote);
    });
    REQUIRE_EQ(device_start(&local), ERROR_NONE);
    teardown.add([] { device_stop(&local); });
    // The weakest signal has the shortest contention window: a rebroadcast waits at most 7 slots of 20 ms
    mock_radio_set_rx_snr(&local, -20.0f);
    REQUIRE_EQ(device_start(&remote), ERROR_NONE);
    teardown.add([] { device_stop(&remote); });

    REQUIRE_EQ(mesh_backend_register(&meshtastic_backend_api), ERROR_NONE);
    teardown.add([] { CHECK_EQ(mesh_backend_unregister(&meshtastic_backend_api), ERROR_NONE); });
    REQUIRE_EQ(service_manager_add(&mesh_service_manifest, false), ERROR_NONE);
    teardown.add([] { CHECK_EQ(service_manager_remove(MESH_SERVICE_ID), ERROR_NONE); });
    REQUIRE_EQ(radio_set_region(&local, region), ERROR_NONE);
    teardown.add([] { radio_set_region(&local, RADIO_REGION_UNSET); });
    REQUIRE_EQ(mesh_set_preset("meshtastic", meshtastic_backend_api.presets[preset]), ERROR_NONE);
    REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    teardown.add([] { service_manager_stop(MESH_SERVICE_ID); });
    REQUIRE_EQ(mesh_set_backend("meshtastic"), ERROR_NONE);
    REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

    // Tune the other node's radio like the backend
    MeshRadioProfile profile;
    REQUIRE_EQ(meshtastic_backend_api.get_radio_profile(nullptr, region, RADIO_MODULATION_LORA, preset, &profile), ERROR_NONE);
    REQUIRE_EQ(radio_set_modulation(&remote, profile.modulation), ERROR_NONE);
    radio_set_parameter(&remote, RADIO_PARAMETER_FREQUENCY, profile.frequency);
    radio_set_parameter(&remote, RADIO_PARAMETER_BANDWIDTH, profile.bandwidth);
    radio_set_parameter(&remote, RADIO_PARAMETER_SPREADING_FACTOR, profile.spreading_factor);
    radio_set_parameter(&remote, RADIO_PARAMETER_SYNC_WORD, profile.sync_word);
    REQUIRE_EQ(radio_set_enabled(&remote, true), ERROR_NONE);
    teardown.add([] { radio_set_enabled(&remote, false); });

    task_event_group_construct(&group);
    teardown.add([] { task_event_group_destruct(&group); });
    REQUIRE_EQ(event_subscribe_queue(radio_rx_event_channel(), &remote, &group, RADIO_RX_EVENT_QUEUE_CAPACITY, &remoteRx), ERROR_NONE);
    teardown.add([] { CHECK_EQ(event_unsubscribe(remoteRx), ERROR_NONE); });
    // The backend announces itself after the start
    delay_millis(300);
    while (event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {}
}

TEST_CASE("Meshtastic refuses a UA_433 primary slot outside the band") {
    size_t longFast = 0;
    while (meshtastic_backend_api.presets[longFast] != nullptr && strcmp(meshtastic_backend_api.presets[longFast], "LongFast") != 0) {
        longFast++;
    }
    REQUIRE(meshtastic_backend_api.presets[longFast] != nullptr);

    Teardown teardown;
    startMesh(teardown, longFast, RADIO_REGION_UA_433);

    const RadioRegionBand* bands = nullptr;
    REQUIRE_EQ(radio_get_region_bands(RADIO_REGION_UA_433, &bands), 1);
    MeshRadioProfile profile {};
    REQUIRE_EQ(meshtastic_backend_api.get_radio_profile(nullptr, RADIO_REGION_UA_433, RADIO_MODULATION_LORA, longFast, &profile), ERROR_NONE);
    CHECK(profile.frequency - profile.bandwidth / 2 >= bands[0].frequency_min);
    CHECK(profile.frequency + profile.bandwidth / 2 <= bands[0].frequency_max);

    const int32_t channelCount = (bands[0].frequency_max - bands[0].frequency_min + profile.bandwidth / 2) / profile.bandwidth;
    const int32_t lastSlotFrequency = bands[0].frequency_min + profile.bandwidth / 2 + (channelCount - 1) * profile.bandwidth;
    const int32_t customFrequency = meshtastic_channel_frequency("d", bands[0].frequency_min, bands[0].frequency_max, profile.bandwidth);
    CHECK_EQ(customFrequency, lastSlotFrequency);
    CHECK(customFrequency - profile.bandwidth / 2 >= bands[0].frequency_min);
    CHECK(customFrequency + profile.bandwidth / 2 > bands[0].frequency_max);

    constexpr uint8_t PRIMARY_CHANNEL_INDEX = 0;
    constexpr uint8_t DEFAULT_PSK_INDEX = 1;
    MeshChannel channel {};
    channel.index = PRIMARY_CHANNEL_INDEX;
    strcpy(channel.name, "d");
    channel.key[0] = DEFAULT_PSK_INDEX;
    channel.key_length = sizeof(DEFAULT_PSK_INDEX);
    REQUIRE_EQ(mesh_set_channel(&channel), ERROR_NONE);

    REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
    REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ERROR; }));
}

// region Direct messages

/** The preset with the shortest timeouts that EU_868 allows */
constexpr size_t SHORT_FAST = 5;
constexpr uint32_t PEER = 0x0A0B0C0D;
constexpr MeshAddress PEER_ADDRESS = { .length = 4, .bytes = { 0x0D, 0x0C, 0x0B, 0x0A } };

/** Waits for the next packet to @a to that the remote radio hears */
bool receivePacket(uint32_t to, MeshtasticHeader& header, int steps = 300) {
    return waitFor([&] {
        while (event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            if (meshtastic_read_header(event.data, event.length, &header) && header.to == to) {
                return true;
            }
        }
        return false;
    }, steps);
}

/** Decodes the packet in event with the default key of the ShortFast channel */
bool decodeChannelPacket(const MeshtasticHeader& header, meshtastic_Data& data) {
    const uint8_t psk = 1;
    MeshtasticChannelKey key {};
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    const size_t length = event.length - MESHTASTIC_HEADER_SIZE;
    data = meshtastic_Data_init_zero;
    return meshtastic_expand_psk(&psk, 1, &key) && header.channelHash == meshtastic_channel_hash("ShortFast", key) &&
        meshtastic_crypt(key, header.id, header.from, event.data + MESHTASTIC_HEADER_SIZE, plaintext, length) &&
        meshtastic_decode(meshtastic_Data_fields, plaintext, length, &data);
}

/** The text of the packet in event when it is encrypted with the public key of the peer, or else an empty string */
std::string decodePkiText(const MeshtasticHeader& header, const MeshtasticKeyPair& peerKeys, const uint8_t* senderKey) {
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    const size_t length = event.length - MESHTASTIC_HEADER_SIZE;
    meshtastic_Data data = meshtastic_Data_init_zero;
    if (header.channelHash != 0 || !meshtastic_pki_decrypt(peerKeys.privateKey, senderKey, header.id, header.from, event.data + MESHTASTIC_HEADER_SIZE, length, plaintext) ||
        !meshtastic_decode(meshtastic_Data_fields, plaintext, length - MESHTASTIC_PKI_OVERHEAD, &data) || data.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP) {
        return "";
    }
    return std::string(reinterpret_cast<const char*>(data.payload.bytes), data.payload.size);
}

/** An acknowledgement of the peer */
void sendAck(uint32_t to, uint32_t id, uint32_t requestId, bool wantAck = false, uint32_t from = PEER) {
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_ROUTING_APP;
    data.request_id = requestId;
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Routing_fields, &routing, data.payload.bytes, sizeof(data.payload.bytes), &length));
    data.payload.size = static_cast<pb_size_t>(length);
    sendData(&remote, from, id, data, "ShortFast", to, wantAck, wantAck ? MESHTASTIC_DEFAULT_HOP_LIMIT : 0);
}

/** Waits until the node acknowledges a packet of the peer */
bool receiveAck(uint32_t requestId, MeshtasticHeader& header, int steps = 300) {
    meshtastic_Data data;
    return receivePacket(PEER, header, steps) && decodeChannelPacket(header, data) && data.portnum == meshtastic_PortNum_ROUTING_APP && data.request_id == requestId;
}

MeshDeliveryState getDelivery(uint32_t seq) {
    MeshMessage message {};
    CHECK_EQ(mesh_message_get(seq, &message), ERROR_NONE);
    return message.delivery;
}

// endregion

} // namespace

TEST_CASE("the Meshtastic backend sends packets of other nodes on with one hop less") {
    Teardown teardown;
    startMesh(teardown, 0);

    // A broadcast of another node, which this node doesn't have to be able to read
    MeshtasticHeader header;
    header.to = MESHTASTIC_BROADCAST;
    header.from = 0x11223344;
    header.id = 0x55667788;
    header.hopLimit = 3;
    header.hopStart = 3;
    header.channelHash = 0x08;
    uint8_t frame[MESHTASTIC_HEADER_SIZE + 8];
    meshtastic_write_header(header, frame);
    memset(frame + MESHTASTIC_HEADER_SIZE, 0xA5, 8);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);

    MeshtasticHeader rebroadcast;
    REQUIRE(waitFor([&] {
        return event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE && meshtastic_read_header(event.data, event.length, &rebroadcast) && rebroadcast.id == header.id;
    }));
    CHECK_EQ(rebroadcast.from, header.from);
    CHECK_EQ(rebroadcast.hopLimit, 2);
    CHECK_EQ(rebroadcast.hopStart, 3);
    CHECK_EQ(event.length, sizeof(frame));
    CHECK_EQ(memcmp(event.data + MESHTASTIC_HEADER_SIZE, frame + MESHTASTIC_HEADER_SIZE, 8), 0);

    // A packet that is routed through this node is sent on for every node, as this node doesn't know the next one
    const uint8_t ownRelayNode = rebroadcast.relayNode;
    header.to = 0x99887766;
    header.id = 0x5566778B;
    header.nextHop = ownRelayNode;
    meshtastic_write_header(header, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);
    REQUIRE(waitFor([&] {
        return event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE && meshtastic_read_header(event.data, event.length, &rebroadcast) && rebroadcast.id == header.id;
    }));
    CHECK_EQ(rebroadcast.nextHop, 0);
    CHECK_EQ(rebroadcast.relayNode, ownRelayNode);
    header.to = MESHTASTIC_BROADCAST;
    header.nextHop = 0;

    // A packet without hops left, or that was heard before, isn't sent on
    header.id = 0x55667789;
    header.hopLimit = 0;
    meshtastic_write_header(header, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);
    header.id = 0x55667788;
    header.hopLimit = 3;
    meshtastic_write_header(header, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);
    CHECK_FALSE(waitFor([&] { return event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE && event.length == sizeof(frame); }, 50));

    // A rebroadcast that waits in the transmit queue for a busy channel is dropped when another node sends the packet on
    mock_radio_set_busy_for(&local, 10000);
    header.id = 0x5566778A;
    header.hopLimit = 3;
    meshtastic_write_header(header, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);
    REQUIRE(waitFor([] {
        MeshInfo info;
        return mesh_get_info(&info) == ERROR_NONE && info.tx_queue_length > 0;
    }));
    MeshtasticHeader forwarded = header;
    forwarded.hopLimit = 2;
    forwarded.relayNode = 0x99;
    meshtastic_write_header(forwarded, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, sizeof(frame), nullptr), ERROR_NONE);
    CHECK(waitFor([] {
        MeshInfo info;
        return mesh_get_info(&info) == ERROR_NONE && info.tx_queue_length == 0;
    }));
    mock_radio_set_busy_for(&local, 0);
    CHECK_FALSE(waitFor([&] {
        return event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE && meshtastic_read_header(event.data, event.length, &rebroadcast) && rebroadcast.id == header.id;
    }, 50));

    // A channel message of this node that another node sends on was heard by the mesh
    uint32_t seq = 0;
    REQUIRE_EQ(mesh_send_text(nullptr, 0, "hello mesh", &seq), ERROR_NONE);
    MeshtasticHeader sent;
    REQUIRE(waitFor([&] {
        return event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE && meshtastic_read_header(event.data, event.length, &sent) && sent.to == MESHTASTIC_BROADCAST;
    }, 600));
    sent.hopLimit--;
    sent.relayNode = 0x44;
    uint8_t relayed[MESHTASTIC_HEADER_SIZE + MESHTASTIC_MAX_PAYLOAD_SIZE];
    memcpy(relayed, event.data, event.length);
    meshtastic_write_header(sent, relayed);
    REQUIRE_EQ(radio_transmit(&remote, relayed, event.length, nullptr), ERROR_NONE);
    CHECK(waitFor([seq] {
        MeshMessage message {};
        return mesh_message_get(seq, &message) == ERROR_NONE && message.delivery == MESH_DELIVERY_REPEATED;
    }));

    // A name that a node announced is known after a restart, when the node didn't announce it again
    constexpr uint32_t PHONE = 0xACAAD170;
    meshtastic_User user = meshtastic_User_init_zero;
    strcpy(user.id, "!acaad170");
    strcpy(user.long_name, "Bytewelder-Phone");
    sendNodeInfo(&remote, PHONE, 0x1001, user);
    MeshNode nodes[4];
    size_t nodeCount = 0;
    REQUIRE(waitFor([&] { return mesh_get_nodes(nodes, 4, &nodeCount) == ERROR_NONE && nodeCount > 0 && std::string(nodes[nodeCount - 1].name) == "Bytewelder-Phone"; }));
    CHECK_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
    REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
    sendText(&remote, PHONE, 0x1002, "hello");
    CHECK(waitFor([] { return getNewestSender() == "Bytewelder-Phone"; }));
    REQUIRE(waitFor([&] { return mesh_get_nodes(nodes, 4, &nodeCount) == ERROR_NONE && nodeCount == 1; }));
    CHECK_EQ(std::string(nodes[0].name), "Bytewelder-Phone");

    // The name that the user saved for a contact comes first
    const MeshAddress phone = { .length = 4, .bytes = { 0x70, 0xD1, 0xAA, 0xAC } };
    REQUIRE_EQ(mesh_add_contact(&phone, "My phone"), ERROR_NONE);
    sendText(&remote, PHONE, 0x1003, "hello again");
    CHECK(waitFor([] { return getNewestSender() == "My phone"; }));
}

TEST_CASE("the Meshtastic backend only sends and accepts direct messages with public key encryption") {
    Teardown teardown;
    startMesh(teardown, SHORT_FAST);
    MeshtasticKeyPair peerKeys {};
    REQUIRE(meshtastic_generate_key_pair(&peerKeys));
    meshtastic_User user = meshtastic_User_init_zero;
    strcpy(user.id, "!0a0b0c0d");
    strcpy(user.long_name, "Peer");
    user.public_key.size = MESHTASTIC_PUBLIC_KEY_SIZE;
    memcpy(user.public_key.bytes, peerKeys.publicKey, MESHTASTIC_PUBLIC_KEY_SIZE);

    // Without the key of the recipient, the node asks for it and doesn't send the text
    uint32_t seq = 0;
    uint32_t cancelledSeq = 0;
    REQUIRE_EQ(mesh_send_text(&PEER_ADDRESS, 0, "secret", &seq), ERROR_NONE);
    REQUIRE_EQ(mesh_send_text(&PEER_ADDRESS, 0, "cancelled", &cancelledSeq), ERROR_NONE);
    MeshtasticHeader header;
    REQUIRE(receivePacket(PEER, header));
    meshtastic_Data data;
    REQUIRE(decodeChannelPacket(header, data));
    CHECK_EQ(data.portnum, meshtastic_PortNum_NODEINFO_APP);
    CHECK(meshtastic_wants_response(data));
    meshtastic_User self = meshtastic_User_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_User_fields, data.payload.bytes, data.payload.size, &self));
    REQUIRE_EQ(self.public_key.size, MESHTASTIC_PUBLIC_KEY_SIZE);
    const uint32_t node = header.from;
    CHECK_FALSE(receivePacket(PEER, header, 150));
    CHECK_EQ(getDelivery(seq), MESH_DELIVERY_QUEUED);
    CHECK_EQ(mesh_cancel(cancelledSeq), ERROR_NONE);

    // The message is sent when the key arrives. A failure that the radio reports isn't the final result.
    mock_radio_set_tx_timeouts(&local, 1);
    sendNodeInfo(&remote, PEER, 0x2001, user, "ShortFast");
    REQUIRE(receivePacket(PEER, header));
    CHECK_EQ(decodePkiText(header, peerKeys, self.public_key.bytes), "secret");
    CHECK(header.wantAck);
    const uint32_t packetId = header.id;
    delay_millis(100);
    CHECK_EQ(getDelivery(seq), MESH_DELIVERY_QUEUED);

    // The retry is the same packet
    REQUIRE(receivePacket(PEER, header, 800));
    CHECK_EQ(header.id, packetId);
    CHECK_EQ(decodePkiText(header, peerKeys, self.public_key.bytes), "secret");
    CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_RETRYING; }));
    // The node answers an acknowledgement that asks for it, for the direct neighbour only
    sendAck(node, 0x2002, packetId, true);
    CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_DELIVERED; }));
    REQUIRE(receiveAck(0x2002, header));
    CHECK_EQ(header.hopLimit, 0);
    CHECK_EQ(getDelivery(cancelledSeq), MESH_DELIVERY_CANCELLED);

    // A text that is only encrypted with the key of the channel can be from anyone
    meshtastic_Data text = meshtastic_Data_init_zero;
    text.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    text.payload.size = 6;
    memcpy(text.payload.bytes, "forged", 6);
    sendData(&remote, PEER, 0x2003, text, "ShortFast", node);
    memcpy(text.payload.bytes, "honest", 6);
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Data_fields, &text, plaintext, sizeof(plaintext), &length));
    MeshtasticHeader honest;
    honest.to = node;
    honest.from = PEER;
    honest.id = 0x2004;
    honest.wantAck = true;
    honest.channelHash = 0;
    uint8_t frame[MESHTASTIC_HEADER_SIZE + MESHTASTIC_MAX_PAYLOAD_SIZE];
    meshtastic_write_header(honest, frame);
    REQUIRE(meshtastic_pki_encrypt(peerKeys.privateKey, self.public_key.bytes, honest.id, PEER, 1, plaintext, length, frame + MESHTASTIC_HEADER_SIZE));
    const size_t frameLength = MESHTASTIC_HEADER_SIZE + length + MESHTASTIC_PKI_OVERHEAD;
    REQUIRE_EQ(radio_transmit(&remote, frame, frameLength, nullptr), ERROR_NONE);
    REQUIRE(receiveAck(honest.id, header));
    CHECK_EQ(header.hopLimit, MESHTASTIC_DEFAULT_HOP_LIMIT);

    // The sender repeats the message when it didn't get the acknowledgement
    REQUIRE_EQ(radio_transmit(&remote, frame, frameLength, nullptr), ERROR_NONE);
    REQUIRE(receiveAck(honest.id, header));
    CHECK_EQ(header.hopLimit, 0);

    // A copy from a node that sent the message on isn't a repeat
    honest.hopLimit--;
    meshtastic_write_header(honest, frame);
    REQUIRE_EQ(radio_transmit(&remote, frame, frameLength, nullptr), ERROR_NONE);
    CHECK_FALSE(receivePacket(PEER, header, 100));
    std::vector<std::string> received;
    CHECK(waitFor([&received] {
        static MeshMessage history[8];
        size_t count = 0;
        received.clear();
        if (mesh_history_get(0, history, 8, &count) == ERROR_NONE) {
            for (size_t i = 0; i < count; i++) {
                if (!history[i].outgoing) {
                    received.push_back(history[i].text);
                }
            }
        }
        return !received.empty();
    }));
    REQUIRE_EQ(received.size(), 1);
    CHECK_EQ(received[0], "honest");

    // Without an answer a message is sent three times, but only once when another node sends it on
    uint32_t lostSeq = 0;
    uint32_t relayedSeq = 0;
    REQUIRE_EQ(mesh_send_text(&PEER_ADDRESS, 0, "lost", &lostSeq), ERROR_NONE);
    REQUIRE_EQ(mesh_send_text(&PEER_ADDRESS, 0, "relayed", &relayedSeq), ERROR_NONE);
    int lostCount = 0;
    int relayedCount = 0;
    uint32_t lostId = 0;
    uint32_t relayedId = 0;
    CHECK(waitFor([&] {
        MeshtasticHeader sent;
        while (event_poll(remoteRx, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            if (!meshtastic_read_header(event.data, event.length, &sent) || sent.to != PEER) {
                continue;
            }
            const std::string sentText = decodePkiText(sent, peerKeys, self.public_key.bytes);
            if (sentText == "lost") {
                lostCount++;
                lostId = sent.id;
            } else if (sentText == "relayed") {
                relayedCount++;
                relayedId = sent.id;
                sent.hopLimit--;
                // The relay node stays the same, as another node can have the same last byte
                meshtastic_write_header(sent, event.data);
                radio_transmit(&remote, event.data, event.length, nullptr);
            }
        }
        return getDelivery(lostSeq) == MESH_DELIVERY_FAILED && getDelivery(relayedSeq) == MESH_DELIVERY_FAILED;
    }, 3000));
    CHECK_EQ(lostCount, 3);
    CHECK_EQ(relayedCount, 1);

    // The acknowledgement can still arrive, but only from the recipient
    sendAck(node, 0x2006, lostId, false, PEER + 1);
    delay_millis(100);
    CHECK_EQ(getDelivery(lostSeq), MESH_DELIVERY_FAILED);
    sendAck(node, 0x2005, lostId);
    CHECK(waitFor([lostSeq] { return getDelivery(lostSeq) == MESH_DELIVERY_DELIVERED; }));
    CHECK_EQ(getDelivery(relayedSeq), MESH_DELIVERY_FAILED);

    // A retry that waits for a busy channel isn't sent anymore when another node sends the message on
    uint32_t waitingSeq = 0;
    REQUIRE_EQ(mesh_send_text(&PEER_ADDRESS, 0, "waiting", &waitingSeq), ERROR_NONE);
    REQUIRE(receivePacket(PEER, header));
    mock_radio_set_busy_for(&local, 10000);
    REQUIRE(waitFor([waitingSeq] { return getDelivery(waitingSeq) == MESH_DELIVERY_RETRYING; }, 1000));
    header.hopLimit--;
    meshtastic_write_header(header, event.data);
    REQUIRE_EQ(radio_transmit(&remote, event.data, event.length, nullptr), ERROR_NONE);
    delay_millis(100);
    mock_radio_set_busy_for(&local, 0);
    CHECK_FALSE(receivePacket(PEER, header, 100));
    CHECK(waitFor([waitingSeq] { return getDelivery(waitingSeq) == MESH_DELIVERY_FAILED; }, 3000));
}
