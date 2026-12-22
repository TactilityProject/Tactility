// SPDX-License-Identifier: Apache-2.0

// Mock Bluetooth driver for the simulator: fakes a radio with a fixed list of nearby peers
// instead of talking to real hardware. Actions succeed instantly, there's no real scan, pairing
// or connection delay. Connected peers become BLE peer devices with a fake GATT database, so
// they bind to the same drivers as real ones.

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>

#include <cstring>
#include <new>

#define TAG "mock_bluetooth"

namespace {

// region GATT databases

constexpr BleUuid uuid16(uint16_t value) {
    return { { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00,
        static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8), 0x00, 0x00 } };
}

struct MockAttribute {
    uint16_t handle;
    const uint8_t* value;
    size_t length;
};

struct MockGatt {
    const BleGattService* services;
    size_t serviceCount;
    const MockAttribute* attributes;
    size_t attributeCount;
};

constexpr uint16_t UUID_HID = 0x1812;
constexpr uint16_t UUID_DEVICE_INFORMATION = 0x180A;
constexpr uint16_t UUID_BATTERY = 0x180F;
constexpr uint16_t UUID_CCCD = 0x2902;
constexpr uint16_t UUID_REPORT_REFERENCE = 0x2908;

constexpr uint8_t PNP_ID[] = { 0x02, 0x34, 0x12, 0x78, 0x56, 0x00, 0x01 };
constexpr uint8_t INPUT_REPORT_REFERENCE[] = { 0x00, 0x01 };

// HID over GATT: a report map, an input report and the PnP ID
const BleGattDescriptor HID_REPORT_DESCRIPTORS[] = {
    { uuid16(UUID_CCCD), 0x0015 },
    { uuid16(UUID_REPORT_REFERENCE), 0x0016 },
};
const BleGattCharacteristic HID_CHARACTERISTICS[] = {
    { uuid16(0x2A4B), 0x0012, BLE_GATT_PROPERTY_READ, nullptr, 0 },
    { uuid16(0x2A4D), 0x0014, BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_NOTIFY, HID_REPORT_DESCRIPTORS, 2 },
};
const BleGattCharacteristic DEVICE_INFORMATION_CHARACTERISTICS[] = {
    { uuid16(0x2A50), 0x0022, BLE_GATT_PROPERTY_READ, nullptr, 0 },
};
const BleGattService HID_SERVICES[] = {
    { uuid16(UUID_HID), HID_CHARACTERISTICS, 2 },
    { uuid16(UUID_DEVICE_INFORMATION), DEVICE_INFORMATION_CHARACTERISTICS, 1 },
};

// A boot keyboard: modifiers, a reserved byte and 6 keys
constexpr uint8_t KEYBOARD_REPORT_MAP[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x06, 0x75, 0x08,
    0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};
const MockAttribute KEYBOARD_ATTRIBUTES[] = {
    { 0x0012, KEYBOARD_REPORT_MAP, sizeof(KEYBOARD_REPORT_MAP) },
    { 0x0016, INPUT_REPORT_REFERENCE, sizeof(INPUT_REPORT_REFERENCE) },
    { 0x0022, PNP_ID, sizeof(PNP_ID) },
};

// A gamepad: 8 buttons and 2 axes
constexpr uint8_t GAMEPAD_REPORT_MAP[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xC0,
};
const MockAttribute GAMEPAD_ATTRIBUTES[] = {
    { 0x0012, GAMEPAD_REPORT_MAP, sizeof(GAMEPAD_REPORT_MAP) },
    { 0x0016, INPUT_REPORT_REFERENCE, sizeof(INPUT_REPORT_REFERENCE) },
    { 0x0022, PNP_ID, sizeof(PNP_ID) },
};

// Only a battery service
constexpr uint8_t BATTERY_LEVEL[] = { 80 };
const BleGattDescriptor BATTERY_LEVEL_DESCRIPTORS[] = {
    { uuid16(UUID_CCCD), 0x0033 },
};
const BleGattCharacteristic BATTERY_CHARACTERISTICS[] = {
    { uuid16(0x2A19), 0x0032, BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_NOTIFY, BATTERY_LEVEL_DESCRIPTORS, 1 },
};
const BleGattService BATTERY_SERVICES[] = {
    { uuid16(UUID_BATTERY), BATTERY_CHARACTERISTICS, 1 },
};
const MockAttribute BATTERY_ATTRIBUTES[] = {
    { 0x0032, BATTERY_LEVEL, sizeof(BATTERY_LEVEL) },
};

