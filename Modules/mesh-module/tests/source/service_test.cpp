#include "doctest.h"

#include <mesh/backend.h>
#include <mesh/mesh.h>
#include <mesh/mesh_airtime.h>
#include <mesh/mesh_service.h>
#include <mesh/mesh_settings.h>
#include <mesh/mesh_store.h>
#include <mesh/tx_queue.h>

#include <service/manager.h>

#include <mock/mock_radio.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/radio.h>
#include <tactility/filesystem/fs.h>
#include <tactility/paths.h>
#include <tactility/power.h>
#include <tactility/properties_file.h>
#include <tactility/system_event.h>
#include <tactility/time.h>

#include <service/paths.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

// region Fake data filesystem, so the service can store messages in a temporary directory


// endregion

// region Loopback backend: a frame is a 1-byte channel followed by the text

int startCount = 0;

struct Loopback {
    MeshHost* host;
    MeshTxQueue* queue;
};

MeshHost* hostOf(void* backend) { return static_cast<Loopback*>(backend)->host; }
MeshTxQueue* queueOf(void* backend) { return static_cast<Loopback*>(backend)->queue; }

// A test can send a text while the backend restarts
std::atomic<bool> sendTextOnCreate = false;
std::atomic<uint32_t> createTextSeq = 0;

void* loopbackCreate(MeshHost* host) {
    if (sendTextOnCreate.exchange(false)) {
        uint32_t seq = 0;
        if (mesh_send_text(nullptr, 0, "during restart", &seq) == ERROR_NONE) {
            createTextSeq = seq;
        }
    }
    // Backends load their state here
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (mesh_host_get_data_path(host, "state.bin", path, sizeof(path)) != ERROR_NONE) {
        return nullptr;
    }
    return new Loopback { .host = host, .queue = mesh_tx_queue_create(host, 16, nullptr, nullptr) };
}
void loopbackDestroy(void* backend) {
    mesh_tx_queue_destroy(queueOf(backend));
    delete static_cast<Loopback*>(backend);
}

const char* const loopbackPresets[] = { "Default", "Other", "Wide", nullptr };

error_t loopbackGetRadioProfile(void*, RadioRegion region, RadioModulation modulation, size_t preset, MeshRadioProfile* profile) {
    if (modulation == RADIO_MODULATION_ESPNOW) {
        *profile = { .modulation = RADIO_MODULATION_ESPNOW, .power = 20, .channel = 6 };
        return ERROR_NONE;
    }
    *profile = {
        .modulation = RADIO_MODULATION_LORA,
        .frequency = (region == RADIO_REGION_US_915) ? 915000000 : 869525000,
        .bandwidth = (preset == 2) ? 500000 : 250000,
        .spreading_factor = (preset == 1) ? 7 : 11,
        .coding_rate = 5,
        .sync_word = 0x2B,
        .preamble_length = 16,
        .power = 14,
    };
    return ERROR_NONE;
}

// The "Other" preset stands for one that sets its own frequency in the US band
error_t loopbackGetPresetRegion(size_t preset, RadioRegion current, RadioRegion* region) {
    *region = (preset == 1) ? RADIO_REGION_US_915 : current;
    return ERROR_NONE;
}

// The "Other" preset stands for one with a larger path hash size and a scope
void loopbackGetPresetNetwork(size_t preset, MeshNetworkSettings* network) {
    *network = { .path_hash_size = (preset == 1) ? 2 : 1 };
    if (preset == 1) {
        strcpy(network->region_scope, "nl");
    }
}

void loopbackOnStart(void*) { startCount++; }

// Channel 0xFF stands for frames the backend can't read, 0xFE for adverts
constexpr uint8_t UNREADABLE_CHANNEL = 0xFF;
constexpr uint8_t ADVERT_CHANNEL = 0xFE;

bool loopbackOnReceive(void* backend, const uint8_t* data, size_t length, float rssi, float snr) {
    auto* host = hostOf(backend);
    if (length < 1 || data[0] == UNREADABLE_CHANNEL) {
        return false;
    }
    if (data[0] == ADVERT_CHANNEL) {
        MeshAddress from = { .length = 1, .bytes = { 0x43 } };
        mesh_host_advert_heard(host, &from, "advertiser", rssi, snr);
        return true;
    }
    std::string text(reinterpret_cast<const char*>(data + 1), length - 1);
    MeshAddress from = { .length = 1, .bytes = { 0x42 } };
    mesh_host_node_heard(host, &from, "peer", rssi, snr);
    mesh_host_receive_text(host, &from, data[0], "peer", text.c_str(), rssi, snr, 0);
    return true;
}

void loopbackOnTick(void* backend) { mesh_tx_queue_pump(queueOf(backend)); }

// A test can make the channel look busy, and cancel the last text while its frame is on the radio
std::atomic<bool> reportBusy = false;
std::atomic<bool> cancelWhileTransmitting = false;
std::atomic<int> busyCount = 0;
std::atomic<uint32_t> lastTextSeq = 0;

void loopbackOnTransmitDone(void* backend, MeshTransmitResult result) {
    if (reportBusy && result == MESH_TRANSMIT_DONE) {
        result = MESH_TRANSMIT_CHANNEL_BUSY;
        busyCount++;
    }
    if (cancelWhileTransmitting) {
        mesh_tx_queue_cancel(queueOf(backend), lastTextSeq);
    }
    mesh_tx_queue_on_transmit_done(queueOf(backend), result);
}

// Reports a message as if its backend didn't know yet that it was cancelled
std::atomic<bool> reportAfterCancel = false;

void loopbackCancelSend(void* backend, uint32_t seq) {
    if (reportAfterCancel) {
        mesh_host_set_retry(hostOf(backend), seq, 1, 2);
        mesh_host_set_repeats(hostOf(backend), seq, 1);
        mesh_host_set_delivery(hostOf(backend), seq, MESH_DELIVERY_DELIVERED);
        reportAfterCancel = false;
    }
    mesh_tx_queue_cancel(queueOf(backend), seq);
}

error_t loopbackSendRaw(void* backend, const uint8_t* data, size_t length) { return mesh_tx_queue_add(queueOf(backend), data, length, 0); }

void loopbackGetTxQueueInfo(void* backend, uint32_t* length, bool* blocked) { mesh_tx_queue_get_info(queueOf(backend), length, blocked); }

error_t loopbackGetContactUri(void*, const MeshAddress* contact, const char* name, char* uri, size_t uriSize) {
    snprintf(uri, uriSize, "loopback://%s/%02x", name, contact != nullptr ? contact->bytes[0] : 0);
    return ERROR_NONE;
}

bool loopbackIsValidContactAddress(void*, const MeshAddress* address) { return address->length == 1; }

std::atomic<int> nameChangeCount = 0;
void loopbackOnNodeNameChanged(void*) { nameChangeCount++; }

std::atomic<uint8_t> lastTextChannel = 0;
error_t loopbackSendText(void* backend, uint32_t seq, const MeshAddress*, uint8_t channel, const char* text) {
    uint8_t frame[1 + MESH_TEXT_MAX_LENGTH];
    frame[0] = channel;
    const size_t length = strlen(text);
    memcpy(frame + 1, text, length);
    lastTextChannel = channel;
    lastTextSeq = seq;
    return mesh_tx_queue_add(queueOf(backend), frame, length + 1, seq);
}

// A request is answered right away with the permissions that the host grants the node, as the battery voltage
std::atomic<uint32_t> lastPermissions = 0;
error_t loopbackRequestTelemetry(void* backend, const MeshAddress* node) {
    auto* host = hostOf(backend);
    lastPermissions = mesh_host_get_telemetry_permissions(host, node);
    MeshTelemetry telemetry {};
    telemetry.fields = MESH_TELEMETRY_BATTERY_VOLTAGE;
    telemetry.battery_millivolts = 3700 + lastPermissions;
    if (node->bytes[0] == 0x44) {
        telemetry.fields |= MESH_TELEMETRY_LOCATION | MESH_TELEMETRY_ALTITUDE;
        telemetry.latitude = 520000000;
        telemetry.longitude = 45000000;
        telemetry.altitude = 12;
    }
    mesh_host_telemetry_received(host, node, &telemetry);
    return ERROR_NONE;
}

const MeshBackendApi loopbackApi = {
    .id = "loopback",
    .create = loopbackCreate,
    .destroy = loopbackDestroy,
    .presets = loopbackPresets,
    .get_radio_profile = loopbackGetRadioProfile,
    .get_preset_region = loopbackGetPresetRegion,
    .get_preset_network = loopbackGetPresetNetwork,
    .on_start = loopbackOnStart,
    .on_receive = loopbackOnReceive,
    .on_tick = loopbackOnTick,
    .send_text = loopbackSendText,
    .get_channels = nullptr,
    .set_channel = nullptr,
    .get_contact_uri = loopbackGetContactUri,
    .is_valid_contact_address = loopbackIsValidContactAddress,
    .on_node_name_changed = loopbackOnNodeNameChanged,
    .on_transmit_done = loopbackOnTransmitDone,
    .cancel_send = loopbackCancelSend,
    .features = MESH_FEATURE_KEYED_CHANNELS | MESH_FEATURE_TELEMETRY,
    .request_telemetry = loopbackRequestTelemetry,
    .send_raw = loopbackSendRaw,
    .get_tx_queue_info = loopbackGetTxQueueInfo,
};

