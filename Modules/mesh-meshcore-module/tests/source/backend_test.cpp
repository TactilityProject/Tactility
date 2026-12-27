#include "doctest.h"

#include <mesh_meshcore/meshcore_backend.h>

#include <mesh/mesh.h>
#include <mesh/mesh_service.h>
#include <mesh/mesh_settings.h>

#include <service/manager.h>

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/radio.h>
#include <tactility/paths.h>
#include <tactility/time.h>

#include "test_node.h"

#include <mock/mock_radio.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

/** The radio of the other node: a mock radio device that the test polls */
class DeviceRadio final : public mesh::Radio {
    Device* device;
    /** Refers to the variable, as each subcase makes a new subscription */
    EventSubscription*& subscription;
    RadioRxEvent event {};
    bool sending = false;

public:
    DeviceRadio(Device* device, EventSubscription*& subscription) : device(device), subscription(subscription) {}

    int recvRaw(uint8_t* bytes, int size) override {
        if (event_poll(subscription, nullptr, &event, sizeof(event), nullptr) != ERROR_NONE) {
            return 0;
        }
        const int length = std::min(static_cast<int>(event.length), size);
        memcpy(bytes, event.data, length);
        return length;
    }
    uint32_t getEstAirtimeFor(int) override { return 10; }
    float packetScore(float, int) override { return 1.0f; }
    bool startSendRaw(const uint8_t* bytes, int length) override {
        sending = radio_transmit(device, bytes, length, nullptr) == ERROR_NONE;
        return sending;
    }
    bool isSendComplete() override { return sending; }
    void onSendFinished() override { sending = false; }
    bool isInRecvMode() const override { return !sending; }
};

class RealClock final : public mesh::MillisecondClock {
public:
    unsigned long getMillis() override { return static_cast<unsigned long>(get_micros_since_boot() / 1000); }
};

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

bool waitFor(const std::function<bool()>& condition) {
    for (int i = 0; i < 300; i++) {
        if (condition()) {
            return true;
        }
        delay_millis(10);
    }
    return false;
}

/** Runs the other node until @a condition holds */
bool runUntil(TestNode& node, const std::function<bool()>& condition) {
    for (int i = 0; i < 500; i++) {
        node.loop();
        if (condition()) {
            return true;
        }
        delay_millis(10);
    }
    return false;
}

MeshDeliveryState getDelivery(uint32_t seq) {
    MeshMessage message {};
    mesh_message_get(seq, &message);
    return message.delivery;
}

bool fromHex(const char* hex, uint8_t* bytes, size_t length) {
    for (size_t i = 0; i < length; i++) {
        char pair[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
        if (pair[0] == '\0' || pair[1] == '\0') {
            return false;
        }
        bytes[i] = static_cast<uint8_t>(strtoul(pair, nullptr, 16));
    }
    return true;
}

/** Sends a flooded path packet of the other node with @a data as its unencrypted contents */
void sendPath(TestNode& node, Device* radio, const uint8_t* data, size_t length) {
    uint8_t secret[PUB_KEY_SIZE];
    node.self_id.calcSharedSecret(secret, node.peer);
    mesh::Packet packet;
    packet.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_PATH << PH_TYPE_SHIFT);
    packet.path_len = 0;
    packet.payload[0] = node.peer.pub_key[0];
    packet.payload[1] = node.self_id.pub_key[0];
    packet.payload_len = 2 + mesh::Utils::encryptThenMAC(secret, packet.payload + 2, data, static_cast<int>(length));
    uint8_t frame[MAX_TRANS_UNIT];
    const uint8_t frameLength = packet.writeTo(frame);
    REQUIRE_EQ(radio_transmit(radio, frame, frameLength, nullptr), ERROR_NONE);
}

/** Waits for the path that a node sends back directly after it received a flooded one */
bool receiveDirectPath(EventSubscription* subscription, mesh::Packet& packet) {
    static RadioRxEvent event;
    return waitFor([&] {
        while (event_poll(subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            if (packet.readFrom(event.data, static_cast<uint8_t>(event.length)) && packet.isRouteDirect() && packet.getPayloadType() == PAYLOAD_TYPE_PATH) {
                return true;
            }
        }
        return false;
    });
}

} // namespace