// endregion

struct MockPeerFixture {
    BtAddr addr;
    const char* name;
    int8_t rssi;
    uint16_t appearance;
    /** The advertised service */
    uint16_t service;
    MockGatt gatt;
};

const MockPeerFixture MOCK_PEERS[] = {
    { { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 }, "Mock Keyboard", -45, 0x03C1, UUID_HID, { HID_SERVICES, 2, KEYBOARD_ATTRIBUTES, 3 } },
    { { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 }, "Mock Gamepad", -60, 0x03C4, UUID_HID, { HID_SERVICES, 2, GAMEPAD_ATTRIBUTES, 3 } },
    { { 0x02, 0x00, 0x00, 0x00, 0x00, 0x03 }, "Mock Speaker", -75, 0x0841, UUID_BATTERY, { BATTERY_SERVICES, 1, BATTERY_ATTRIBUTES, 1 } },
};
constexpr size_t MOCK_PEER_COUNT = sizeof(MOCK_PEERS) / sizeof(MOCK_PEERS[0]);
constexpr const char* MOCK_DEFAULT_NAME = "Tactility";

struct MockBluetoothCtx;

/** The transport context of a peer device. It lives until the last reference to the device is released. */
struct MockPeerConnection {
    MockBluetoothCtx* owner;
    size_t index;
    /** Set when the device was removed. The owner can be gone from then on. */
    std::atomic<bool> removed { false };
};

struct MockPeerState {
    bool paired = false;
    /** Bit per BtProfileId */
    uint8_t connectedProfiles = 0;
    // The peer device while connected as central
    std::atomic<bool> deviceAdded { false };
    // From device_create(). Its release function frees the connection.
    Device* peerDevice = nullptr;
    MockPeerConnection* connection = nullptr;
};

struct MockBluetoothCtx {
    Device* device = nullptr;

    Mutex mutex {};
    BtRadioState radioState = BT_RADIO_STATE_OFF;
    bool scanning = false;
    char deviceName[BLE_DEVICE_NAME_MAX + 1] = {};
    /** Empty means "use deviceName". */
    char identity[BLE_IDENTITY_MAX + 1] = {};
    MockPeerState peers[MOCK_PEER_COUNT];

    Mutex subscriptionsMutex {};
    BtEventSubscription* subscriptions = nullptr;
};

#define GET_CTX(device) (static_cast<MockBluetoothCtx*>(device_get_driver_data(device)))

void fireEvent(MockBluetoothCtx* ctx, const BtEvent& event) {
    mutex_lock(&ctx->subscriptionsMutex);
    for (BtEventSubscription* sub = ctx->subscriptions; sub != nullptr; sub = sub->internal.next) {
        bluetooth_event_queue(sub, &event);
    }
    mutex_unlock(&ctx->subscriptionsMutex);
}

// Returns the index of the peer, or MOCK_PEER_COUNT when the address isn't a mock peer
size_t findPeer(const BtAddr addr) {
    for (size_t i = 0; i < MOCK_PEER_COUNT; i++) {
        if (memcmp(MOCK_PEERS[i].addr, addr, BT_ADDR_LEN) == 0) {
            return i;
        }
    }
    return MOCK_PEER_COUNT;
}

// Caller holds ctx->mutex
void fillPeerRecord(const MockBluetoothCtx* ctx, size_t index, BtPeerRecord* record) {
    memset(record, 0, sizeof(*record));
    memcpy(record->addr, MOCK_PEERS[index].addr, BT_ADDR_LEN);
    strncpy(record->name, MOCK_PEERS[index].name, BT_NAME_MAX);
    record->rssi = MOCK_PEERS[index].rssi;
    record->paired = ctx->peers[index].paired;
    record->connected = ctx->peers[index].connectedProfiles != 0;
    record->service_uuids[0] = uuid16(MOCK_PEERS[index].service);
    record->service_uuid_count = 1;
    record->appearance = MOCK_PEERS[index].appearance;
}