// endregion

// region A radio that only does ESP-NOW

struct EspNowFake {
    bool enabled = false;
    RadioModulation modulation = RADIO_MODULATION_NONE;
    int32_t channel = 0;
    int32_t power = 0;
};
EspNowFake espNowFake;

error_t espNowGetState(Device*, RadioState* state) {
    *state = espNowFake.enabled ? RADIO_STATE_ON : RADIO_STATE_OFF;
    return ERROR_NONE;
}
error_t espNowSetEnabled(Device*, bool enabled) {
    espNowFake.enabled = enabled;
    return ERROR_NONE;
}
error_t espNowSetModulation(Device*, RadioModulation modulation) {
    if (modulation != RADIO_MODULATION_ESPNOW) {
        return ERROR_NOT_SUPPORTED;
    }
    espNowFake.modulation = modulation;
    return ERROR_NONE;
}
error_t espNowGetModulation(Device*, RadioModulation* modulation) {
    *modulation = espNowFake.modulation;
    return ERROR_NONE;
}
bool espNowCanDo(Device*, RadioModulation modulation) { return modulation == RADIO_MODULATION_ESPNOW; }
error_t espNowSetParameter(Device*, RadioParameter parameter, int32_t value) {
    if (parameter == RADIO_PARAMETER_CHANNEL) {
        espNowFake.channel = value;
        return ERROR_NONE;
    }
    if (parameter == RADIO_PARAMETER_POWER) {
        espNowFake.power = value;
        return ERROR_NONE;
    }
    return ERROR_NOT_SUPPORTED;
}
error_t espNowGetParameter(Device*, RadioParameter, int32_t*) { return ERROR_NOT_SUPPORTED; }
error_t espNowTransmit(Device*, const uint8_t*, size_t, RadioTxId*) { return ERROR_NONE; }

const RadioApi espNowApi = {
    .get_radio_state = espNowGetState,
    .set_enabled = espNowSetEnabled,
    .set_modulation = espNowSetModulation,
    .get_modulation = espNowGetModulation,
    .can_transmit = espNowCanDo,
    .can_receive = espNowCanDo,
    .set_parameter = espNowSetParameter,
    .get_parameter = espNowGetParameter,
    .transmit = espNowTransmit,
    .get_rssi = nullptr,
    .is_receiving = nullptr,
};