TEST_CASE("the MeshCore backend exchanges messages with a node of the MeshCore library") {
    Teardown teardown;
    char dataPath[] = "/tmp/meshcore_backend_test_XXXXXX";
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);
    teardown.add([&dataPath] {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(dataPath);
    });

    // The service uses the first radio, the second one is the other node's
    static Device local { .name = "radio_local", .config = nullptr, .parent = nullptr };
    static Device remote { .name = "radio_remote", .config = nullptr, .parent = nullptr };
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
    REQUIRE_EQ(device_start(&remote), ERROR_NONE);
    teardown.add([] { device_stop(&remote); });

    REQUIRE_EQ(mesh_backend_register(&meshcore_backend_api), ERROR_NONE);
    teardown.add([] { CHECK_EQ(mesh_backend_unregister(&meshcore_backend_api), ERROR_NONE); });
    REQUIRE_EQ(service_manager_add(&mesh_service_manifest, false), ERROR_NONE);
    teardown.add([] { CHECK_EQ(service_manager_remove(MESH_SERVICE_ID), ERROR_NONE); });
    REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
    teardown.add([] { radio_set_region(&local, RADIO_REGION_UNSET); });
    REQUIRE_EQ(mesh_set_backend("meshcore"), ERROR_NONE);
    // Fast modulation: the library waits less than 500 ms for the transmission of even the longest packet
    const MeshRadioSettings settings = { .frequency = 869525000, .bandwidth = 250000, .spreading_factor = 7 };
    REQUIRE_EQ(mesh_set_radio_settings("meshcore", &settings), ERROR_NONE);
    REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    teardown.add([] { CHECK_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE); });
    REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
    // The backend announces itself with a zero hop and a flooded advert, which must not compete with the messages below
    REQUIRE(waitFor([] {
        MeshInfo info;
        return mesh_get_info(&info) == ERROR_NONE && info.frames_sent >= 2;
    }));

    // Tune the other node's radio like the backend
    MeshRadioProfile profile;
    REQUIRE_EQ(meshcore_backend_api.get_radio_profile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, 0, &profile), ERROR_NONE);
    REQUIRE_EQ(radio_set_modulation(&remote, profile.modulation), ERROR_NONE);
    radio_set_parameter(&remote, RADIO_PARAMETER_FREQUENCY, settings.frequency);
    radio_set_parameter(&remote, RADIO_PARAMETER_BANDWIDTH, settings.bandwidth);
    radio_set_parameter(&remote, RADIO_PARAMETER_SPREADING_FACTOR, settings.spreading_factor);
    radio_set_parameter(&remote, RADIO_PARAMETER_SYNC_WORD, profile.sync_word);
    REQUIRE_EQ(radio_set_enabled(&remote, true), ERROR_NONE);
    teardown.add([] { radio_set_enabled(&remote, false); });

    TaskEventGroup group {};
    task_event_group_construct(&group);
    teardown.add([&group] { task_event_group_destruct(&group); });
    static EventSubscription* remoteRx = nullptr;
    REQUIRE_EQ(event_subscribe_queue(radio_rx_event_channel(), &remote, &group, RADIO_RX_EVENT_QUEUE_CAPACITY, &remoteRx), ERROR_NONE);
    teardown.add([] { CHECK_EQ(event_unsubscribe(remoteRx), ERROR_NONE); });

    static RealClock clock;
    static TestRandom random;
    static TestTime time;
    static StaticPoolPacketManager packets { 8 };
    static SimpleMeshTables tables;
    static DeviceRadio radio { &remote, remoteRx };
    static TestNode other { radio, clock, random, time, packets, tables };
    other.begin();

    // Each node knows the other's key: the service's from its contact URI, the other node's as a saved contact
    char uri[256];
    REQUIRE_EQ(mesh_get_contact_uri(nullptr, uri, sizeof(uri)), ERROR_NONE);
    const char* key = strstr(uri, "public_key=");
    REQUIRE_NE(key, nullptr);
    REQUIRE(fromHex(key + strlen("public_key="), other.peer.pub_key, PUB_KEY_SIZE));
    MeshAddress otherAddress { .length = PUB_KEY_SIZE, .bytes = {} };
    memcpy(otherAddress.bytes, other.self_id.pub_key, PUB_KEY_SIZE);
    REQUIRE_EQ(mesh_add_contact(&otherAddress, "other"), ERROR_NONE);

    SUBCASE("the identity survives a failure to read it") {
        if (geteuid() == 0) {
            // Root can read every file
            return;
        }
        std::filesystem::path identity;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(dataPath)) {
            if (entry.path().filename() == "identity.bin") {
                identity = entry.path();
            }
        }
        REQUIRE_FALSE(identity.empty());
        REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
        std::filesystem::permissions(identity, std::filesystem::perms::none);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ERROR; }));

        REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
        std::filesystem::permissions(identity, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        char restored[256];
        REQUIRE_EQ(mesh_get_contact_uri(nullptr, restored, sizeof(restored)), ERROR_NONE);
        CHECK_EQ(std::string(restored), std::string(uri));
    }

    SUBCASE("an advert of the other node is verified and heard") {
        other.sendSelfAdvert("other node");
        MeshNode nodes[4];
        size_t count = 0;
        CHECK(runUntil(other, [&] {
            return mesh_get_nodes(nodes, 4, &count) == ERROR_NONE && count == 1 && std::string(nodes[0].name) == "other node";
        }));
    }

    SUBCASE("a direct message is read and acknowledged") {
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(&otherAddress, 0, "hello other", &seq), ERROR_NONE);
        REQUIRE(runUntil(other, [] { return !other.texts.empty(); }));
        CHECK_EQ(other.texts.back(), "hello other");
        CHECK(runUntil(other, [seq] { return getDelivery(seq) == MESH_DELIVERY_DELIVERED; }));
    }

    SUBCASE("a transmission that takes longer than the library expects isn't reported as failed") {
        // Like a radio that listens before it talks
        mock_radio_set_tx_delay(&local, 500);
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(&otherAddress, 0, "slow radio", &seq), ERROR_NONE);
        bool failed = false;
        CHECK(runUntil(other, [seq, &failed] {
            failed |= getDelivery(seq) == MESH_DELIVERY_FAILED;
            return getDelivery(seq) == MESH_DELIVERY_DELIVERED;
        }));
        CHECK_FALSE(failed);
        REQUIRE_FALSE(other.texts.empty());
        CHECK_EQ(other.texts.back(), "slow radio");
        mock_radio_set_tx_delay(&local, 0);
    }

    SUBCASE("a frame that finds the channel busy longer than the library waits is still sent") {
        // Like a radio that receives a packet
        mock_radio_set_busy_for(&local, 500);
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(&otherAddress, 0, "busy radio", &seq), ERROR_NONE);
        bool failed = false;
        CHECK(runUntil(other, [seq, &failed] {
            failed |= getDelivery(seq) == MESH_DELIVERY_FAILED;
            return getDelivery(seq) == MESH_DELIVERY_DELIVERED;
        }));
        CHECK_FALSE(failed);
        REQUIRE_FALSE(other.texts.empty());
        CHECK_EQ(other.texts.back(), "busy radio");
    }

    SUBCASE("a path that is longer than its packet is ignored") {
        // 32 hops of 2 bytes, while the packet has room for 7
        uint8_t data[CIPHER_BLOCK_SIZE] = { 0x40 | 32, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
        sendPath(other, &remote, data, sizeof(data));
        mesh::Packet answer;
        CHECK_FALSE(receiveDirectPath(remoteRx, answer));
        MeshContactPath path;
        CHECK_NE(mesh_get_contact_path(&otherAddress, &path), ERROR_NONE);

        // 1 hop of 2 bytes
        data[0] = 0x40 | 1;
        sendPath(other, &remote, data, sizeof(data));
        REQUIRE(receiveDirectPath(remoteRx, answer));
        CHECK_EQ(answer.path_len, data[0]);
        CHECK_EQ(memcmp(answer.path, data + 1, 2), 0);
    }

    SUBCASE("a direct message of the other node arrives and is acknowledged") {
        other.sendText("hi tactility");
        MeshMessage history[4];
        size_t count = 0;
        REQUIRE(runUntil(other, [&] { return mesh_history_get(0, history, 4, &count) == ERROR_NONE && count >= 1; }));
        CHECK_EQ(std::string(history[0].text), "hi tactility");
        CHECK_FALSE(history[0].outgoing);
        // The acknowledgement comes back as a path return, as the message was flooded
        CHECK(runUntil(other, [] { return other.paths > 0; }));
    }
}