void fireRadioState(MockBluetoothCtx* ctx, BtRadioState state) {
    BtEvent event = {};
    event.type = BT_EVENT_RADIO_STATE_CHANGED;
    event.radio_state = state;
    fireEvent(ctx, event);
}

void fireProfileState(MockBluetoothCtx* ctx, size_t index, BtProfileId profile, BtProfileState state) {
    BtEvent event = {};
    event.type = BT_EVENT_PROFILE_STATE_CHANGED;
    memcpy(event.profile_state.addr, MOCK_PEERS[index].addr, BT_ADDR_LEN);
    event.profile_state.profile = profile;
    event.profile_state.state = state;
    fireEvent(ctx, event);
}

void fireConnectState(MockBluetoothCtx* ctx, size_t index) {
    BtEvent event = {};
    event.type = BT_EVENT_CONNECT_STATE_CHANGED;
    mutex_lock(&ctx->mutex);
    fillPeerRecord(ctx, index, &event.peer);
    mutex_unlock(&ctx->mutex);
    fireEvent(ctx, event);
}

// region Peer devices

error_t apiHostDisconnect(Device* device, const BtAddr addr);

bool isCentralConnected(MockBluetoothCtx* ctx, size_t index) {
    mutex_lock(&ctx->mutex);
    const bool connected = (ctx->peers[index].connectedProfiles & (1 << BT_PROFILE_CENTRAL)) != 0;
    mutex_unlock(&ctx->mutex);
    return connected;
}

error_t transportRead(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t) {
    const auto* connection = static_cast<MockPeerConnection*>(context);
    const MockGatt& gatt = MOCK_PEERS[connection->index].gatt;
    for (size_t i = 0; i < gatt.attributeCount; i++) {
        if (gatt.attributes[i].handle == handle) {
            *out_length = gatt.attributes[i].length;
            memcpy(data, gatt.attributes[i].value, std::min(capacity, gatt.attributes[i].length));
            return ERROR_NONE;
        }
    }
    return ERROR_NOT_FOUND;
}

error_t transportWrite(void*, uint16_t, const uint8_t*, size_t, bool, TickType_t) {
    return ERROR_NONE;
}

error_t transportSetNotify(void*, uint16_t, bool, TickType_t) {
    return ERROR_NONE;
}

uint16_t transportGetMtu(void*) {
    return 185;
}

error_t transportDisconnect(void* context) {
    auto* connection = static_cast<MockPeerConnection*>(context);
    if (connection->removed) {
        return ERROR_INVALID_STATE;
    }
    return apiHostDisconnect(connection->owner->device, MOCK_PEERS[connection->index].addr);
}

bool transportIsConnected(void* context) {
    auto* connection = static_cast<MockPeerConnection*>(context);
    return !connection->removed && isCentralConnected(connection->owner, connection->index);
}

error_t transportGetRssi(void* context, int8_t* out_rssi) {
    *out_rssi = MOCK_PEERS[static_cast<MockPeerConnection*>(context)->index].rssi;
    return ERROR_NONE;
}

error_t transportSetConnectionParams(void*, const BleConnectionParams*) {
    return ERROR_NONE;
}

error_t transportSetPhy(void*, uint8_t) {
    return ERROR_NONE;
}

error_t transportSetDataLength(void*, uint16_t) {
    return ERROR_NONE;
}

const BlePeerTransportApi MOCK_TRANSPORT = {
    .read = transportRead,
    .write = transportWrite,
    .set_notify = transportSetNotify,
    .get_mtu = transportGetMtu,
    .disconnect = transportDisconnect,
    .is_connected = transportIsConnected,
    .get_rssi = transportGetRssi,
    .set_connection_params = transportSetConnectionParams,
    .set_phy = transportSetPhy,
    .set_data_length = transportSetDataLength,
};

void removePeerDevice(MockBluetoothCtx* ctx, size_t index) {
    MockPeerState& state = ctx->peers[index];
    if (state.peerDevice != nullptr && device_stop_remove(state.peerDevice) == ERROR_NONE) {
        state.connection->removed = true;
        state.connection = nullptr;
        device_put(state.peerDevice);
        state.peerDevice = nullptr;
        state.deviceAdded = false;
    }
}