Driver espNowDriver = {
    .name = "mesh_test_espnow_driver",
    .compatible = (const char*[]) { "mesh_test,espnow", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &espNowApi,
    .device_type = &RADIO_TYPE,
    .internal = nullptr,
};

// endregion

// region Loopback backend with channels

std::vector<MeshChannel> channels;

error_t channelsGet(void*, MeshChannel* out, size_t maxCount, size_t* count) {
    *count = std::min(maxCount, channels.size());
    std::copy_n(channels.begin(), *count, out);
    return ERROR_NONE;
}

error_t channelsRemove(void*, uint8_t index) {
    return std::erase_if(channels, [index](const MeshChannel& channel) { return channel.index == index; }) > 0 ? ERROR_NONE : ERROR_NOT_FOUND;
}

error_t channelsSet(void* backend, const MeshChannel* channel) {
    channelsRemove(backend, channel->index);
    channels.push_back(*channel);
    return ERROR_NONE;
}

// Stands for a received channel message: the index of the channel, followed by the text
error_t channelsSendRaw(void* backend, const uint8_t* data, size_t length) {
    const std::string text(reinterpret_cast<const char*>(data + 1), length - 1);
    mesh_host_receive_text(hostOf(backend), nullptr, data[0], "peer", text.c_str(), -80, 5, 0);
    return ERROR_NONE;
}

void receiveOnChannel(uint8_t channel, const char* text) {
    const std::string frame = std::string(1, static_cast<char>(channel)) + text;
    REQUIRE_EQ(mesh_raw_send("channels", reinterpret_cast<const uint8_t*>(frame.data()), frame.size()), ERROR_NONE);
}

error_t joinChannel(uint8_t index, const char* name) {
    MeshChannel channel {};
    channel.index = index;
    strcpy(channel.name, name);
    return mesh_set_channel(&channel);
}

/** @return the texts of a channel, newest first and separated by commas */
std::string textsOf(uint8_t channel) {
    static MeshMessage messages[8];
    size_t count = 0;
    REQUIRE_EQ(mesh_conversation_get(nullptr, channel, 0, messages, 8, &count), ERROR_NONE);
    std::string texts;
    for (size_t i = 0; i < count; i++) {
        CHECK_EQ(messages[i].channel, channel);
        texts += (i > 0 ? "," : "") + std::string(messages[i].text);
    }
    return texts;
}

// endregion

bool waitFor(const std::function<bool()>& condition) {
    for (int i = 0; i < 300; i++) {
        if (condition()) {
            return true;
        }
        delay_millis(10);
    }
    return false;
}

/** @return whether a stored file of the backend contains the text */
bool isTextStored(const char* text) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(service_paths_get_user_data_path(MESH_SERVICE_ID, "backends/loopback", path, sizeof(path)), ERROR_NONE);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::string content(entry.file_size(), '\0');
        FILE* file = fopen(entry.path().c_str(), "rb");
        REQUIRE_NE(file, nullptr);
        content.resize(fread(content.data(), 1, content.size(), file));
        fclose(file);
        if (content.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void emitPowerPrepare(PowerAction action) {
    const PowerEvent event { .action = action, .wake_cause = POWER_WAKE_CAUSE_NONE };
    REQUIRE_EQ(system_event_emit(KERNEL_EVENT_POWER_PREPARE, &event, sizeof(event)), ERROR_NONE);
}

MeshDeliveryState getDelivery(uint32_t seq) {
    MeshMessage message {};
    mesh_message_get(seq, &message);
    return message.delivery;
}

} // namespace

TEST_CASE("mesh service sends and receives through the active backend") {
    char dataPath[] = "/tmp/mesh_service_test_XXXXXX";
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);

    // The service uses the first radio, the second one plays the remote node
    static Device local { .name = "radio_local", .config = nullptr, .parent = nullptr };
    static Device remote { .name = "radio_remote", .config = nullptr, .parent = nullptr };
    CHECK_FALSE(mesh_is_available());
    REQUIRE_EQ(device_construct_add(&local, "mock,radio"), ERROR_NONE);
    REQUIRE_EQ(device_construct_add(&remote, "mock,radio"), ERROR_NONE);
    REQUIRE_EQ(device_start(&local), ERROR_NONE);
    REQUIRE_EQ(device_start(&remote), ERROR_NONE);
    CHECK(mesh_is_available());

    REQUIRE_EQ(mesh_backend_register(&loopbackApi), ERROR_NONE);
    CHECK_EQ(mesh_backend_register(&loopbackApi), ERROR_ALREADY_EXISTS);
    for (const char* id : { "", "../escape", "a/b", "a.b", "a b" }) {
        MeshBackendApi invalidApi = loopbackApi;
        invalidApi.id = id;
        CHECK_EQ(mesh_backend_register(&invalidApi), ERROR_INVALID_ARGUMENT);
    }
    REQUIRE_EQ(service_manager_add(&mesh_service_manifest, false), ERROR_NONE);

    SUBCASE("messages and contacts that all backends shared move to their backends") {
        MeshBackendApi spareApi = loopbackApi;
        spareApi.id = "spare";
        REQUIRE_EQ(mesh_backend_register(&spareApi), ERROR_NONE);

        // The layout of before: one store and one contacts file, with the backend in each record
        char storePath[FILE_MAX_PATH_STRING_LENGTH];
        char contactsPath[FILE_MAX_PATH_STRING_LENGTH];
        REQUIRE_EQ(service_paths_get_user_data_path(MESH_SERVICE_ID, "store", storePath, sizeof(storePath)), ERROR_NONE);
        REQUIRE_EQ(service_paths_get_user_data_path(MESH_SERVICE_ID, "contacts.bin", contactsPath, sizeof(contactsPath)), ERROR_NONE);
        {
            MeshStore shared;
            REQUIRE_EQ(shared.open(storePath), ERROR_NONE);
            for (const char* backend : { "loopback", "spare", "loopback", "../escape" }) {
                MeshMessage message = {};
                strcpy(message.backend, backend);
                strcpy(message.text, backend);
                REQUIRE_EQ(shared.add(&message), ERROR_NONE);
            }
            shared.close();
        }
        {
            FILE* file = fopen(contactsPath, "wb");
            REQUIRE_NE(file, nullptr);
            for (const char* backend : { "loopback", "spare" }) {
                MeshContact contact = {};
                strcpy(contact.backend, backend);
                contact.address = { .length = 1, .bytes = { 0x42 } };
                strcpy(contact.name, backend);
                REQUIRE_EQ(fwrite(&contact, sizeof(contact), 1, file), 1);
            }
            fclose(file);
        }

        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        // The shared files are gone, and each backend has its own
        CHECK_FALSE(directory_exists(storePath));
        CHECK_EQ(access(contactsPath, F_OK), -1);

        MeshMessage messages[4];
        size_t count = 0;
        REQUIRE_EQ(mesh_history_get(0, messages, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 2);
        for (size_t i = 0; i < count; i++) {
            CHECK_EQ(std::string(messages[i].backend), "loopback");
        }
        MeshContact contacts[4];
        // The contacts load after the backend is on
        REQUIRE(waitFor([&] { return mesh_get_contacts(contacts, 4, &count) == ERROR_NONE; }));
        REQUIRE_EQ(count, 1);
        CHECK_EQ(std::string(contacts[0].name), "loopback");

        REQUIRE_EQ(mesh_set_backend("spare"), ERROR_NONE);
        REQUIRE(waitFor([] {
            char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
            return mesh_get_state() == MESH_STATE_ON && mesh_get_backend(id, sizeof(id)) == ERROR_NONE && std::string(id) == "spare";
        }));
        // The backend reads as selected before the switch is done, so wait for its contacts
        REQUIRE(waitFor([&] { return mesh_get_contacts(contacts, 4, &count) == ERROR_NONE && count == 1 && std::string(contacts[0].name) == "spare"; }));
        REQUIRE_EQ(mesh_history_get(0, messages, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 1);
        CHECK_EQ(std::string(messages[0].text), "spare");

        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] {
            char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
            return mesh_get_state() == MESH_STATE_ON && mesh_get_backend(id, sizeof(id)) == ERROR_NONE && std::string(id) == "loopback";
        }));
        REQUIRE_EQ(mesh_backend_unregister(&spareApi), ERROR_NONE);
    }

    SUBCASE("contacts that failed to load are not available and are never replaced") {
        // A directory where the contacts file belongs can't be read
        char contactsPath[FILE_MAX_PATH_STRING_LENGTH];
        REQUIRE_EQ(service_paths_get_user_data_path(MESH_SERVICE_ID, "backends/loopback/saved_contacts.bin", contactsPath, sizeof(contactsPath)), ERROR_NONE);
        REQUIRE_EQ(directory_make(contactsPath, true), ERROR_NONE);

        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        MeshContact contacts[4];
        size_t count = 0;
        CHECK_EQ(mesh_get_contacts(contacts, 4, &count), ERROR_INVALID_STATE);
        const MeshAddress alice = { .length = 1, .bytes = { 0x42 } };
        CHECK_EQ(mesh_add_contact(&alice, "alice"), ERROR_INVALID_STATE);
        CHECK_EQ(mesh_remove_contact(&alice), ERROR_INVALID_STATE);
        // Messages are not affected
        MeshMessage messages[4];
        CHECK_EQ(mesh_history_get(0, messages, 4, &count), ERROR_NONE);

        REQUIRE_EQ(directory_remove_tree(contactsPath), ERROR_NONE);
    }

    SUBCASE("features are those of the selected backend") {
        MeshBackendApi spareApi = loopbackApi;
        spareApi.id = "spare";
        spareApi.features = MESH_FEATURE_NAMED_CHANNELS;
        REQUIRE_EQ(mesh_backend_register(&spareApi), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);

        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        CHECK(mesh_supports(MESH_FEATURE_KEYED_CHANNELS));
        CHECK_FALSE(mesh_supports(MESH_FEATURE_NAMED_CHANNELS));
        CHECK_FALSE(mesh_supports(MESH_FEATURE_KEYED_CHANNELS | MESH_FEATURE_NAMED_CHANNELS));

        REQUIRE_EQ(mesh_set_backend("spare"), ERROR_NONE);
        CHECK(mesh_supports(MESH_FEATURE_NAMED_CHANNELS));
        CHECK_FALSE(mesh_supports(MESH_FEATURE_KEYED_CHANNELS));

        // The selected backend is saved
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE_EQ(mesh_backend_unregister(&spareApi), ERROR_NONE);
    }

    SUBCASE("without a region the radio stays off") {
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_NO_REGION; }));
        CHECK_EQ(mesh_send_text(nullptr, 0, "hi", nullptr), ERROR_INVALID_STATE);

        // Setting a region later brings the service up
        CHECK_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
    }

    SUBCASE("a radio that starts after the service is picked up") {
        REQUIRE_EQ(device_stop(&local), ERROR_NONE);
        REQUIRE_EQ(device_stop(&remote), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_NO_RADIO; }));

        REQUIRE_EQ(device_start(&local), ERROR_NONE);
        REQUIRE_EQ(device_start(&remote), ERROR_NONE);
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
    }

    SUBCASE("selecting a preset reconfigures the radio") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        char name[MESH_NAME_MAX_LENGTH + 1];
        CHECK_EQ(mesh_get_preset_count(nullptr), 3);
        CHECK_EQ(mesh_get_preset_name(nullptr, 1, name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Other");
        CHECK_EQ(mesh_get_preset_name(nullptr, 3, name, sizeof(name)), ERROR_NOT_FOUND);
        CHECK_EQ(mesh_get_preset(nullptr, name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Default");

        CHECK_EQ(mesh_set_preset(nullptr, "Missing"), ERROR_NOT_FOUND);
        REQUIRE_EQ(mesh_set_preset(nullptr, "Other"), ERROR_NONE);
        CHECK_EQ(mesh_get_preset(nullptr, name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Other");
        CHECK(waitFor([] {
            int32_t spreadingFactor = 0;
            return radio_get_parameter(&local, RADIO_PARAMETER_SPREADING_FACTOR, &spreadingFactor) == ERROR_NONE && spreadingFactor == 7;
        }));
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        REQUIRE_EQ(mesh_set_preset(nullptr, "Default"), ERROR_NONE);
    }

    SUBCASE("a text sent while the backend restarts is sent after it") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        createTextSeq = 0;
        sendTextOnCreate = true;
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] { return createTextSeq != 0; }));
        CHECK(waitFor([] { return getDelivery(createTextSeq) == MESH_DELIVERY_SENT; }));

        MeshMessage messages[4];
        size_t count = 0;
        REQUIRE_EQ(mesh_conversation_get(nullptr, 0, 0, messages, 4, &count), ERROR_NONE);
        REQUIRE_EQ(count, 1);
        CHECK_EQ(std::string(messages[0].text), "during restart");
    }

    SUBCASE("each backend has its own messages and contacts") {
        MeshBackendApi spareApi = loopbackApi;
        spareApi.id = "spare";
        REQUIRE_EQ(mesh_backend_register(&spareApi), ERROR_NONE);
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        const MeshAddress alice = { .length = 1, .bytes = { 0x42 } };
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(nullptr, 0, "from loopback", &seq), ERROR_NONE);
        REQUIRE_EQ(mesh_add_contact(&alice, "alice"), ERROR_NONE);

        const auto countHistory = [] {
            MeshMessage messages[4];
            size_t count = 0;
            return mesh_history_get(0, messages, 4, &count) == ERROR_NONE ? count : 99;
        };
        const auto countConversation = [] {
            MeshMessage messages[4];
            size_t count = 0;
            return mesh_conversation_get(nullptr, 0, 0, messages, 4, &count) == ERROR_NONE ? count : 99;
        };
        const auto countContacts = [] {
            MeshContact contacts[4];
            size_t count = 0;
            return mesh_get_contacts(contacts, 4, &count) == ERROR_NONE ? count : 99;
        };
        CHECK_EQ(countHistory(), 1);
        CHECK_EQ(countConversation(), 1);
        CHECK_EQ(countContacts(), 1);

        TaskEventGroup storageGroup {};
        task_event_group_construct(&storageGroup);
        MeshEventSubscription storageEvents {};
        REQUIRE_EQ(mesh_event_subscribe(&storageEvents, &storageGroup), ERROR_NONE);
        // Events of the setup above
        MeshEvent storageEvent;
        while (mesh_event_poll(&storageEvents, &storageEvent) == ERROR_NONE) {}

        // Another backend starts with nothing, and what it stores stays with it
        REQUIRE_EQ(mesh_set_backend("spare"), ERROR_NONE);
        REQUIRE(waitFor([] {
            char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
            return mesh_get_state() == MESH_STATE_ON && mesh_get_backend(id, sizeof(id)) == ERROR_NONE && std::string(id) == "spare";
        }));
        // Selecting a backend tells consumers that the contacts and channels changed.
        // The backend reads as selected before the switch is done, so wait for the new backend's empty contacts and for the events.
        REQUIRE(waitFor([&] { return countContacts() == 0; }));
        bool contactsChanged = false;
        bool channelsChanged = false;
        bool stateReported = false;
        waitFor([&] {
            while (mesh_event_poll(&storageEvents, &storageEvent) == ERROR_NONE) {
                stateReported |= storageEvent.type == MESH_EVENT_STATE;
                contactsChanged |= storageEvent.type == MESH_EVENT_CONTACT;
                channelsChanged |= storageEvent.type == MESH_EVENT_CHANNEL;
            }
            return contactsChanged && channelsChanged && stateReported;
        });
        CHECK(contactsChanged);
        CHECK(channelsChanged);
        // The active backend changed while the state stayed on
        CHECK(stateReported);
        CHECK_EQ(mesh_event_unsubscribe(&storageEvents), ERROR_NONE);
        task_event_group_destruct(&storageGroup);
        CHECK_EQ(countHistory(), 0);
        CHECK_EQ(countConversation(), 0);
        CHECK_EQ(countContacts(), 0);
        REQUIRE_EQ(mesh_send_text(nullptr, 0, "from spare", &seq), ERROR_NONE);
        CHECK_EQ(countHistory(), 1);
        MeshMessage message;
        size_t count = 0;
        REQUIRE_EQ(mesh_history_get(0, &message, 1, &count), ERROR_NONE);
        CHECK_EQ(std::string(message.text), "from spare");

        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] {
            char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
            return mesh_get_state() == MESH_STATE_ON && mesh_get_backend(id, sizeof(id)) == ERROR_NONE && std::string(id) == "loopback";
        }));
        // The backend reads as selected before the switch is done, so wait for its contacts
        REQUIRE(waitFor([&] { return countContacts() == 1; }));
        CHECK_EQ(countHistory(), 1);
        REQUIRE_EQ(mesh_history_get(0, &message, 1, &count), ERROR_NONE);
        CHECK_EQ(std::string(message.text), "from loopback");

        REQUIRE_EQ(mesh_backend_unregister(&spareApi), ERROR_NONE);
    }

    SUBCASE("a backend that isn't selected can be configured") {
        MeshBackendApi spareApi = loopbackApi;
        spareApi.id = "spare";
        REQUIRE_EQ(mesh_backend_register(&spareApi), ERROR_NONE);
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE_EQ(mesh_set_backend("loopback"), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        char name[MESH_NAME_MAX_LENGTH + 1];
        REQUIRE_EQ(mesh_set_preset("spare", "Other"), ERROR_NONE);
        const MeshRadioSettings settings = { .power = 5 };
        REQUIRE_EQ(mesh_set_radio_settings("spare", &settings), ERROR_NONE);

        // The selected backend keeps its own settings, and the radio keeps running with them
        CHECK_EQ(mesh_get_preset("spare", name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Other");
        CHECK_EQ(mesh_get_preset("loopback", name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Default");
        MeshRadioSettings stored = {};
        CHECK_EQ(mesh_get_radio_settings("loopback", &stored), ERROR_NONE);
        CHECK_EQ(stored.power, 0);
        CHECK_EQ(mesh_get_radio_settings("spare", &stored), ERROR_NONE);
        CHECK_EQ(stored.power, 5);
        int32_t spreadingFactor = 0;
        CHECK_EQ(radio_get_parameter(&local, RADIO_PARAMETER_SPREADING_FACTOR, &spreadingFactor), ERROR_NONE);
        CHECK_EQ(spreadingFactor, 11);

        // The parameters of the backend that isn't running follow its preset and settings
        MeshRadioSettings parameters = {};
        CHECK_EQ(mesh_get_radio_parameters("spare", &parameters), ERROR_NONE);
        CHECK_EQ(parameters.spreading_factor, 7);
        CHECK_EQ(parameters.power, 5);
        CHECK_EQ(mesh_get_preset("missing", name, sizeof(name)), ERROR_NOT_FOUND);

        REQUIRE_EQ(mesh_set_preset("spare", "Default"), ERROR_NONE);
        REQUIRE_EQ(mesh_backend_unregister(&spareApi), ERROR_NONE);
    }

    SUBCASE("network parameters follow the preset and the settings") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        MeshNetworkSettings network = {};
        CHECK_EQ(mesh_get_network_parameters(nullptr, &network), ERROR_NONE);
        CHECK_EQ(network.path_hash_size, 1);
        CHECK_EQ(std::string(network.region_scope), "");

        REQUIRE_EQ(mesh_set_preset(nullptr, "Other"), ERROR_NONE);
        CHECK_EQ(mesh_get_network_parameters(nullptr, &network), ERROR_NONE);
        CHECK_EQ(network.path_hash_size, 2);
        CHECK_EQ(std::string(network.region_scope), "nl");

        // A setting replaces the preset's value, and the scope can be turned off
        MeshNetworkSettings settings = { .path_hash_size = 3 };
        strcpy(settings.region_scope, MESH_REGION_SCOPE_NONE);
        REQUIRE_EQ(mesh_set_network_settings(nullptr, &settings), ERROR_NONE);
        CHECK_EQ(mesh_get_network_parameters(nullptr, &network), ERROR_NONE);
        CHECK_EQ(network.path_hash_size, 3);
        CHECK_EQ(std::string(network.region_scope), "");

        // The running backend sees them after the radio was configured again
        CHECK(waitFor([] {
            MeshNetworkSettings hosted = {};
            return mesh_get_network_settings(nullptr, &hosted) == ERROR_NONE && hosted.path_hash_size == 3;
        }));

        // Selecting a preset clears the settings
        REQUIRE_EQ(mesh_set_preset(nullptr, "Default"), ERROR_NONE);
        CHECK_EQ(mesh_get_network_settings(nullptr, &settings), ERROR_NONE);
        CHECK_EQ(settings.path_hash_size, 0);
        CHECK_EQ(std::string(settings.region_scope), "");
        CHECK_EQ(mesh_get_network_settings("missing", &settings), ERROR_NOT_FOUND);
    }

    SUBCASE("a frequency outside the region is rejected") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        MeshRadioSettings settings = { .frequency = 915000000 };
        CHECK_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_OUT_OF_RANGE);
        // A bandwidth that makes the channel leave the band is rejected too
        settings = { .bandwidth = 500000 };
        CHECK_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_OUT_OF_RANGE);

        // Nothing was stored, and the radio keeps running
        MeshRadioSettings stored = { .power = 1 };
        CHECK_EQ(mesh_get_radio_settings(nullptr, &stored), ERROR_NONE);
        CHECK_EQ(stored.frequency, 0);
        CHECK_EQ(stored.bandwidth, 0);
        CHECK_EQ(mesh_get_state(), MESH_STATE_ON);

        settings = { .frequency = 869525000 };
        CHECK_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_NONE);
        const MeshRadioSettings none = {};
        REQUIRE_EQ(mesh_set_radio_settings(nullptr, &none), ERROR_NONE);
    }

    SUBCASE("a preset that the region doesn't fit isn't selected") {
        char name[MESH_NAME_MAX_LENGTH + 1];
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        // The 500 kHz of "Wide" doesn't fit the 250 kHz band, and the radio stays as it was
        CHECK_EQ(mesh_set_preset(nullptr, "Wide"), ERROR_NOT_SUPPORTED);
        CHECK_EQ(mesh_get_preset(nullptr, name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Default");
        CHECK_EQ(mesh_get_state(), MESH_STATE_ON);

        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_US_915), ERROR_NONE);
        CHECK(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        CHECK_EQ(mesh_set_preset(nullptr, "Wide"), ERROR_NONE);
        CHECK(waitFor([] {
            int32_t bandwidth = 0;
            return radio_get_parameter(&local, RADIO_PARAMETER_BANDWIDTH, &bandwidth) == ERROR_NONE && bandwidth == 500000;
        }));
        REQUIRE_EQ(mesh_set_preset(nullptr, "Default"), ERROR_NONE);
    }

    SUBCASE("a path hash size outside the range is rejected") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        MeshNetworkSettings settings = { .path_hash_size = 4 };
        CHECK_EQ(mesh_set_network_settings(nullptr, &settings), ERROR_INVALID_ARGUMENT);
        settings.path_hash_size = -1;
        CHECK_EQ(mesh_set_network_settings(nullptr, &settings), ERROR_INVALID_ARGUMENT);
        MeshNetworkSettings stored = { .path_hash_size = 9 };
        CHECK_EQ(mesh_get_network_settings(nullptr, &stored), ERROR_NONE);
        CHECK_EQ(stored.path_hash_size, 0);

        settings.path_hash_size = MESH_PATH_HASH_SIZE_MAX;
        CHECK_EQ(mesh_set_network_settings(nullptr, &settings), ERROR_NONE);
        MeshNetworkSettings parameters = {};
        CHECK_EQ(mesh_get_network_parameters(nullptr, &parameters), ERROR_NONE);
        CHECK_EQ(parameters.path_hash_size, MESH_PATH_HASH_SIZE_MAX);
        settings.path_hash_size = 0;
        CHECK_EQ(mesh_set_network_settings(nullptr, &settings), ERROR_NONE);
    }

    SUBCASE("a preset reports the region it needs") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        RadioRegion region = RADIO_REGION_UNSET;
        CHECK_EQ(mesh_get_preset_region(nullptr, "Other", &region), ERROR_NONE);
        CHECK_EQ(region, RADIO_REGION_US_915);
        CHECK_EQ(mesh_get_preset_region(nullptr, "Default", &region), ERROR_NONE);
        CHECK_EQ(region, RADIO_REGION_EU_868);
        CHECK_EQ(mesh_get_preset_region(nullptr, "Missing", &region), ERROR_NOT_FOUND);
    }

    SUBCASE("the power is limited to what the band of the channel allows") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        // 869.525 MHz is in the 27 dBm band of EU_868, and 868.1 MHz in the 14 dBm band
        MeshRadioSettings settings = { .power = 40 };
        CHECK_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_OUT_OF_RANGE);
        settings = { .frequency = 868100000, .power = 20 };
        CHECK_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_OUT_OF_RANGE);

        settings = { .power = 27 };
        REQUIRE_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        int32_t power = 0;
        CHECK_EQ(radio_get_parameter(&local, RADIO_PARAMETER_POWER, &power), ERROR_NONE);
        CHECK_EQ(power, 27);

        settings = { .frequency = 868100000, .power = 14 };
        REQUIRE_EQ(mesh_set_radio_settings(nullptr, &settings), ERROR_NONE);
        CHECK(waitFor([] {
            int32_t current = 0;
            return radio_get_parameter(&local, RADIO_PARAMETER_POWER, &current) == ERROR_NONE && current == 14;
        }));
        CHECK_EQ(mesh_get_state(), MESH_STATE_ON);

        // Without a setting, the power of the preset is limited to the band, here 14 dBm of the preset to 14 dBm
        const MeshRadioSettings none = {};
        REQUIRE_EQ(mesh_set_radio_settings(nullptr, &none), ERROR_NONE);
    }

    SUBCASE("a new node name is announced by the backend") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        // Without a chosen name, a random one is made up once
        char generated[MESH_NAME_MAX_LENGTH + 1];
        CHECK_EQ(mesh_get_node_name(generated, sizeof(generated)), ERROR_NONE);
        const std::string generatedName = generated;
        REQUIRE_EQ(generatedName.size(), std::string("TactilityUser-").size() + 8);
        CHECK_EQ(generatedName.substr(0, 14), "TactilityUser-");
        CHECK_EQ(generatedName.substr(14).find_first_not_of("0123456789abcdef"), std::string::npos);
        // The service keeps its settings for the whole process, so the data folder of this test is read directly
        MeshSettings first;
        MeshSettings second;
        mesh_settings_load(&first);
        mesh_settings_load(&second);
        CHECK_EQ(std::string(first.node_name).substr(0, 14), "TactilityUser-");
        CHECK_EQ(std::string(first.node_name), std::string(second.node_name));

        const int before = nameChangeCount;
        CHECK_EQ(mesh_set_node_name(""), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(mesh_set_node_name("Ken's deck"), ERROR_NONE);
        char name[MESH_NAME_MAX_LENGTH + 1];
        CHECK_EQ(mesh_get_node_name(name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "Ken's deck");
        CHECK(waitFor([before] { return nameChangeCount > before; }));
    }

    SUBCASE("telemetry is requested, kept per node and only shared with permission") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        CHECK(mesh_supports(MESH_FEATURE_TELEMETRY));

        TaskEventGroup group {};
        task_event_group_construct(&group);
        MeshEventSubscription meshEvents {};
        REQUIRE_EQ(mesh_event_subscribe(&meshEvents, &group), ERROR_NONE);

        const MeshAddress located = { .length = 1, .bytes = { 0x44 } };
        MeshTelemetry telemetry {};
        CHECK_EQ(mesh_get_telemetry(&located, &telemetry), ERROR_NOT_FOUND);
        REQUIRE_EQ(mesh_request_telemetry(&located), ERROR_NONE);
        MeshEvent event {};
        bool reported = false;
        CHECK(waitFor([&] {
            while (mesh_event_poll(&meshEvents, &event) == ERROR_NONE) {
                reported |= event.type == MESH_EVENT_TELEMETRY && event.frame.from.bytes[0] == 0x44;
            }
            return reported;
        }));
        REQUIRE_EQ(mesh_get_telemetry(&located, &telemetry), ERROR_NONE);
        CHECK_EQ(telemetry.fields, MESH_TELEMETRY_BATTERY_VOLTAGE | MESH_TELEMETRY_LOCATION | MESH_TELEMETRY_ALTITUDE);
        CHECK_EQ(telemetry.latitude, 520000000);
        CHECK_EQ(telemetry.altitude, 12);
        CHECK_EQ(telemetry.battery_millivolts, 3700u);

        // Nothing is shared with a node that isn't a contact, nor without permission or while sharing is disabled
        const MeshAddress peer = { .length = 1, .bytes = { 0x45 } };
        CHECK_FALSE(mesh_is_telemetry_sharing_enabled());
        REQUIRE_EQ(mesh_request_telemetry(&peer), ERROR_NONE);
        CHECK_EQ(lastPermissions.load(), 0u);
        REQUIRE_EQ(mesh_add_contact(&peer, "peer"), ERROR_NONE);
        CHECK_EQ(mesh_get_contact_telemetry_sharing(&peer), 0u);
        REQUIRE_EQ(mesh_set_contact_telemetry_sharing(&peer, MESH_TELEMETRY_PERMISSION_BASE | MESH_TELEMETRY_PERMISSION_LOCATION), ERROR_NONE);
        CHECK_EQ(mesh_get_contact_telemetry_sharing(&peer), (uint32_t)(MESH_TELEMETRY_PERMISSION_BASE | MESH_TELEMETRY_PERMISSION_LOCATION));
        REQUIRE_EQ(mesh_request_telemetry(&peer), ERROR_NONE);
        CHECK_EQ(lastPermissions.load(), 0u);
        REQUIRE_EQ(mesh_set_telemetry_sharing_enabled(true), ERROR_NONE);
        CHECK(mesh_is_telemetry_sharing_enabled());
        REQUIRE_EQ(mesh_request_telemetry(&peer), ERROR_NONE);
        CHECK_EQ(lastPermissions.load(), (uint32_t)(MESH_TELEMETRY_PERMISSION_BASE | MESH_TELEMETRY_PERMISSION_LOCATION));

        // Saving an older copy of the settings doesn't change telemetry sharing
        MeshSettings older {};
        mesh_settings_load(&older);
        older.telemetry_sharing = false;
        REQUIRE_EQ(mesh_settings_save(&older), ERROR_NONE);
        MeshSettings reloaded {};
        mesh_settings_load(&reloaded);
        CHECK(reloaded.telemetry_sharing);

        // A later report without a location keeps the location that was reported before
        REQUIRE_EQ(mesh_get_telemetry(&located, &telemetry), ERROR_NONE);
        CHECK_NE(telemetry.fields & MESH_TELEMETRY_LOCATION, 0u);

        // The permissions are stored, and a removed contact loses them
        std::string stored;
        mesh_settings_load_sharing([](const char* token, uint32_t permissions, void* context) {
            *static_cast<std::string*>(context) += std::string(token) + "=" + std::to_string(permissions) + ";";
        }, &stored);
        CHECK_EQ(stored, "loopback.p45=3;");
        REQUIRE_EQ(mesh_remove_contact(&peer), ERROR_NONE);
        CHECK_EQ(mesh_get_contact_telemetry_sharing(&peer), 0u);
        REQUIRE_EQ(mesh_set_telemetry_sharing_enabled(false), ERROR_NONE);

        mesh_event_unsubscribe(&meshEvents);
        task_event_group_destruct(&group);
    }

    SUBCASE("the radio can be selected") {
        static Device espNow { .name = "radio_espnow", .config = nullptr, .parent = nullptr };
        espNowFake = {};
        REQUIRE_EQ(driver_construct_add(&espNowDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&espNow, "mesh_test,espnow"), ERROR_NONE);
        REQUIRE_EQ(device_start(&espNow), ERROR_NONE);
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        // The default is the first radio that isn't ESP-NOW
        CHECK_EQ(mesh_get_radio_count(), 3);
        char name[MESH_NAME_MAX_LENGTH + 1];
        CHECK_EQ(mesh_get_radio_name(2, name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "radio_espnow");
        CHECK_EQ(mesh_get_radio_name(3, name, sizeof(name)), ERROR_NOT_FOUND);
        MeshRadioKind kind;
        CHECK_EQ(mesh_get_radio_kind(0, &kind), ERROR_NONE);
        CHECK_EQ(kind, MESH_RADIO_LORA);
        CHECK_EQ(mesh_get_radio_kind(2, &kind), ERROR_NONE);
        CHECK_EQ(kind, MESH_RADIO_ESPNOW);
        CHECK_EQ(mesh_get_radio_kind(3, &kind), ERROR_NOT_FOUND);
        CHECK_EQ(mesh_get_radio(name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "radio_local");
        CHECK_EQ(mesh_get_preset_count(nullptr), 3);
        CHECK_FALSE(espNowFake.enabled);

        CHECK_EQ(mesh_set_radio("missing"), ERROR_NOT_FOUND);

        // A radio that doesn't do LoRa gets the ESP-NOW profile of the backend, and has no presets
        REQUIRE_EQ(mesh_set_radio("radio_espnow"), ERROR_NONE);
        CHECK(waitFor([] { return espNowFake.enabled && mesh_get_state() == MESH_STATE_ON; }));
        CHECK_EQ(espNowFake.modulation, RADIO_MODULATION_ESPNOW);
        CHECK_EQ(espNowFake.channel, 6);
        CHECK_EQ(espNowFake.power, 20);
        CHECK_EQ(mesh_get_radio(name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "radio_espnow");
        CHECK_EQ(mesh_get_preset_count(nullptr), 0);
        CHECK_EQ(radio_acquire(&local, "someone-else"), ERROR_NONE);
        CHECK_EQ(radio_release(&local), ERROR_NONE);

        // Back to the default
        REQUIRE_EQ(mesh_set_radio(""), ERROR_NONE);
        CHECK(waitFor([] { return !espNowFake.enabled && mesh_get_state() == MESH_STATE_ON; }));
        CHECK_EQ(mesh_get_radio(name, sizeof(name)), ERROR_NONE);
        CHECK_EQ(std::string(name), "radio_local");
        CHECK_EQ(mesh_get_preset_count(nullptr), 3);

        REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE_EQ(radio_set_region(&espNow, RADIO_REGION_UNSET), ERROR_NONE);
        REQUIRE_EQ(device_stop(&espNow), ERROR_NONE);
        REQUIRE_EQ(device_remove(&espNow), ERROR_NONE);
        REQUIRE_EQ(device_destruct(&espNow), ERROR_NONE);
        REQUIRE_EQ(driver_remove_destruct(&espNowDriver), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    }

    SUBCASE("concurrent synchronous calls finish") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        const auto caller = [](void*) -> int32_t {
            for (int i = 0; i < 200; i++) {
                MeshChannel channels[1];
                size_t count = 0;
                mesh_get_channels(channels, 1, &count);
                mesh_get_state();
            }
            return 0;
        };
        Thread* threads[4];
        for (auto& thread : threads) {
            thread = thread_alloc_full("mesh_caller", 4096, caller, nullptr, -1);
            REQUIRE_EQ(thread_start(thread), ERROR_NONE);
        }
        for (auto* thread : threads) {
            CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(5000), 1), ERROR_NONE);
            thread_free(thread);
        }
    }

    SUBCASE("a frame is retried while the channel is busy, unless it was cancelled") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        MeshInfo before;
        REQUIRE_EQ(mesh_get_info(&before), ERROR_NONE);

        // A short busy period, like a packet that the radio receives, doesn't make the frame fail
        mock_radio_set_busy_for(&local, 500);
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(nullptr, 3, "after busy", &seq), ERROR_NONE);
        CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_SENT; }));

        // Only the attempt that was sent counts for the duty cycle
        MeshRadioProfile profile;
        loopbackGetRadioProfile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, 0, &profile);
        MeshInfo sent;
        REQUIRE_EQ(mesh_get_info(&sent), ERROR_NONE);
        CHECK_EQ(sent.airtime_used_ms - before.airtime_used_ms, mesh_airtime_estimate_ms(profile, 1 + strlen("after busy")));

        // A frame is tried until the limit of 1 second in short_channel_busy_limit.cpp, and then counts as one failed frame
        reportBusy = true;
        busyCount = 0;
        const int64_t busyStartMs = get_micros_since_boot() / 1000;
        REQUIRE_EQ(mesh_send_text(nullptr, 3, "busy", &seq), ERROR_NONE);
        CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_FAILED; }));
        CHECK_GE(get_micros_since_boot() / 1000 - busyStartMs, 1000);
        // The number of attempts depends on the load of the computer
        CHECK_GT(busyCount, 1);
        MeshInfo after;
        REQUIRE_EQ(mesh_get_info(&after), ERROR_NONE);
        CHECK_EQ(after.frames_failed, before.frames_failed + 1);

        busyCount = 0;
        cancelWhileTransmitting = true;
        REQUIRE_EQ(mesh_send_text(nullptr, 3, "cancelled", &seq), ERROR_NONE);
        CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_FAILED; }));
        delay_millis(300);
        CHECK_EQ(busyCount, 1);
        REQUIRE_EQ(mesh_get_info(&after), ERROR_NONE);
        CHECK_EQ(after.frames_failed, before.frames_failed + 1);

        cancelWhileTransmitting = false;

        // The backend can report a message before it hears that it was cancelled
        REQUIRE_EQ(mesh_send_text(nullptr, 3, "late report", &seq), ERROR_NONE);
        reportAfterCancel = true;
        REQUIRE_EQ(mesh_cancel(seq), ERROR_NONE);
        CHECK(waitFor([] { return !reportAfterCancel; }));
        CHECK_EQ(getDelivery(seq), MESH_DELIVERY_CANCELLED);

        reportBusy = false;
    }

    SUBCASE("messages are stored before the power goes") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
        for (const PowerAction action : { POWER_ACTION_RESTART, POWER_ACTION_POWER_OFF, POWER_ACTION_DEEP_SLEEP }) {
            const std::string text = "before action " + std::to_string(action);
            uint32_t seq = 0;
            REQUIRE_EQ(mesh_send_text(nullptr, 3, text.c_str(), &seq), ERROR_NONE);

            // The RAM is kept, so the message can wait
            emitPowerPrepare(POWER_ACTION_LIGHT_SLEEP);
            CHECK_FALSE(isTextStored(text.c_str()));

            emitPowerPrepare(action);
            CHECK(isTextStored(text.c_str()));
        }

        // A stopped service has nothing to store
        REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
        emitPowerPrepare(POWER_ACTION_RESTART);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
    }

    SUBCASE("messages travel both ways") {
        REQUIRE_EQ(radio_set_region(&local, RADIO_REGION_EU_868), ERROR_NONE);
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));

        char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
        CHECK_EQ(mesh_get_backend(backend, sizeof(backend)), ERROR_NONE);
        CHECK_EQ(std::string(backend), "loopback");

        // The service owns the radio
        CHECK_EQ(radio_acquire(&local, "someone-else"), ERROR_RESOURCE_BUSY);

        // Tune the remote radio like the backend profile
        MeshRadioProfile profile;
        loopbackGetRadioProfile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, 0, &profile);
        REQUIRE_EQ(radio_set_modulation(&remote, profile.modulation), ERROR_NONE);
        radio_set_parameter(&remote, RADIO_PARAMETER_FREQUENCY, profile.frequency);
        radio_set_parameter(&remote, RADIO_PARAMETER_BANDWIDTH, profile.bandwidth);
        radio_set_parameter(&remote, RADIO_PARAMETER_SPREADING_FACTOR, profile.spreading_factor);
        radio_set_parameter(&remote, RADIO_PARAMETER_SYNC_WORD, profile.sync_word);
        REQUIRE_EQ(radio_set_enabled(&remote, true), ERROR_NONE);

        TaskEventGroup group {};
        task_event_group_construct(&group);
        static EventSubscription* remoteRx = nullptr;
        REQUIRE_EQ(event_subscribe_queue(radio_rx_event_channel(), &remote, &group, RADIO_RX_EVENT_QUEUE_CAPACITY, &remoteRx), ERROR_NONE);
        MeshEventSubscription meshEvents {};
        REQUIRE_EQ(mesh_event_subscribe(&meshEvents, &group), ERROR_NONE);

        // Outgoing
        uint32_t seq = 0;
        REQUIRE_EQ(mesh_send_text(nullptr, 3, "hello mesh", &seq), ERROR_NONE);
        CHECK(waitFor([seq] { return getDelivery(seq) == MESH_DELIVERY_SENT; }));

        static RadioRxEvent rxEvent;
        REQUIRE_EQ(event_poll(remoteRx, nullptr, &rxEvent, sizeof(rxEvent), nullptr), ERROR_NONE);
        CHECK_EQ(rxEvent.data[0], 3);
        CHECK_EQ(std::string(reinterpret_cast<const char*>(rxEvent.data + 1), rxEvent.length - 1), "hello mesh");

        // Incoming
        const uint8_t reply[] = { 3, 'h', 'i', '!' };
        REQUIRE_EQ(radio_transmit(&remote, reply, sizeof(reply), nullptr), ERROR_NONE);
        MeshMessage history[4];
        size_t count = 0;
        CHECK(waitFor([&] {
            return mesh_history_get(0, history, 4, &count) == ERROR_NONE && count == 2;
        }));
        CHECK_FALSE(history[0].outgoing);
        CHECK_EQ(std::string(history[0].text), "hi!");
        CHECK_EQ(std::string(history[0].sender_name), "peer");
        CHECK_EQ(history[0].channel, 3);
        CHECK_EQ(history[0].delivery, MESH_DELIVERY_RECEIVED);
        CHECK(history[1].outgoing);

        MeshNode nodes[4];
        CHECK_EQ(mesh_get_nodes(nodes, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 1);
        CHECK_EQ(std::string(nodes[0].name), "peer");

        // Events: state, message, delivery and node events were queued
        MeshEvent event {};
        bool sawMessage = false;
        bool sawDelivery = false;
        while (mesh_event_poll(&meshEvents, &event) == ERROR_NONE) {
            sawMessage |= event.type == MESH_EVENT_MESSAGE;
            sawDelivery |= event.type == MESH_EVENT_DELIVERY;
        }
        CHECK(sawMessage);
        CHECK(sawDelivery);

        // Frames that aren't messages are only reported as events
        const uint8_t unreadable[] = { UNREADABLE_CHANNEL, 1, 2, 3, 4 };
        REQUIRE_EQ(radio_transmit(&remote, unreadable, sizeof(unreadable), nullptr), ERROR_NONE);
        const uint8_t advert[] = { ADVERT_CHANNEL };
        REQUIRE_EQ(radio_transmit(&remote, advert, sizeof(advert), nullptr), ERROR_NONE);
        bool sawUnreadable = false;
        bool sawAdvert = false;
        CHECK(waitFor([&] {
            while (mesh_event_poll(&meshEvents, &event) == ERROR_NONE) {
                if (event.type == MESH_EVENT_FRAME && event.frame.kind == MESH_FRAME_UNREADABLE) {
                    sawUnreadable = event.frame.length == sizeof(unreadable);
                }
                if (event.type == MESH_EVENT_FRAME && event.frame.kind == MESH_FRAME_ADVERT) {
                    sawAdvert = std::string(event.frame.name) == "advertiser" && event.frame.from.bytes[0] == 0x43;
                }
            }
            return sawUnreadable && sawAdvert;
        }));
        CHECK(mesh_history_get(0, history, 4, &count) == ERROR_NONE);
        CHECK_EQ(count, 2);

        // The sender of the incoming message was saved as a contact
        MeshContact contacts[4];
        REQUIRE_EQ(mesh_get_contacts(contacts, 4, &count), ERROR_NONE);
        REQUIRE_EQ(count, 1);
        CHECK_EQ(std::string(contacts[0].name), "peer");
        CHECK_EQ(std::string(contacts[0].backend), "loopback");

        // Contacts can be added, renamed and removed
        const MeshAddress alice = { .length = 1, .bytes = { 0x50 } };
        const MeshAddress unknown = { .length = 1, .bytes = { 0x51 } };
        const MeshAddress tooLong = { .length = 2, .bytes = { 0x52, 0x53 } };
        CHECK_EQ(mesh_add_contact(&tooLong, "bad"), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(mesh_add_contact(&alice, "alice"), ERROR_NONE);
        CHECK_EQ(mesh_add_contact(&alice, nullptr), ERROR_NONE);
        CHECK_EQ(mesh_add_contact(&unknown, nullptr), ERROR_NONE);
        REQUIRE_EQ(mesh_get_contacts(contacts, 4, &count), ERROR_NONE);
        REQUIRE_EQ(count, 3);
        CHECK_EQ(std::string(contacts[1].name), "alice");
        // Without a name the address identifies the contact
        CHECK_EQ(std::string(contacts[2].name), "51");

        // Conversations only hold their own messages
        uint32_t directSeq = 0;
        uint32_t channelSeq = 0;
        REQUIRE_EQ(mesh_send_text(&alice, 0, "hi alice", &directSeq), ERROR_NONE);
        REQUIRE_EQ(mesh_send_text(nullptr, 5, "hello channel", &channelSeq), ERROR_NONE);
        MeshMessage conversation[4];
        CHECK_EQ(mesh_conversation_get(&alice, 0, 0, conversation, 4, &count), ERROR_NONE);
        REQUIRE_EQ(count, 1);
        CHECK_EQ(conversation[0].seq, directSeq);
        CHECK_EQ(std::string(conversation[0].text), "hi alice");
        CHECK_EQ(mesh_conversation_get(nullptr, 5, 0, conversation, 4, &count), ERROR_NONE);
        REQUIRE_EQ(count, 1);
        CHECK_EQ(conversation[0].seq, channelSeq);
        CHECK_EQ(mesh_conversation_get(nullptr, 6, 0, conversation, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 0);
        CHECK_EQ(mesh_conversation_get(&unknown, 0, 0, conversation, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 0);
        // The delivery state shows how far the message got
        CHECK(waitFor([directSeq] { return getDelivery(directSeq) == MESH_DELIVERY_SENT; }));

        // The URI of a saved contact and of this node come from the backend
        char uri[64];
        CHECK_EQ(mesh_get_contact_uri(&alice, uri, sizeof(uri)), ERROR_NONE);
        CHECK_EQ(std::string(uri), "loopback://alice/50");
        CHECK_EQ(mesh_get_contact_uri(nullptr, uri, sizeof(uri)), ERROR_NONE);
        CHECK_EQ(std::string(uri).substr(0, 11), "loopback://");
        CHECK_EQ(mesh_get_contact_uri(&unknown, uri, sizeof(uri)), ERROR_NONE);
        const MeshAddress stranger = { .length = 1, .bytes = { 0x77 } };
        CHECK_EQ(mesh_get_contact_uri(&stranger, uri, sizeof(uri)), ERROR_NOT_FOUND);

        CHECK_EQ(mesh_remove_contact(&alice), ERROR_NONE);
        CHECK_EQ(mesh_remove_contact(&alice), ERROR_NOT_FOUND);
        REQUIRE_EQ(mesh_get_contacts(contacts, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 2);
        // The messages remain
        CHECK_EQ(mesh_conversation_get(&alice, 0, 0, conversation, 4, &count), ERROR_NONE);
        CHECK_EQ(count, 1);

        // The loopback backend has no channels
        CHECK_EQ(mesh_remove_channel(0), ERROR_NOT_SUPPORTED);
        CHECK_EQ(mesh_remove_channel(2), ERROR_NOT_SUPPORTED);

        CHECK_EQ(mesh_cancel(seq), ERROR_INVALID_STATE);
        CHECK_EQ(mesh_raw_send("other", reply, sizeof(reply)), ERROR_INVALID_STATE);
        CHECK_EQ(mesh_raw_send("loopback", reply, sizeof(reply)), ERROR_NONE);
        // The loopback backend can't share channels
        char channelUri[64];
        CHECK_EQ(mesh_get_channel_uri(0, channelUri, sizeof(channelUri)), ERROR_NOT_SUPPORTED);
        // The frames leave the backend's queue
        CHECK(waitFor([] {
            MeshInfo info;
            return mesh_get_info(&info) == ERROR_NONE && info.tx_queue_length == 0 && info.frames_sent > 0;
        }));

        CHECK_EQ(mesh_event_unsubscribe(&meshEvents), ERROR_NONE);
        CHECK_EQ(event_unsubscribe(remoteRx), ERROR_NONE);
        task_event_group_destruct(&group);
    }

    CHECK_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
    CHECK_EQ(mesh_get_state(), MESH_STATE_OFF);
    // Released on stop
    CHECK_EQ(radio_acquire(&local, "someone-else"), ERROR_NONE);
    CHECK_EQ(radio_release(&local), ERROR_NONE);

    CHECK_EQ(service_manager_remove(MESH_SERVICE_ID), ERROR_NONE);
    CHECK_EQ(mesh_backend_unregister(&loopbackApi), ERROR_NONE);
    radio_set_region(&local, RADIO_REGION_UNSET);
    radio_set_enabled(&remote, false);
    device_stop(&remote);
    device_stop(&local);
    device_remove(&remote);
    device_remove(&local);
    device_destruct(&remote);
    device_destruct(&local);
    paths_set_root_path_override(nullptr);
}

TEST_CASE("legacy mesh settings belong to the backend that owned them") {
    char dataPath[] = "/tmp/mesh_settings_test_XXXXXX";
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);

    char directory[FILE_MAX_PATH_STRING_LENGTH];
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(service_paths_get_user_data_directory(MESH_SERVICE_ID, directory, sizeof(directory)), ERROR_NONE);
    REQUIRE_EQ(service_paths_get_user_data_path(MESH_SERVICE_ID, "settings.properties", path, sizeof(path)), ERROR_NONE);
    REQUIRE_EQ(directory_make(directory, true), ERROR_NONE);
    PropertiesFile* file = properties_file_open(path);
    REQUIRE_NE(file, nullptr);
    properties_file_set(file, "preset", "Other");
    properties_file_set(file, "power", "7");
    REQUIRE_EQ(properties_file_close(file), ERROR_NONE);

    CHECK_EQ(mesh_settings_migrate_legacy("first"), ERROR_NONE);
    // A second call, for any backend, moves nothing
    CHECK_EQ(mesh_settings_migrate_legacy("second"), ERROR_NONE);

    MeshBackendSettings first = {};
    CHECK_EQ(mesh_settings_load_backend("first", &first), ERROR_NONE);
    CHECK_EQ(std::string(first.preset), "Other");
    CHECK_EQ(first.radio_settings.power, 7);

    MeshBackendSettings second = {};
    mesh_settings_load_backend("second", &second);
    CHECK_EQ(std::string(second.preset), "");
    CHECK_EQ(second.radio_settings.power, 0);

    paths_set_root_path_override(nullptr);
}

TEST_CASE("saving settings of two backends at the same time keeps both") {
    char dataPath[] = "/tmp/mesh_settings_test_XXXXXX";
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);

    constexpr int ROUNDS = 40;
    const auto save = [](void* backend) -> int32_t {
        for (int i = 1; i <= ROUNDS; i++) {
            MeshBackendSettings settings = {};
            settings.radio_settings.power = i;
            if (mesh_settings_save_backend(static_cast<const char*>(backend), &settings) != ERROR_NONE) {
                return 1;
            }
        }
        return 0;
    };
    Thread* threads[2] = {
        thread_alloc_full("save_first", 8192, save, const_cast<char*>("first"), -1),
        thread_alloc_full("save_second", 8192, save, const_cast<char*>("second"), -1),
    };
    for (auto* thread : threads) {
        REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    }
    for (auto* thread : threads) {
        CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(10000), 1), ERROR_NONE);
        thread_free(thread);
    }

    // Both threads finished and neither one's keys were lost. The race that the file lock prevents is too narrow to fail reliably without it.
    MeshBackendSettings loaded = {};
    mesh_settings_load_backend("first", &loaded);
    CHECK_EQ(loaded.radio_settings.power, ROUNDS);
    mesh_settings_load_backend("second", &loaded);
    CHECK_EQ(loaded.radio_settings.power, ROUNDS);

    paths_set_root_path_override(nullptr);
}