/** Adds the device of a peer that connected as central. Without a driver for it, it isn't added. */
error_t addPeerDevice(MockBluetoothCtx* ctx, size_t index) {
    MockPeerState& state = ctx->peers[index];
    // Still in use after a previous connection
    removePeerDevice(ctx, index);
    if (state.peerDevice != nullptr) {
        return ERROR_RESOURCE_BUSY;
    }
    auto* connection = tt::newObject<MockPeerConnection>(ctx, index);
    if (connection == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    char name[24];
    snprintf(name, sizeof(name), "mock_ble_peer%u", static_cast<unsigned>(index));
    BlePeerConfig config = {};
    memcpy(config.addr, MOCK_PEERS[index].addr, BT_ADDR_LEN);
    config.name = MOCK_PEERS[index].name;
    config.services = MOCK_PEERS[index].gatt.services;
    config.service_count = MOCK_PEERS[index].gatt.serviceCount;
    config.transport = &MOCK_TRANSPORT;
    config.transport_context = connection;
    error_t error = device_create(ctx->device, name, &config, sizeof(config), &state.peerDevice);
    if (error != ERROR_NONE) {
        tt::deleteObject(connection);
        return error;
    }
    device_set_release(state.peerDevice, [](void* context) { tt::deleteObject(static_cast<MockPeerConnection*>(context)); }, connection);
    state.connection = connection;
    error = ble_peer_add_start(state.peerDevice);
    if (error != ERROR_NONE) {
        removePeerDevice(ctx, index);
        return error;
    }
    state.deviceAdded = true;
    return ERROR_NONE;
}

// endregion

// ---- BluetoothApi ----

error_t apiGetRadioState(Device* device, BtRadioState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->radioState;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t apiSetRadioEnabled(Device* device, bool enabled) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&ctx->mutex);
    const bool changed = enabled != (ctx->radioState == BT_RADIO_STATE_ON);
    ctx->radioState = enabled ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF;
    bool disconnected[MOCK_PEER_COUNT] = {};
    if (!enabled) {
        ctx->scanning = false;
        for (size_t i = 0; i < MOCK_PEER_COUNT; i++) {
            disconnected[i] = ctx->peers[i].connectedProfiles != 0;
            ctx->peers[i].connectedProfiles = 0;
        }
    }
    mutex_unlock(&ctx->mutex);
    if (!changed) return ERROR_NONE;

    for (size_t i = 0; i < MOCK_PEER_COUNT; i++) {
        if (disconnected[i]) {
            removePeerDevice(ctx, i);
            fireConnectState(ctx, i);
        }
    }
    fireRadioState(ctx, enabled ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF);

    LOG_I(TAG, "Bluetooth radio %s (mock)", enabled ? "on" : "off");
    return ERROR_NONE;
}

error_t apiScanStart(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&ctx->mutex);
    if (ctx->radioState != BT_RADIO_STATE_ON || ctx->scanning) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    ctx->scanning = true;
    mutex_unlock(&ctx->mutex);

    BtEvent started_event = {};
    started_event.type = BT_EVENT_SCAN_STARTED;
    fireEvent(ctx, started_event);

    for (size_t i = 0; i < MOCK_PEER_COUNT; i++) {
        BtEvent found_event = {};
        found_event.type = BT_EVENT_PEER_FOUND;
        mutex_lock(&ctx->mutex);
        fillPeerRecord(ctx, i, &found_event.peer);
        mutex_unlock(&ctx->mutex);
        fireEvent(ctx, found_event);
    }

    // No real radio, so the "scan" completes instantly.
    mutex_lock(&ctx->mutex);
    ctx->scanning = false;
    mutex_unlock(&ctx->mutex);

    BtEvent finished_event = {};
    finished_event.type = BT_EVENT_SCAN_FINISHED;
    fireEvent(ctx, finished_event);

    return ERROR_NONE;
}

error_t apiScanStop(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    mutex_lock(&ctx->mutex);
    ctx->scanning = false;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

bool apiIsScanning(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return false;
    mutex_lock(&ctx->mutex);
    const bool scanning = ctx->scanning;
    mutex_unlock(&ctx->mutex);
    return scanning;
}

bool apiIsPeripheralActive(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return false;
    // The mock has no peripheral profiles, so nothing is ever serving.
    (void)ctx;
    return false;
}

error_t apiPair(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || addr == nullptr) return ERROR_INVALID_ARGUMENT;

    const size_t index = findPeer(addr);
    mutex_lock(&ctx->mutex);
    if (ctx->radioState != BT_RADIO_STATE_ON) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    if (index == MOCK_PEER_COUNT) {
        mutex_unlock(&ctx->mutex);
        return ERROR_NOT_FOUND;
    }
    ctx->peers[index].paired = true;
    mutex_unlock(&ctx->mutex);

    BtEvent event = {};
    event.type = BT_EVENT_PAIR_RESULT;
    memcpy(event.pair_result.addr, addr, BT_ADDR_LEN);
    event.pair_result.result = BT_PAIR_RESULT_SUCCESS;
    event.pair_result.profile = BT_PROFILE_CENTRAL;
    fireEvent(ctx, event);
    return ERROR_NONE;
}

error_t apiUnpair(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || addr == nullptr) return ERROR_INVALID_ARGUMENT;

    const size_t index = findPeer(addr);
    if (index == MOCK_PEER_COUNT) return ERROR_NOT_FOUND;

    removePeerDevice(ctx, index);
    mutex_lock(&ctx->mutex);
    const bool was_connected = ctx->peers[index].connectedProfiles != 0;
    ctx->peers[index].paired = false;
    ctx->peers[index].connectedProfiles = 0;
    mutex_unlock(&ctx->mutex);

    if (was_connected) fireConnectState(ctx, index);
    return ERROR_NONE;
}

error_t apiGetPairedPeers(Device* device, BtPeerRecord* out, size_t* count) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || count == nullptr) return ERROR_INVALID_ARGUMENT;

    mutex_lock(&ctx->mutex);
    size_t paired_count = 0;
    for (size_t i = 0; i < MOCK_PEER_COUNT; i++) {
        if (!ctx->peers[i].paired) continue;
        if (out != nullptr && paired_count < *count) {
            fillPeerRecord(ctx, i, &out[paired_count]);
        }
        paired_count++;
    }
    mutex_unlock(&ctx->mutex);

    // With a buffer, the count is the number of records written
    *count = out != nullptr && paired_count > *count ? *count : paired_count;
    return ERROR_NONE;
}

error_t apiHostConnect(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || addr == nullptr) return ERROR_INVALID_ARGUMENT;

    const size_t index = findPeer(addr);
    mutex_lock(&ctx->mutex);
    if (ctx->radioState != BT_RADIO_STATE_ON) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    if (index == MOCK_PEER_COUNT) {
        mutex_unlock(&ctx->mutex);
        return ERROR_NOT_FOUND;
    }
    if ((ctx->peers[index].connectedProfiles & (1 << BT_PROFILE_CENTRAL)) != 0) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    ctx->peers[index].connectedProfiles |= 1 << BT_PROFILE_CENTRAL;
    mutex_unlock(&ctx->mutex);

    // No real peer to negotiate with: the connection is made at once, and stays when a driver supports the peer
    fireProfileState(ctx, index, BT_PROFILE_CENTRAL, BT_PROFILE_STATE_CONNECTING);
    const error_t error = addPeerDevice(ctx, index);
    mutex_lock(&ctx->mutex);
    if (error == ERROR_NONE) {
        ctx->peers[index].paired = true;
    } else {
        ctx->peers[index].connectedProfiles &= ~(1 << BT_PROFILE_CENTRAL);
    }
    mutex_unlock(&ctx->mutex);
    if (error != ERROR_NONE) {
        LOG_I(TAG, "No driver for %s, disconnected", MOCK_PEERS[index].name);
        fireProfileState(ctx, index, BT_PROFILE_CENTRAL, BT_PROFILE_STATE_IDLE);
        return ERROR_NONE;
    }
    fireProfileState(ctx, index, BT_PROFILE_CENTRAL, BT_PROFILE_STATE_CONNECTED);
    fireConnectState(ctx, index);
    return ERROR_NONE;
}