TEST_CASE("a new channel doesn't get the messages, mute setting and unread count of a channel that was left") {
    char dataPath[] = "/tmp/mesh_channels_test_XXXXXX";
    REQUIRE_NE(mkdtemp(dataPath), nullptr);
    paths_set_root_path_override(dataPath);
    static Device radio { .name = "channels_radio", .config = nullptr, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&radio, "mock,radio"), ERROR_NONE);
    REQUIRE_EQ(device_start(&radio), ERROR_NONE);
    REQUIRE_EQ(radio_set_region(&radio, RADIO_REGION_EU_868), ERROR_NONE);

    static MeshBackendApi api = loopbackApi;
    api.id = "channels";
    api.set_channel = channelsSet;
    api.remove_channel = channelsRemove;
    api.send_raw = channelsSendRaw;
    api.features |= MESH_FEATURE_FIXED_PRIMARY_CHANNEL;
    REQUIRE_EQ(mesh_backend_register(&api), ERROR_NONE);
    REQUIRE_EQ(service_manager_add(&mesh_service_manifest, false), ERROR_NONE);
    REQUIRE_EQ(mesh_set_backend("channels"), ERROR_NONE);
    const auto start = [] {
        REQUIRE_EQ(service_manager_start(MESH_SERVICE_ID), ERROR_NONE);
        REQUIRE(waitFor([] { return mesh_get_state() == MESH_STATE_ON; }));
    };

    // Without a list of channels everything is stored by index, like older versions do
    start();
    receiveOnChannel(1, "family 1");
    receiveOnChannel(2, "left before");
    REQUIRE_EQ(mesh_set_conversation_notifications(nullptr, 1, false), ERROR_NONE);
    REQUIRE_EQ(mesh_set_conversation_notifications(nullptr, 2, false), ERROR_NONE);
    REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);

    // Two channels with the same name were counted apart
    start();
    receiveOnChannel(3, "same 1");
    receiveOnChannel(4, "same 2");
    receiveOnChannel(4, "same 3");
    REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);

    api.get_channels = channelsGet;
    channels.assign(2, MeshChannel {});
    strcpy(channels[0].name, "Public");
    channels[1].index = 1;
    strcpy(channels[1].name, "#family");
    for (const uint8_t index : { 3, 4 }) {
        MeshChannel channel {};
        channel.index = index;
        strcpy(channel.name, "#same");
        channels.push_back(channel);
    }
    // The channels are only known when the backend runs
    CHECK_EQ(mesh_set_conversation_notifications(nullptr, 1, true), ERROR_INVALID_STATE);
    start();
    CHECK_EQ(mesh_set_conversation_notifications(nullptr, 5, false), ERROR_NOT_FOUND);
    CHECK_EQ(mesh_get_unread(nullptr, 3), 3);
    mesh_mark_read(nullptr, 4);
    CHECK_EQ(mesh_get_unread(nullptr, 3), 0);
    REQUIRE_EQ(mesh_remove_channel(3), ERROR_NONE);
    REQUIRE_EQ(mesh_remove_channel(4), ERROR_NONE);
    CHECK_EQ(textsOf(1), "family 1");
    CHECK_FALSE(mesh_get_conversation_notifications(nullptr, 1));
    CHECK_EQ(mesh_get_unread(nullptr, 1), 1);
    REQUIRE_EQ(joinChannel(2, "#new"), ERROR_NONE);
    CHECK_EQ(textsOf(2), "");
    CHECK(mesh_get_conversation_notifications(nullptr, 2));
    CHECK_EQ(mesh_get_unread(nullptr, 2), 0);
    REQUIRE_EQ(mesh_remove_channel(2), ERROR_NONE);

    receiveOnChannel(1, "family 2");
    CHECK_EQ(mesh_get_unread(nullptr, 1), 2);
    REQUIRE_EQ(mesh_remove_channel(1), ERROR_NONE);
    uint32_t seq = 0;
    CHECK_EQ(mesh_send_text(nullptr, 1, "nobody", &seq), ERROR_NOT_FOUND);
    MeshMessage message {};
    size_t count = 0;
    REQUIRE_EQ(mesh_history_get(0, &message, 1, &count), ERROR_NONE);
    CHECK_EQ(message.channel, MESH_CHANNEL_NONE);

    REQUIRE_EQ(joinChannel(1, "#test"), ERROR_NONE);
    CHECK_EQ(textsOf(1), "");
    CHECK(mesh_get_conversation_notifications(nullptr, 1));
    CHECK_EQ(mesh_get_unread(nullptr, 1), 0);
    REQUIRE_EQ(mesh_send_text(nullptr, 1, "hello test", &seq), ERROR_NONE);
    CHECK_EQ(textsOf(1), "hello test");

    // The channel comes back on another index with its messages and mute setting, also after a restart
    REQUIRE_EQ(joinChannel(2, "#family"), ERROR_NONE);
    for (int round = 0; round < 2; round++) {
        CHECK_EQ(textsOf(2), "family 2,family 1");
        CHECK_FALSE(mesh_get_conversation_notifications(nullptr, 2));
        CHECK_EQ(mesh_get_unread(nullptr, 2), 0);
        CHECK_EQ(textsOf(1), "hello test");
        REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
        start();
    }

    // The primary channel keeps its messages when its name follows another preset
    receiveOnChannel(0, "primary");
    REQUIRE_EQ(joinChannel(0, "Renamed"), ERROR_NONE);
    CHECK_EQ(textsOf(0), "primary");

    REQUIRE_EQ(mesh_delete_conversation(nullptr, 1), ERROR_NONE);
    CHECK_EQ(textsOf(1), "");
    CHECK_EQ(textsOf(2), "family 2,family 1");

    // Channels with the same name can have another key, so a message goes out on the channel that was selected
    REQUIRE_EQ(joinChannel(3, "#family"), ERROR_NONE);
    REQUIRE_EQ(mesh_send_text(nullptr, 3, "to 3", &seq), ERROR_NONE);
    REQUIRE(waitFor([&seq] { return lastTextSeq == seq; }));
    CHECK_EQ(lastTextChannel, 3);

    // A channel that was muted by its index stays unmuted after a restart
    REQUIRE_EQ(mesh_set_conversation_notifications(nullptr, 2, true), ERROR_NONE);
    REQUIRE_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);

    // A primary channel that can be left is known by its name, like the other channels
    api.features &= ~static_cast<uint32_t>(MESH_FEATURE_FIXED_PRIMARY_CHANNEL);
    start();
    CHECK(mesh_get_conversation_notifications(nullptr, 2));
    receiveOnChannel(0, "renamed");
    REQUIRE_EQ(joinChannel(0, "#other"), ERROR_NONE);
    CHECK_EQ(textsOf(0), "");
    REQUIRE_EQ(joinChannel(0, "Renamed"), ERROR_NONE);
    CHECK_EQ(textsOf(0), "renamed");

    CHECK_EQ(service_manager_stop(MESH_SERVICE_ID), ERROR_NONE);
    CHECK_EQ(service_manager_remove(MESH_SERVICE_ID), ERROR_NONE);
    CHECK_EQ(mesh_backend_unregister(&api), ERROR_NONE);
    CHECK_EQ(device_stop(&radio), ERROR_NONE);
    CHECK_EQ(device_remove(&radio), ERROR_NONE);
    CHECK_EQ(device_destruct(&radio), ERROR_NONE);
    paths_set_root_path_override(nullptr);
    std::filesystem::remove_all(dataPath);
}