error_t apiHostDisconnect(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || addr == nullptr) return ERROR_INVALID_ARGUMENT;

    const size_t index = findPeer(addr);
    if (index == MOCK_PEER_COUNT) return ERROR_NOT_FOUND;

    mutex_lock(&ctx->mutex);
    const bool was_connected = (ctx->peers[index].connectedProfiles & (1 << BT_PROFILE_CENTRAL)) != 0;
    ctx->peers[index].connectedProfiles &= ~(1 << BT_PROFILE_CENTRAL);
    mutex_unlock(&ctx->mutex);
    if (!was_connected) return ERROR_NONE;

    fireProfileState(ctx, index, BT_PROFILE_CENTRAL, BT_PROFILE_STATE_DISCONNECTING);
    removePeerDevice(ctx, index);
    fireProfileState(ctx, index, BT_PROFILE_CENTRAL, BT_PROFILE_STATE_IDLE);
    fireConnectState(ctx, index);
    return ERROR_NONE;
}

/** All mock peers are in range, so the first paired one connects at once */
error_t apiHostConnectAny(Device* device, const BtAddr* addrs, size_t count) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || (addrs == nullptr && count > 0)) return ERROR_INVALID_ARGUMENT;
    for (size_t i = 0; i < count; i++) {
        const size_t index = findPeer(addrs[i]);
        if (index == MOCK_PEER_COUNT) continue;
        mutex_lock(&ctx->mutex);
        const bool candidate = ctx->peers[index].paired && ctx->peers[index].connectedProfiles == 0;
        mutex_unlock(&ctx->mutex);
        if (candidate) {
            return apiHostConnect(device, addrs[i]);
        }
    }
    return ERROR_NOT_FOUND;
}

error_t apiGetConnectedPeers(Device* device, BtAddr* out, size_t* count) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || count == nullptr || (out == nullptr && *count > 0)) return ERROR_INVALID_ARGUMENT;
    size_t written = 0;
    mutex_lock(&ctx->mutex);
    for (size_t index = 0; index < MOCK_PEER_COUNT && written < *count; index++) {
        const MockPeerState& state = ctx->peers[index];
        if ((state.connectedProfiles & (1 << BT_PROFILE_CENTRAL)) != 0 && state.deviceAdded) {
            memcpy(out[written++], MOCK_PEERS[index].addr, sizeof(BtAddr));
        }
    }
    mutex_unlock(&ctx->mutex);
    *count = written;
    return ERROR_NONE;
}

error_t apiEventSubscribe(Device* device, BtEventSubscription* sub, TaskEventGroup* event_group) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr || event_group == nullptr) return ERROR_INVALID_ARGUMENT;

    uint32_t bit;
    error_t claim_result = task_event_group_claim_bit(event_group, &bit);
    if (claim_result != ERROR_NONE) {
        return claim_result;
    }

    mutex_lock(&ctx->subscriptionsMutex);

    // Avoid cyclic subscription list that would loop forever
    for (BtEventSubscription* existing = ctx->subscriptions; existing != nullptr; existing = existing->internal.next) {
        if (existing == sub) {
            mutex_unlock(&ctx->subscriptionsMutex);
            task_event_group_release_bit(event_group, bit);
            return ERROR_INVALID_STATE;
        }
    }

    sub->internal.event_group = event_group;
    sub->bit = bit;
    sub->internal.next = ctx->subscriptions;
    ctx->subscriptions = sub;
    mutex_unlock(&ctx->subscriptionsMutex);
    return ERROR_NONE;
}

error_t apiEventUnsubscribe(Device* device, BtEventSubscription* sub) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr) return ERROR_INVALID_ARGUMENT;

    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&ctx->subscriptionsMutex);
    for (BtEventSubscription** link = &ctx->subscriptions; *link != nullptr; link = &(*link)->internal.next) {
        if (*link == sub) {
            *link = sub->internal.next;
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&ctx->subscriptionsMutex);

    if (result == ERROR_NONE) {
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
    }
    return result;
}

error_t apiSetDeviceName(Device* device, const char* name) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || name == nullptr || strlen(name) > BLE_DEVICE_NAME_MAX) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    strncpy(ctx->deviceName, name, BLE_DEVICE_NAME_MAX);
    ctx->deviceName[BLE_DEVICE_NAME_MAX] = '\0';
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t apiGetDeviceName(Device* device, char* buf, size_t buf_len) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || buf == nullptr || buf_len == 0) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    strncpy(buf, ctx->deviceName, buf_len - 1);
    buf[buf_len - 1] = '\0';
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t apiSetIdentity(Device* device, const char* identity) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_ARGUMENT;
    if (identity != nullptr && strlen(identity) > BLE_IDENTITY_MAX) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    if (identity == nullptr || identity[0] == '\0') {
        ctx->identity[0] = '\0';
    } else {
        strncpy(ctx->identity, identity, BLE_IDENTITY_MAX);
        ctx->identity[BLE_IDENTITY_MAX] = '\0';
    }
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t apiGetIdentity(Device* device, char* buf, size_t buf_len) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || buf == nullptr || buf_len == 0) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    const char* identity = (ctx->identity[0] != '\0') ? ctx->identity : ctx->deviceName;
    strncpy(buf, identity, buf_len - 1);
    buf[buf_len - 1] = '\0';
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

const BluetoothApi mock_bluetooth_api = {
    .get_radio_state = apiGetRadioState,
    .set_radio_enabled = apiSetRadioEnabled,
    .scan_start = apiScanStart,
    .scan_stop = apiScanStop,
    .is_scanning = apiIsScanning,
    .is_peripheral_active = apiIsPeripheralActive,
    .pair = apiPair,
    .unpair = apiUnpair,
    .get_paired_peers = apiGetPairedPeers,
    .host_connect = apiHostConnect,
    .host_disconnect = apiHostDisconnect,
    .event_subscribe = apiEventSubscribe,
    .event_unsubscribe = apiEventUnsubscribe,
    .set_device_name = apiSetDeviceName,
    .get_device_name = apiGetDeviceName,
    .set_identity = apiSetIdentity,
    .get_identity = apiGetIdentity,
    .host_connect_any = apiHostConnectAny,
    .pair_respond = nullptr,
    .set_pair_agent = nullptr,
    .get_connected_peers = apiGetConnectedPeers,
};

// ---- Driver lifecycle ----
// startDevice()/stopDevice() only allocate/free this driver's bookkeeping (subscriber list
// included), so event subscribers can stay subscribed across radio on/off toggles.

error_t startDevice(Device* device) {
    auto* ctx = new(std::nothrow) MockBluetoothCtx();
    if (ctx == nullptr) return ERROR_OUT_OF_MEMORY;

    ctx->device = device;
    strncpy(ctx->deviceName, MOCK_DEFAULT_NAME, BLE_DEVICE_NAME_MAX);
    mutex_construct(&ctx->mutex);
    mutex_construct(&ctx->subscriptionsMutex);

    device_set_driver_data(device, ctx);
    return ERROR_NONE;
}

error_t stopDevice(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_NONE;

    if (ctx->radioState == BT_RADIO_STATE_ON) {
        apiSetRadioEnabled(device, false);
    }

    // Release any subscribers that never unsubscribed: device_stop() doesn't wait for apps still
    // using this device, so a later bluetooth_event_unsubscribe() would find no ctx and skip
    // releasing the bit.
    mutex_lock(&ctx->subscriptionsMutex);
    for (BtEventSubscription* sub = ctx->subscriptions; sub != nullptr;) {
        BtEventSubscription* next = sub->internal.next;
        // Force-close, don't destruct: a concurrent bluetooth_event_poll() may hold/await this
        // same lock (see BtEventSubscription::internal::closed).
        mutex_lock(&sub->internal.ring_mutex);
        sub->internal.closed = true;
        mutex_unlock(&sub->internal.ring_mutex);
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
        sub = next;
    }
    ctx->subscriptions = nullptr;
    mutex_unlock(&ctx->subscriptionsMutex);

    device_set_driver_data(device, nullptr);
    mutex_destruct(&ctx->subscriptionsMutex);
    mutex_destruct(&ctx->mutex);
    delete ctx;

    return ERROR_NONE;
}

} // namespace

extern "C" {

Driver mock_bluetooth_driver = {
    .name = "mock_bluetooth",
    .compatible = (const char*[]) { "mock,bluetooth", nullptr },
    .start_device = startDevice,
    .stop_device = stopDevice,
    .probe = nullptr,
    .api = (const void*)&mock_bluetooth_api,
    .device_type = &BLUETOOTH_TYPE,
    .internal = nullptr
};

} // extern "C"
