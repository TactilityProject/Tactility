// SPDX-License-Identifier: Apache-2.0

// Bluetooth of the Linux host, through the D-Bus API of BlueZ.
// BlueZ owns the pairings and handles HID devices (keyboards, mice) itself. Other connected
// peripherals get the driver of their services through the GATT client (bluez_gatt.cpp).
// A worker thread waits for the signals of BlueZ, turns the changes of its state into BtEvents,
// completes the pairings and connections that were started asynchronously, and answers the
// pairing agent requests.

#include "bluez_gatt.h"

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/driver_listener.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/posix_dbus.h>
#include <tactility/time.h>

#include <dbus/dbus.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#define TAG "bluez"

namespace {

constexpr auto* BLUEZ_SERVICE = "org.bluez";
constexpr auto* ADAPTER_INTERFACE = "org.bluez.Adapter1";
constexpr auto* DEVICE_INTERFACE = "org.bluez.Device1";
constexpr auto* AGENT_INTERFACE = "org.bluez.Agent1";
constexpr auto* AGENT_MANAGER_INTERFACE = "org.bluez.AgentManager1";
constexpr auto* PROPERTIES_INTERFACE = "org.freedesktop.DBus.Properties";
constexpr auto* OBJECT_MANAGER_INTERFACE = "org.freedesktop.DBus.ObjectManager";
constexpr auto* AGENT_PATH = "/org/tactility/bluez/agent";
// Keyboards accept pairing without a passkey from a host without input and output
constexpr auto* AGENT_CAPABILITY = "NoInputNoOutput";
// While a pairing agent of Tactility can show and enter passkeys
constexpr auto* AGENT_CAPABILITY_WITH_USER = "KeyboardDisplay";
constexpr auto* LEGACY_PIN_CODE = "0000";

constexpr int CALL_TIMEOUT_MS = 5000;
constexpr int PAIR_TIMEOUT_MS = 60000;
// The state is read again after signals, and at least this often
constexpr int REFRESH_INTERVAL_MS = 5000;
constexpr auto* SIGNAL_MATCH_RULE = "type='signal',sender='org.bluez'";
constexpr uint32_t SCAN_DURATION_MS = 10000;
constexpr size_t PATH_LENGTH = 128;
constexpr size_t MAX_PEERS = 64;

struct MessageDeleter {
    void operator()(DBusMessage* message) const { dbus_message_unref(message); }
};
using Message = ::std::unique_ptr<DBusMessage, MessageDeleter>;

struct BluezBoundPeer {
    BtAddr addr;
};

struct Peer {
    char path[PATH_LENGTH] = {};
    BtPeerRecord record = {};
    bool has_rssi = false;
    bool is_hid = false;
    bool services_resolved = false;
};

/** The part of the BlueZ state that the worker compares between polls */
struct Snapshot {
    bool powered = false;
    bool discovering = false;
    Peer peers[MAX_PEERS];
    size_t peer_count = 0;
};

/** A pairing or connection that BlueZ completes in the background */
struct PendingCall {
    /** Set before the call is sent, as the pairing agent can be asked before the call returns */
    bool active = false;
    DBusPendingCall* call = nullptr;
    BtAddr addr = {};
    char path[PATH_LENGTH] = {};
    bool is_pair = false;
};

/** The events of one snapshot: the radio state, and per peer a found event and a state change, or a state change when it's gone */
struct PendingEvents {
    BtEvent events[1 + 2 * MAX_PEERS];
    size_t count = 0;

    void add(const BtEvent& event) {
        if (count < std::size(events)) {
            events[count++] = event;
        }
    }
};

struct BluezCtx {
    Device* device = nullptr;
    DBusConnection* connection = nullptr;
    char adapter_path[PATH_LENGTH] = {};

    Mutex mutex {};
    Snapshot snapshot {};
    // The worker and the API calls refresh, one at a time, into this scratch snapshot
    Mutex refresh_mutex {};
    Snapshot refresh_snapshot {};
    PendingEvents refresh_events {};
    BtRadioState radio_state = BT_RADIO_STATE_OFF;
    bool scanning = false;
    TickType_t scan_start_ticks = 0;
    PendingCall pending {};

    Mutex subscriptions_mutex {};
    BtEventSubscription* subscriptions = nullptr;

    BluezGatt* gatt = nullptr;
    // The connected peers that the worker passes to the GATT client
    std::vector<std::string> connected_paths;
    std::vector<std::string> connected_names;
    std::vector<BluezConnectedPeer> connected_peers;

    // Non-HID peers that a driver bound, which subscribers learn about. Guarded by mutex.
    std::vector<BluezBoundPeer> bound_peers;

    // Guarded by mutex
    int pair_agents = 0;
    // The capabilities that the agent is registered with at BlueZ. Changed with the D-Bus lock held.
    bool agent_with_user = false;
    // A request of the pairing agent that waits for the answer of the user. Guarded by mutex.
    DBusMessage* agent_request = nullptr;
    BtAddr agent_addr = {};
    bool agent_request_is_passkey = false;

    // Wakes the worker when the connection has messages or data to send
    int wake_fd = -1;
    bool signal_filter_added = false;
    // Set when a signal tells that the state of BlueZ changed
    std::atomic<bool> dirty { true };
    // Set when a driver for peers was added, so the peers without one are tried again
    std::atomic<bool> peer_drivers_added { false };

    Thread* thread = nullptr;
    std::atomic<bool> running { false };
};

#define GET_CTX(device) (static_cast<BluezCtx*>(device_get_driver_data(device)))

// region D-Bus helpers

struct CallError {
    char name[64] = {};
    char message[96] = {};
};

Message call(DBusConnection* connection, DBusMessage* message, CallError* call_error = nullptr) {
    DBusError error;
    dbus_error_init(&error);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(connection, message, CALL_TIMEOUT_MS, &error);
    if (reply == nullptr) {
        LOG_W(TAG, "%s.%s failed: %s", dbus_message_get_interface(message), dbus_message_get_member(message), error.message);
        if (call_error != nullptr) {
            snprintf(call_error->name, sizeof(call_error->name), "%s", error.name != nullptr ? error.name : "");
            snprintf(call_error->message, sizeof(call_error->message), "%s", error.message != nullptr ? error.message : "");
        }
        dbus_error_free(&error);
    }
    dbus_message_unref(message);
    return Message(reply);
}

Message call_no_args(DBusConnection* connection, const char* path, const char* interface, const char* method) {
    return call(connection, dbus_message_new_method_call(BLUEZ_SERVICE, path, interface, method));
}

bool set_bool_property(DBusConnection* connection, const char* path, const char* interface, const char* name, bool value) {
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, path, PROPERTIES_INTERFACE, "Set");
    const dbus_bool_t dbus_value = value ? TRUE : FALSE;
    DBusMessageIter iter, variant;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &interface);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, DBUS_TYPE_BOOLEAN_AS_STRING, &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &dbus_value);
    dbus_message_iter_close_container(&iter, &variant);
    return call(connection, message) != nullptr;
}

bool set_string_property(DBusConnection* connection, const char* path, const char* interface, const char* name, const char* value) {
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, path, PROPERTIES_INTERFACE, "Set");
    DBusMessageIter iter, variant;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &interface);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value);
    dbus_message_iter_close_container(&iter, &variant);
    return call(connection, message) != nullptr;
}

bool parse_address(const char* text, BtAddr addr) {
    unsigned int bytes[BT_ADDR_LEN];
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4], &bytes[5]) != BT_ADDR_LEN) {
        return false;
    }
    for (size_t i = 0; i < BT_ADDR_LEN; i++) {
        addr[i] = static_cast<uint8_t>(bytes[i]);
    }
    return true;
}

/** The UUIDs of the HID profile (classic) and of HID over GATT (BLE) */
bool is_hid_uuid(const char* uuid) {
    return strncasecmp(uuid, "00001124-", 9) == 0 || strncasecmp(uuid, "00001812-", 9) == 0;
}

/** Reads the a{sv} properties of a Device1 into a peer */
void read_device_properties(DBusMessageIter* properties, Peer* peer) {
    while (dbus_message_iter_get_arg_type(properties) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, value;
        const char* key = nullptr;
        dbus_message_iter_recurse(properties, &entry);
        dbus_message_iter_get_basic(&entry, &key);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &value);
        const int type = dbus_message_iter_get_arg_type(&value);
        if (strcmp(key, "Address") == 0 && type == DBUS_TYPE_STRING) {
            const char* address = nullptr;
            dbus_message_iter_get_basic(&value, &address);
            parse_address(address, peer->record.addr);
        } else if (strcmp(key, "AddressType") == 0 && type == DBUS_TYPE_STRING) {
            const char* address_type = nullptr;
            dbus_message_iter_get_basic(&value, &address_type);
            peer->record.addr_type = strcmp(address_type, "random") == 0 ? 1 : 0;
        } else if (strcmp(key, "Alias") == 0 && type == DBUS_TYPE_STRING) {
            const char* alias = nullptr;
            dbus_message_iter_get_basic(&value, &alias);
            strncpy(peer->record.name, alias, BT_NAME_MAX);
        } else if (strcmp(key, "RSSI") == 0 && type == DBUS_TYPE_INT16) {
            dbus_int16_t rssi = 0;
            dbus_message_iter_get_basic(&value, &rssi);
            peer->record.rssi = static_cast<int8_t>(std::clamp<int>(rssi, -128, 127));
            peer->has_rssi = true;
        } else if (strcmp(key, "Paired") == 0 && type == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t paired = FALSE;
            dbus_message_iter_get_basic(&value, &paired);
            peer->record.paired = paired != 0;
        } else if (strcmp(key, "Connected") == 0 && type == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t connected = FALSE;
            dbus_message_iter_get_basic(&value, &connected);
            peer->record.connected = connected != 0;
        } else if (strcmp(key, "ServicesResolved") == 0 && type == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t resolved = FALSE;
            dbus_message_iter_get_basic(&value, &resolved);
            peer->services_resolved = resolved != 0;
        } else if (strcmp(key, "UUIDs") == 0 && type == DBUS_TYPE_ARRAY) {
            DBusMessageIter uuids;
            dbus_message_iter_recurse(&value, &uuids);
            while (dbus_message_iter_get_arg_type(&uuids) == DBUS_TYPE_STRING) {
                const char* uuid = nullptr;
                dbus_message_iter_get_basic(&uuids, &uuid);
                peer->is_hid = peer->is_hid || is_hid_uuid(uuid);
                BtPeerRecord& record = peer->record;
                if (record.service_uuid_count < BT_PEER_SERVICE_UUIDS_MAX &&
                    ble_uuid_parse(uuid, &record.service_uuids[record.service_uuid_count])) {
                    record.service_uuid_count++;
                }
                dbus_message_iter_next(&uuids);
            }
        } else if (strcmp(key, "Appearance") == 0 && type == DBUS_TYPE_UINT16) {
            dbus_uint16_t appearance = 0;
            dbus_message_iter_get_basic(&value, &appearance);
            peer->record.appearance = appearance;
        } else if (strcmp(key, "ManufacturerData") == 0 && type == DBUS_TYPE_ARRAY) {
            // a{qv}: the company ids with their data
            DBusMessageIter data;
            dbus_message_iter_recurse(&value, &data);
            if (dbus_message_iter_get_arg_type(&data) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter company;
                dbus_message_iter_recurse(&data, &company);
                if (dbus_message_iter_get_arg_type(&company) == DBUS_TYPE_UINT16) {
                    dbus_uint16_t id = 0;
                    dbus_message_iter_get_basic(&company, &id);
                    peer->record.has_manufacturer_data = true;
                    peer->record.manufacturer_id = id;
                }
            }
        }
        dbus_message_iter_next(properties);
    }
}

/** Reads the a{sv} properties of an Adapter1 */
void read_adapter_properties(DBusMessageIter* properties, Snapshot* snapshot) {
    while (dbus_message_iter_get_arg_type(properties) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, value;
        const char* key = nullptr;
        dbus_message_iter_recurse(properties, &entry);
        dbus_message_iter_get_basic(&entry, &key);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &value);
        if (strcmp(key, "Powered") == 0 && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t powered = FALSE;
            dbus_message_iter_get_basic(&value, &powered);
            snapshot->powered = powered != 0;
        } else if (strcmp(key, "Discovering") == 0 && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t discovering = FALSE;
            dbus_message_iter_get_basic(&value, &discovering);
            snapshot->discovering = discovering != 0;
        }
        dbus_message_iter_next(properties);
    }
}

/** Calls function(path, interface, properties) for every interface of every object in a GetManagedObjects reply */
template<typename Function>
void for_each_interface(DBusMessage* reply, Function function) {
    DBusMessageIter iter, objects;
    dbus_message_iter_init(reply, &iter);
    dbus_message_iter_recurse(&iter, &objects);
    while (dbus_message_iter_get_arg_type(&objects) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter object, interfaces;
        const char* path = nullptr;
        dbus_message_iter_recurse(&objects, &object);
        dbus_message_iter_get_basic(&object, &path);
        dbus_message_iter_next(&object);
        dbus_message_iter_recurse(&object, &interfaces);
        while (dbus_message_iter_get_arg_type(&interfaces) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter interface_entry, properties;
            const char* interface = nullptr;
            dbus_message_iter_recurse(&interfaces, &interface_entry);
            dbus_message_iter_get_basic(&interface_entry, &interface);
            dbus_message_iter_next(&interface_entry);
            dbus_message_iter_recurse(&interface_entry, &properties);
            function(path, interface, &properties);
            dbus_message_iter_next(&interfaces);
        }
        dbus_message_iter_next(&objects);
    }
}

/**
 * Reads the adapter and its devices from the objects of BlueZ (a{oa{sa{sv}}})
 * @param[in,out] adapter_path the adapter to read, or empty to find the first one
 */
bool read_objects(DBusConnection* connection, char* adapter_path, Snapshot* snapshot) {
    Message reply = call_no_args(connection, "/", OBJECT_MANAGER_INTERFACE, "GetManagedObjects");
    DBusMessageIter iter;
    if (reply == nullptr || !dbus_message_iter_init(reply.get(), &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }
    bool adapter_found = false;
    for_each_interface(reply.get(), [&](const char* path, const char* interface, DBusMessageIter* properties) {
        if (!adapter_found && strcmp(interface, ADAPTER_INTERFACE) == 0 && (adapter_path[0] == '\0' || strcmp(path, adapter_path) == 0)) {
            strncpy(adapter_path, path, PATH_LENGTH - 1);
            read_adapter_properties(properties, snapshot);
            adapter_found = true;
        }
    });
    if (!adapter_found) {
        return false;
    }
    // Only the devices of the adapter count toward the limit
    snapshot->peer_count = 0;
    const size_t adapter_length = strlen(adapter_path);
    for_each_interface(reply.get(), [&](const char* path, const char* interface, DBusMessageIter* properties) {
        if (snapshot->peer_count < MAX_PEERS && strcmp(interface, DEVICE_INTERFACE) == 0 &&
            strncmp(path, adapter_path, adapter_length) == 0 && path[adapter_length] == '/') {
            Peer& peer = snapshot->peers[snapshot->peer_count];
            peer = Peer();
            strncpy(peer.path, path, PATH_LENGTH - 1);
            read_device_properties(properties, &peer);
            snapshot->peer_count++;
        }
    });
    return true;
}

const Peer* find_peer(const Snapshot& snapshot, const BtAddr addr) {
    for (size_t i = 0; i < snapshot.peer_count; i++) {
        if (memcmp(snapshot.peers[i].record.addr, addr, BT_ADDR_LEN) == 0) {
            return &snapshot.peers[i];
        }
    }
    return nullptr;
}

DBusConnection* open_system_bus() {
    DBusError error;
    dbus_error_init(&error);
    DBusConnection* connection = dbus_bus_get_private(DBUS_BUS_SYSTEM, &error);
    if (connection == nullptr) {
        LOG_W(TAG, "No D-Bus system bus: %s", error.message);
        dbus_error_free(&error);
        return nullptr;
    }
    dbus_connection_set_exit_on_disconnect(connection, FALSE);
    return connection;
}

void close_system_bus(DBusConnection* connection) {
    dbus_connection_close(connection);
    dbus_connection_unref(connection);
}

// endregion

// region Events

void publish_event(BluezCtx* ctx, const BtEvent& event) {
    mutex_lock(&ctx->subscriptions_mutex);
    for (BtEventSubscription* sub = ctx->subscriptions; sub != nullptr; sub = sub->internal.next) {
        bluetooth_event_queue(sub, &event);
    }
    mutex_unlock(&ctx->subscriptions_mutex);
}

void publish_simple_event(BluezCtx* ctx, BtEventType type) {
    BtEvent event = {};
    event.type = type;
    publish_event(ctx, event);
}

void publish_profile_state(BluezCtx* ctx, const BtAddr addr, BtProfileState state) {
    BtEvent event = {};
    event.type = BT_EVENT_PROFILE_STATE_CHANGED;
    memcpy(event.profile_state.addr, addr, BT_ADDR_LEN);
    event.profile_state.profile = BT_PROFILE_CENTRAL;
    event.profile_state.state = state;
    publish_event(ctx, event);
}

void publish_pair_result(BluezCtx* ctx, const BtAddr addr, BtPairResult result) {
    BtEvent event = {};
    event.type = BT_EVENT_PAIR_RESULT;
    memcpy(event.pair_result.addr, addr, BT_ADDR_LEN);
    event.pair_result.result = result;
    event.pair_result.profile = BT_PROFILE_CENTRAL;
    publish_event(ctx, event);
}

// endregion

// region Asynchronous calls

/** Reserves the pending slot for a call of the API. Stays reserved from Pair through the following Connect. */
bool reserve_pending(BluezCtx* ctx, const char* path, const BtAddr addr, bool is_pair) {
    mutex_lock(&ctx->mutex);
    const bool free = !ctx->pending.active;
    if (free) {
        ctx->pending = PendingCall();
        ctx->pending.active = true;
        memcpy(ctx->pending.addr, addr, BT_ADDR_LEN);
        strncpy(ctx->pending.path, path, PATH_LENGTH - 1);
        ctx->pending.is_pair = is_pair;
    }
    mutex_unlock(&ctx->mutex);
    return free;
}

void release_pending(BluezCtx* ctx) {
    mutex_lock(&ctx->mutex);
    ctx->pending = PendingCall();
    mutex_unlock(&ctx->mutex);
}

/** Sends the call of the reserved pending slot */
void send_async_call(BluezCtx* ctx, const char* path, const BtAddr addr, bool is_pair) {
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, path, DEVICE_INTERFACE, is_pair ? "Pair" : "Connect");
    DBusPendingCall* pending = nullptr;
    const bool sent = dbus_connection_send_with_reply(ctx->connection, message, &pending, PAIR_TIMEOUT_MS) && pending != nullptr;
    dbus_message_unref(message);

    if (sent) {
        mutex_lock(&ctx->mutex);
        ctx->pending.call = pending;
        mutex_unlock(&ctx->mutex);
    } else {
        release_pending(ctx);
        if (is_pair) {
            publish_pair_result(ctx, addr, BT_PAIR_RESULT_FAILED);
        }
        publish_profile_state(ctx, addr, BT_PROFILE_STATE_IDLE);
    }
}

/** Continues a pairing with the connection, or reports the failure */
void complete_async_call(BluezCtx* ctx) {
    mutex_lock(&ctx->mutex);
    PendingCall pending = ctx->pending;
    const bool completed = pending.call != nullptr && dbus_pending_call_get_completed(pending.call);
    if (completed) {
        // The slot stays reserved until the result is handled
        ctx->pending.call = nullptr;
    }
    mutex_unlock(&ctx->mutex);
    if (!completed) {
        return;
    }

    DBusMessage* reply = dbus_pending_call_steal_reply(pending.call);
    dbus_pending_call_unref(pending.call);
    const bool succeeded = reply != nullptr && dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_ERROR;
    if (!succeeded && reply != nullptr) {
        LOG_W(TAG, "%s failed: %s", pending.is_pair ? "Pair" : "Connect", dbus_message_get_error_name(reply));
    }
    if (reply != nullptr) {
        dbus_message_unref(reply);
    }

    if (pending.is_pair) {
        publish_pair_result(ctx, pending.addr, succeeded ? BT_PAIR_RESULT_SUCCESS : BT_PAIR_RESULT_FAILED);
        if (succeeded) {
            // Trusted devices may connect by themselves, e.g. a keyboard after a key press
            set_bool_property(ctx->connection, pending.path, DEVICE_INTERFACE, "Trusted", true);
            mutex_lock(&ctx->mutex);
            ctx->pending.is_pair = false;
            mutex_unlock(&ctx->mutex);
            send_async_call(ctx, pending.path, pending.addr, false);
            return;
        }
    }
    release_pending(ctx);
    if (!succeeded) {
        publish_profile_state(ctx, pending.addr, BT_PROFILE_STATE_IDLE);
    }
}

// endregion

// region Agent

/** @return true when Tactility started the pairing with this device */
bool is_own_pairing(BluezCtx* ctx, const char* device_path) {
    mutex_lock(&ctx->mutex);
    const bool own = ctx->pending.active && ctx->pending.is_pair && strcmp(ctx->pending.path, device_path) == 0;
    mutex_unlock(&ctx->mutex);
    return own;
}

bool is_paired(BluezCtx* ctx, const char* device_path) {
    bool paired = false;
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        if (strcmp(ctx->snapshot.peers[i].path, device_path) == 0) {
            paired = ctx->snapshot.peers[i].record.paired;
            break;
        }
    }
    mutex_unlock(&ctx->mutex);
    return paired;
}

bool find_addr_by_path(BluezCtx* ctx, const char* device_path, BtAddr addr) {
    bool found = false;
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        if (strcmp(ctx->snapshot.peers[i].path, device_path) == 0) {
            memcpy(addr, ctx->snapshot.peers[i].record.addr, BT_ADDR_LEN);
            found = true;
            break;
        }
    }
    mutex_unlock(&ctx->mutex);
    return found;
}

void publish_pair_request(BluezCtx* ctx, const BtAddr addr, BtPairAction action, uint32_t passkey) {
    BtEvent event = {};
    event.type = BT_EVENT_PAIR_REQUEST;
    memcpy(event.pair_request.addr, addr, BT_ADDR_LEN);
    event.pair_request.action = action;
    event.pair_request.passkey = passkey;
    publish_event(ctx, event);
}

/** Ends a request that waits for the user, without an answer. Call with the D-Bus lock held. */
void cancel_agent_request(BluezCtx* ctx) {
    mutex_lock(&ctx->mutex);
    DBusMessage* request = ctx->agent_request;
    ctx->agent_request = nullptr;
    mutex_unlock(&ctx->mutex);
    if (request != nullptr) {
        DBusMessage* reply = dbus_message_new_error(request, "org.bluez.Error.Canceled", "Canceled");
        dbus_connection_send(ctx->connection, reply, nullptr);
        dbus_message_unref(reply);
        dbus_message_unref(request);
    }
}

/**
 * Lets the user answer a request of BlueZ when a pairing agent of Tactility is registered.
 * @return true when the request waits for the user
 */
bool ask_user(BluezCtx* ctx, DBusMessage* message, const char* device_path, BtPairAction action, uint32_t passkey) {
    BtAddr addr;
    mutex_lock(&ctx->mutex);
    const bool with_user = ctx->pair_agents > 0;
    mutex_unlock(&ctx->mutex);
    if (!with_user || !find_addr_by_path(ctx, device_path, addr)) {
        return false;
    }
    // One request at a time
    cancel_agent_request(ctx);
    mutex_lock(&ctx->mutex);
    ctx->agent_request = dbus_message_ref(message);
    memcpy(ctx->agent_addr, addr, BT_ADDR_LEN);
    ctx->agent_request_is_passkey = action == BT_PAIR_ACTION_ENTER_PASSKEY;
    mutex_unlock(&ctx->mutex);
    publish_pair_request(ctx, addr, action, passkey);
    return true;
}

// Without a pairing agent of Tactility, only pairings that Tactility started are approved, and
// services only for devices that are paired already
DBusHandlerResult agent_message(DBusConnection* connection, DBusMessage* message, void* context) {
    if (dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_METHOD_CALL || strcmp(dbus_message_get_interface(message) ?: "", AGENT_INTERFACE) != 0) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    auto* ctx = static_cast<BluezCtx*>(context);
    const char* member = dbus_message_get_member(message);
    // All the requests about a device start with its path
    const char* device_path = "";
    DBusMessageIter iter;
    if (dbus_message_iter_init(message, &iter) && dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_OBJECT_PATH) {
        dbus_message_iter_get_basic(&iter, &device_path);
    }

    if (strcmp(member, "RequestPasskey") == 0 && ask_user(ctx, message, device_path, BT_PAIR_ACTION_ENTER_PASSKEY, 0)) {
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (strcmp(member, "RequestConfirmation") == 0) {
        const char* path = nullptr;
        dbus_uint32_t passkey = 0;
        dbus_message_get_args(message, nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_UINT32, &passkey, DBUS_TYPE_INVALID);
        if (ask_user(ctx, message, device_path, BT_PAIR_ACTION_CONFIRM_PASSKEY, passkey)) {
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }
    if (strcmp(member, "Cancel") == 0) {
        mutex_lock(&ctx->mutex);
        DBusMessage* request = ctx->agent_request;
        ctx->agent_request = nullptr;
        mutex_unlock(&ctx->mutex);
        if (request != nullptr) {
            dbus_message_unref(request);
        }
    }

    bool approved = true;
    DBusMessage* reply = dbus_message_new_method_return(message);
    if (strcmp(member, "RequestPinCode") == 0) {
        approved = is_own_pairing(ctx, device_path);
        // Legacy pairing: the PIN must be typed on the keyboard too
        const char* pin_code = LEGACY_PIN_CODE;
        if (approved) {
            LOG_I(TAG, "Pairing with PIN %s: type it on the keyboard and press Enter", pin_code);
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &pin_code, DBUS_TYPE_INVALID);
        }
    } else if (strcmp(member, "RequestPasskey") == 0) {
        approved = is_own_pairing(ctx, device_path);
        dbus_uint32_t passkey = 0;
        dbus_message_append_args(reply, DBUS_TYPE_UINT32, &passkey, DBUS_TYPE_INVALID);
    } else if (strcmp(member, "DisplayPasskey") == 0) {
        dbus_uint32_t passkey = 0;
        const char* path = nullptr;
        dbus_uint16_t entered = 0;
        dbus_message_get_args(message, nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_UINT32, &passkey, DBUS_TYPE_UINT16, &entered, DBUS_TYPE_INVALID);
        LOG_I(TAG, "Pairing passkey %06u: type it on the keyboard and press Enter", passkey);
        BtAddr addr;
        // Shown once, not for every digit that was typed
        if (entered == 0 && find_addr_by_path(ctx, device_path, addr)) {
            publish_pair_request(ctx, addr, BT_PAIR_ACTION_DISPLAY_PASSKEY, passkey);
        }
    } else if (strcmp(member, "DisplayPinCode") == 0) {
        const char* path = nullptr;
        const char* pin_code = nullptr;
        dbus_message_get_args(message, nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_STRING, &pin_code, DBUS_TYPE_INVALID);
        LOG_I(TAG, "Pairing PIN %s: type it on the keyboard and press Enter", pin_code ? pin_code : "");
    } else if (strcmp(member, "RequestConfirmation") == 0 || strcmp(member, "RequestAuthorization") == 0) {
        approved = is_own_pairing(ctx, device_path);
    } else if (strcmp(member, "AuthorizeService") == 0) {
        approved = is_own_pairing(ctx, device_path) || is_paired(ctx, device_path);
    }
    // Cancel and Release need no answer of their own

    if (!approved) {
        LOG_W(TAG, "Rejected %s for %s", member, device_path);
        dbus_message_unref(reply);
        reply = dbus_message_new_error(message, "org.bluez.Error.Rejected", "Not a pairing of Tactility");
    }
    dbus_connection_send(connection, reply, nullptr);
    dbus_message_unref(reply);
    return DBUS_HANDLER_RESULT_HANDLED;
}

/** Registers the agent with BlueZ, with the capabilities of the users that can answer it */
bool register_agent_with_bluez(BluezCtx* ctx, bool with_user) {
    const char* path = AGENT_PATH;
    const char* capability = with_user ? AGENT_CAPABILITY_WITH_USER : AGENT_CAPABILITY;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, "/org/bluez", AGENT_MANAGER_INTERFACE, "RegisterAgent");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_STRING, &capability, DBUS_TYPE_INVALID);
    return call(ctx->connection, message) != nullptr;
}

void unregister_agent_with_bluez(BluezCtx* ctx) {
    const char* path = AGENT_PATH;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, "/org/bluez", AGENT_MANAGER_INTERFACE, "UnregisterAgent");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID);
    call(ctx->connection, message);
}

bool register_agent(BluezCtx* ctx) {
    static const DBusObjectPathVTable vtable = { nullptr, agent_message, nullptr, nullptr, nullptr, nullptr };
    if (!dbus_connection_register_object_path(ctx->connection, AGENT_PATH, &vtable, ctx)) {
        return false;
    }
    return register_agent_with_bluez(ctx, false);
}

void unregister_agent(BluezCtx* ctx) {
    cancel_agent_request(ctx);
    unregister_agent_with_bluez(ctx);
    dbus_connection_unregister_object_path(ctx->connection, AGENT_PATH);
}

// endregion

// region Worker

/** Applies a new snapshot to the state. Call with the mutex held. */
void apply_snapshot(BluezCtx* ctx, const Snapshot& snapshot, PendingEvents* pending) {
    const BtRadioState radio_state = snapshot.powered ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF;
    if (radio_state != ctx->radio_state) {
        ctx->radio_state = radio_state;
        BtEvent event = {};
        event.type = BT_EVENT_RADIO_STATE_CHANGED;
        event.radio_state = radio_state;
        pending->add(event);
    }

    for (size_t i = 0; i < snapshot.peer_count; i++) {
        const Peer& peer = snapshot.peers[i];
        const Peer* previous = find_peer(ctx->snapshot, peer.record.addr);
        // A peer is found when it's seen in a scan, which gives it a signal strength
        if (ctx->scanning && peer.has_rssi && (previous == nullptr || !previous->has_rssi || strcmp(previous->record.name, peer.record.name) != 0)) {
            BtEvent event = {};
            event.type = BT_EVENT_PEER_FOUND;
            event.peer = peer.record;
            pending->add(event);
        }
        const bool was_connected = previous != nullptr && previous->record.connected;
        if (peer.is_hid && peer.record.connected != was_connected) {
            BtEvent event = {};
            event.type = BT_EVENT_PROFILE_STATE_CHANGED;
            memcpy(event.profile_state.addr, peer.record.addr, BT_ADDR_LEN);
            event.profile_state.profile = BT_PROFILE_CENTRAL;
            event.profile_state.state = peer.record.connected ? BT_PROFILE_STATE_CONNECTED : BT_PROFILE_STATE_IDLE;
            pending->add(event);
        }
    }
    // Peers that BlueZ removed were disconnected
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        const Peer& previous = ctx->snapshot.peers[i];
        if (previous.is_hid && previous.record.connected && find_peer(snapshot, previous.record.addr) == nullptr) {
            BtEvent event = {};
            event.type = BT_EVENT_PROFILE_STATE_CHANGED;
            memcpy(event.profile_state.addr, previous.record.addr, BT_ADDR_LEN);
            event.profile_state.profile = BT_PROFILE_CENTRAL;
            event.profile_state.state = BT_PROFILE_STATE_IDLE;
            pending->add(event);
        }
    }
    ctx->snapshot = snapshot;
}

void refresh(BluezCtx* ctx);

/**
 * Ends the discovery of this driver
 * @return true when the adapter doesn't discover for this driver anymore
 */
bool stop_discovery(BluezCtx* ctx) {
    CallError error;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, ctx->adapter_path, ADAPTER_INTERFACE, "StopDiscovery");
    if (call(ctx->connection, message, &error) != nullptr) {
        return true;
    }
    // This client has no session. Discovering is then caused by another client.
    if (strstr(error.message, "No discovery started") != nullptr) {
        return true;
    }
    // The sessions can already have ended, e.g. when the radio turned off
    refresh(ctx);
    mutex_lock(&ctx->mutex);
    const bool discovering = ctx->snapshot.discovering;
    mutex_unlock(&ctx->mutex);
    return !discovering;
}

/** A failed stop is tried again on the next poll */
void stop_scan_if_done(BluezCtx* ctx) {
    mutex_lock(&ctx->mutex);
    const bool done = ctx->scanning && get_ticks() - ctx->scan_start_ticks > millis_to_ticks(SCAN_DURATION_MS);
    mutex_unlock(&ctx->mutex);
    if (!done || !stop_discovery(ctx)) {
        return;
    }
    mutex_lock(&ctx->mutex);
    ctx->scanning = false;
    mutex_unlock(&ctx->mutex);
    publish_simple_event(ctx, BT_EVENT_SCAN_FINISHED);
}

void refresh(BluezCtx* ctx) {
    mutex_lock(&ctx->refresh_mutex);
    PendingEvents& pending = ctx->refresh_events;
    pending.count = 0;
    if (read_objects(ctx->connection, ctx->adapter_path, &ctx->refresh_snapshot)) {
        mutex_lock(&ctx->mutex);
        apply_snapshot(ctx, ctx->refresh_snapshot, &pending);
        mutex_unlock(&ctx->mutex);
    }
    // Published before the next refresh applies its snapshot, so the events stay in order
    for (size_t i = 0; i < pending.count; i++) {
        publish_event(ctx, pending.events[i]);
    }
    mutex_unlock(&ctx->refresh_mutex);
}

/** Peers that aren't HID devices are reported as connected while they have a peer device */
void on_peer_bound(void* context, const BtAddr addr, bool bound) {
    auto* ctx = static_cast<BluezCtx*>(context);
    mutex_lock(&ctx->mutex);
    const Peer* peer = find_peer(ctx->snapshot, addr);
    const bool is_hid = peer != nullptr && peer->is_hid;
    if (!is_hid) {
        auto& bound_peers = ctx->bound_peers;
        bound_peers.erase(std::remove_if(bound_peers.begin(), bound_peers.end(), [addr](const BluezBoundPeer& bound_peer) {
            return memcmp(bound_peer.addr, addr, BT_ADDR_LEN) == 0;
        }), bound_peers.end());
        if (bound) {
            BluezBoundPeer bound_peer;
            memcpy(bound_peer.addr, addr, BT_ADDR_LEN);
            bound_peers.push_back(bound_peer);
        }
    }
    mutex_unlock(&ctx->mutex);
    if (!is_hid) {
        publish_profile_state(ctx, addr, bound ? BT_PROFILE_STATE_CONNECTED : BT_PROFILE_STATE_IDLE);
    }
}

/** Gives the GATT client the connected peers. Without the D-Bus lock, as the drivers of the peers use it. */
void sync_peer_devices(BluezCtx* ctx) {
    if (ctx->peer_drivers_added.exchange(false)) {
        bluez_gatt_retry_unsupported(ctx->gatt);
    }
    ctx->connected_paths.clear();
    ctx->connected_names.clear();
    ctx->connected_peers.clear();
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        const Peer& peer = ctx->snapshot.peers[i];
        if (peer.record.connected && peer.services_resolved) {
            ctx->connected_paths.emplace_back(peer.path);
            ctx->connected_names.emplace_back(peer.record.name);
            BluezConnectedPeer connected = {};
            memcpy(connected.addr, peer.record.addr, BT_ADDR_LEN);
            ctx->connected_peers.push_back(connected);
        }
    }
    mutex_unlock(&ctx->mutex);
    // The strings don't move anymore
    for (size_t i = 0; i < ctx->connected_peers.size(); i++) {
        ctx->connected_peers[i].path = ctx->connected_paths[i].c_str();
        ctx->connected_peers[i].name = ctx->connected_names[i].c_str();
    }
    bluez_gatt_sync(ctx->gatt, ctx->connected_peers.data(), ctx->connected_peers.size());
}

void wake_worker(BluezCtx* ctx) {
    const uint64_t one = 1;
    if (write(ctx->wake_fd, &one, sizeof(one)) < 0) {
        // The counter is full, so the worker wakes anyway
    }
}

// The device whose worker is woken when a driver for peers is added
struct DriverWatch {
    Mutex mutex = {};
    BluezCtx* ctx = nullptr;

    DriverWatch() { mutex_construct(&mutex); }
};

DriverWatch& driver_watch() {
    static DriverWatch instance;
    return instance;
}

bool is_peer_driver(const Driver* driver) {
    const size_t prefix_length = strlen(BLE_PEER_COMPATIBLE_SERVICE_PREFIX);
    for (const char** compatible = driver->compatible; compatible != nullptr && *compatible != nullptr; compatible++) {
        if (strncmp(*compatible, BLE_PEER_COMPATIBLE_SERVICE_PREFIX, prefix_length) == 0) {
            return true;
        }
    }
    return false;
}

// Runs on the task that added the driver, so the worker does the work
void on_driver_event(Driver* driver, DriverEvent event, void*) {
    if (event != DRIVER_EVENT_ADDED || !is_peer_driver(driver)) {
        return;
    }
    DriverWatch& watch = driver_watch();
    mutex_lock(&watch.mutex);
    if (watch.ctx != nullptr) {
        watch.ctx->peer_drivers_added.store(true);
        wake_worker(watch.ctx);
    }
    mutex_unlock(&watch.mutex);
}

void watch_drivers(BluezCtx* ctx) {
    DriverWatch& watch = driver_watch();
    mutex_lock(&watch.mutex);
    const bool first = watch.ctx == nullptr;
    if (first) {
        watch.ctx = ctx;
    }
    mutex_unlock(&watch.mutex);
    if (first) {
        driver_listener_add(on_driver_event, nullptr);
    }
}

void unwatch_drivers(BluezCtx* ctx) {
    DriverWatch& watch = driver_watch();
    mutex_lock(&watch.mutex);
    const bool watching = watch.ctx == ctx;
    if (watching) {
        watch.ctx = nullptr;
    }
    mutex_unlock(&watch.mutex);
    if (watching) {
        driver_listener_remove(on_driver_event, nullptr);
    }
}

// Called by libdbus with the connection locked: it must not call D-Bus
void on_dispatch_status(DBusConnection*, DBusDispatchStatus status, void* context) {
    if (status == DBUS_DISPATCH_DATA_REMAINS) {
        wake_worker(static_cast<BluezCtx*>(context));
    }
}

// Messages were queued to send, e.g. by a write without response of a peer driver
void on_wakeup_main(void* context) {
    wake_worker(static_cast<BluezCtx*>(context));
}

/** Notes the signals that change the state of BlueZ. Notifications of characteristics don't. */
DBusHandlerResult on_signal(DBusConnection*, DBusMessage* message, void* context) {
    if (dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_SIGNAL) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    if (dbus_message_is_signal(message, PROPERTIES_INTERFACE, "PropertiesChanged")) {
        const char* interface = nullptr;
        DBusMessageIter iter;
        if (dbus_message_iter_init(message, &iter) && dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&iter, &interface);
        }
        if (interface != nullptr && strcmp(interface, ADAPTER_INTERFACE) != 0 && strcmp(interface, DEVICE_INTERFACE) != 0) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }
    }
    static_cast<BluezCtx*>(context)->dirty.store(true);
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/** Waits without the D-Bus lock until the connection has data, the worker is woken or the timeout expires */
void wait_for_activity(BluezCtx* ctx, int* dbus_fd, int timeout_ms) {
    pollfd fds[2] = {
        { .fd = ctx->wake_fd, .events = POLLIN, .revents = 0 },
        { .fd = *dbus_fd, .events = POLLIN, .revents = 0 },
    };
    const nfds_t count = *dbus_fd >= 0 ? 2 : 1;
    if (poll(fds, count, timeout_ms) <= 0) {
        return;
    }
    if ((fds[0].revents & POLLIN) != 0) {
        uint64_t value;
        if (read(ctx->wake_fd, &value, sizeof(value)) < 0) {
            // Nothing to drain
        }
    }
    // A bus that hung up stays readable, so it would wake the worker all the time
    if (count == 2 && (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        LOG_E(TAG, "The connection to the system bus was lost");
        *dbus_fd = -1;
    }
}

/** The time until the next refresh or the end of the scan */
int next_timeout_ms(BluezCtx* ctx, TickType_t last_refresh) {
    const TickType_t since_refresh = get_ticks() - last_refresh;
    const TickType_t interval = millis_to_ticks(REFRESH_INTERVAL_MS);
    int timeout_ms = since_refresh >= interval ? 0 : static_cast<int>((interval - since_refresh) * portTICK_PERIOD_MS);
    mutex_lock(&ctx->mutex);
    if (ctx->scanning) {
        const TickType_t elapsed = get_ticks() - ctx->scan_start_ticks;
        const TickType_t duration = millis_to_ticks(SCAN_DURATION_MS);
        const int remaining_ms = elapsed >= duration ? 0 : static_cast<int>((duration - elapsed) * portTICK_PERIOD_MS);
        // A stop that failed is tried again a bit later
        timeout_ms = std::min(timeout_ms, std::max(remaining_ms, 200));
    }
    mutex_unlock(&ctx->mutex);
    return timeout_ms;
}

int32_t worker_main(void* context) {
    auto* ctx = static_cast<BluezCtx*>(context);
    int dbus_fd = -1;
    {
        const PosixDbusLock dbus_lock;
        if (!dbus_connection_get_unix_fd(ctx->connection, &dbus_fd)) {
            dbus_fd = -1;
        }
    }
    TickType_t last_refresh = 0;
    while (ctx->running.load()) {
        {
            const PosixDbusLock dbus_lock;
            // Answers agent requests, passes notifications and completes asynchronous calls without blocking
            dbus_connection_read_write(ctx->connection, 0);
            while (dbus_connection_dispatch(ctx->connection) == DBUS_DISPATCH_DATA_REMAINS) {
            }
            complete_async_call(ctx);
            stop_scan_if_done(ctx);
            const TickType_t now = get_ticks();
            if (ctx->dirty.exchange(false) || now - last_refresh >= millis_to_ticks(REFRESH_INTERVAL_MS)) {
                last_refresh = now;
                refresh(ctx);
            }
        }
        sync_peer_devices(ctx);
        wait_for_activity(ctx, &dbus_fd, next_timeout_ms(ctx, last_refresh));
    }
    return 0;
}

// endregion

// region BluetoothApi

const char* find_peer_path(BluezCtx* ctx, const BtAddr addr, char* path, bool* paired) {
    mutex_lock(&ctx->mutex);
    const Peer* peer = find_peer(ctx->snapshot, addr);
    if (peer != nullptr) {
        strcpy(path, peer->path);
        if (paired != nullptr) {
            *paired = peer->record.paired;
        }
    }
    mutex_unlock(&ctx->mutex);
    return peer != nullptr ? path : nullptr;
}

error_t api_get_radio_state(Device* device, BtRadioState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->radio_state;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_set_radio_enabled(Device* device, bool enabled) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    if (!set_bool_property(ctx->connection, ctx->adapter_path, ADAPTER_INTERFACE, "Powered", enabled)) {
        return ERROR_NOT_ALLOWED;
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_scan_start(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    mutex_lock(&ctx->mutex);
    if (ctx->radio_state != BT_RADIO_STATE_ON || ctx->scanning) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    mutex_unlock(&ctx->mutex);
    if (call_no_args(ctx->connection, ctx->adapter_path, ADAPTER_INTERFACE, "StartDiscovery") == nullptr) {
        return ERROR_RESOURCE;
    }
    mutex_lock(&ctx->mutex);
    ctx->scanning = true;
    ctx->scan_start_ticks = get_ticks();
    // Peers count as found again in this scan
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        ctx->snapshot.peers[i].has_rssi = false;
    }
    mutex_unlock(&ctx->mutex);
    publish_simple_event(ctx, BT_EVENT_SCAN_STARTED);
    return ERROR_NONE;
}

error_t api_scan_stop(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    mutex_lock(&ctx->mutex);
    const bool scanning = ctx->scanning;
    mutex_unlock(&ctx->mutex);
    if (!scanning) {
        return ERROR_NONE;
    }
    if (!stop_discovery(ctx)) {
        return ERROR_RESOURCE;
    }
    mutex_lock(&ctx->mutex);
    ctx->scanning = false;
    mutex_unlock(&ctx->mutex);
    publish_simple_event(ctx, BT_EVENT_SCAN_FINISHED);
    return ERROR_NONE;
}

bool api_is_scanning(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return false;
    mutex_lock(&ctx->mutex);
    const bool scanning = ctx->scanning;
    mutex_unlock(&ctx->mutex);
    return scanning;
}

bool api_is_peripheral_active(Device*) {
    return false;
}

error_t api_host_connect(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    char path[PATH_LENGTH];
    bool paired = false;
    if (find_peer_path(ctx, addr, path, &paired) == nullptr) {
        return ERROR_NOT_FOUND;
    }
    if (!reserve_pending(ctx, path, addr, !paired)) {
        return ERROR_RESOURCE_BUSY;
    }
    publish_profile_state(ctx, addr, BT_PROFILE_STATE_CONNECTING);
    send_async_call(ctx, path, addr, !paired);
    return ERROR_NONE;
}

error_t api_pair(Device* device, const BtAddr addr) {
    return api_host_connect(device, addr);
}

error_t api_host_disconnect(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    char path[PATH_LENGTH];
    if (find_peer_path(ctx, addr, path, nullptr) == nullptr) {
        return ERROR_NOT_FOUND;
    }
    if (call_no_args(ctx->connection, path, DEVICE_INTERFACE, "Disconnect") == nullptr) {
        return ERROR_RESOURCE;
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_unpair(Device* device, const BtAddr addr) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    char path[PATH_LENGTH];
    if (find_peer_path(ctx, addr, path, nullptr) == nullptr) {
        return ERROR_NOT_FOUND;
    }
    const char* device_path = path;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, ctx->adapter_path, ADAPTER_INTERFACE, "RemoveDevice");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &device_path, DBUS_TYPE_INVALID);
    if (call(ctx->connection, message) == nullptr) {
        return ERROR_RESOURCE;
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_get_paired_peers(Device* device, BtPeerRecord* out, size_t* count) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || count == nullptr) return ERROR_INVALID_ARGUMENT;
    size_t found = 0;
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        const Peer& peer = ctx->snapshot.peers[i];
        if (!peer.record.paired) {
            continue;
        }
        if (out != nullptr && found < *count) {
            out[found] = peer.record;
        }
        found++;
    }
    mutex_unlock(&ctx->mutex);
    *count = out != nullptr ? std::min(found, *count) : found;
    return ERROR_NONE;
}

error_t api_event_subscribe(Device* device, BtEventSubscription* sub, TaskEventGroup* event_group) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr || event_group == nullptr) return ERROR_INVALID_ARGUMENT;

    uint32_t bit;
    error_t claim_result = task_event_group_claim_bit(event_group, &bit);
    if (claim_result != ERROR_NONE) {
        return claim_result;
    }

    mutex_lock(&ctx->subscriptions_mutex);
    for (BtEventSubscription* existing = ctx->subscriptions; existing != nullptr; existing = existing->internal.next) {
        if (existing == sub) {
            mutex_unlock(&ctx->subscriptions_mutex);
            task_event_group_release_bit(event_group, bit);
            return ERROR_INVALID_STATE;
        }
    }
    sub->internal.event_group = event_group;
    sub->bit = bit;
    sub->internal.next = ctx->subscriptions;
    ctx->subscriptions = sub;

    // A subscriber learns about the connections that exist already, e.g. a keyboard that connected before Tactility
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count; i++) {
        const Peer& peer = ctx->snapshot.peers[i];
        if (peer.is_hid && peer.record.connected) {
            BtEvent event = {};
            event.type = BT_EVENT_PROFILE_STATE_CHANGED;
            memcpy(event.profile_state.addr, peer.record.addr, BT_ADDR_LEN);
            event.profile_state.profile = BT_PROFILE_CENTRAL;
            event.profile_state.state = BT_PROFILE_STATE_CONNECTED;
            bluetooth_event_queue(sub, &event);
        }
    }
    for (const auto& bound_peer : ctx->bound_peers) {
        BtEvent event = {};
        event.type = BT_EVENT_PROFILE_STATE_CHANGED;
        memcpy(event.profile_state.addr, bound_peer.addr, BT_ADDR_LEN);
        event.profile_state.profile = BT_PROFILE_CENTRAL;
        event.profile_state.state = BT_PROFILE_STATE_CONNECTED;
        bluetooth_event_queue(sub, &event);
    }
    mutex_unlock(&ctx->mutex);
    mutex_unlock(&ctx->subscriptions_mutex);
    return ERROR_NONE;
}

error_t api_event_unsubscribe(Device* device, BtEventSubscription* sub) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr) return ERROR_INVALID_ARGUMENT;

    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&ctx->subscriptions_mutex);
    for (BtEventSubscription** link = &ctx->subscriptions; *link != nullptr; link = &(*link)->internal.next) {
        if (*link == sub) {
            *link = sub->internal.next;
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&ctx->subscriptions_mutex);

    if (result == ERROR_NONE) {
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
    }
    return result;
}

error_t api_set_device_name(Device* device, const char* name) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || name == nullptr || strlen(name) > BLE_DEVICE_NAME_MAX) return ERROR_INVALID_ARGUMENT;
    const PosixDbusLock dbus_lock;
    return set_string_property(ctx->connection, ctx->adapter_path, ADAPTER_INTERFACE, "Alias", name) ? ERROR_NONE : ERROR_RESOURCE;
}

error_t api_get_device_name(Device* device, char* buf, size_t buf_len) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || buf == nullptr || buf_len == 0) return ERROR_INVALID_ARGUMENT;
    const PosixDbusLock dbus_lock;
    const char* interface = ADAPTER_INTERFACE;
    const char* name = "Alias";
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, ctx->adapter_path, PROPERTIES_INTERFACE, "Get");
    dbus_message_append_args(message, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    Message reply = call(ctx->connection, message);
    DBusMessageIter iter, value;
    if (reply == nullptr || !dbus_message_iter_init(reply.get(), &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_VARIANT) {
        return ERROR_RESOURCE;
    }
    dbus_message_iter_recurse(&iter, &value);
    if (dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_STRING) {
        return ERROR_RESOURCE;
    }
    const char* alias = nullptr;
    dbus_message_iter_get_basic(&value, &alias);
    strncpy(buf, alias, buf_len - 1);
    buf[buf_len - 1] = '\0';
    return ERROR_NONE;
}

error_t api_set_identity(Device*, const char*) {
    return ERROR_NOT_SUPPORTED;
}

error_t api_get_identity(Device*, char*, size_t) {
    return ERROR_NOT_SUPPORTED;
}

error_t api_pair_respond(Device* device, const BtAddr addr, bool accept, uint32_t passkey) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    // The D-Bus lock keeps the agent from replacing or cancelling the request until it is answered
    const PosixDbusLock dbus_lock;
    mutex_lock(&ctx->mutex);
    DBusMessage* request = nullptr;
    bool is_passkey = false;
    if (ctx->agent_request != nullptr && memcmp(ctx->agent_addr, addr, BT_ADDR_LEN) == 0) {
        request = ctx->agent_request;
        is_passkey = ctx->agent_request_is_passkey;
    }
    mutex_unlock(&ctx->mutex);
    if (request == nullptr) return ERROR_NOT_FOUND;
    if (accept && is_passkey && passkey > 999999) return ERROR_INVALID_ARGUMENT;

    DBusMessage* reply;
    if (!accept) {
        reply = dbus_message_new_error(request, "org.bluez.Error.Rejected", "Rejected by the user");
    } else {
        reply = dbus_message_new_method_return(request);
        dbus_uint32_t value = passkey;
        if (reply != nullptr && is_passkey && !dbus_message_append_args(reply, DBUS_TYPE_UINT32, &value, DBUS_TYPE_INVALID)) {
            dbus_message_unref(reply);
            reply = nullptr;
        }
    }
    if (reply == nullptr) return ERROR_OUT_OF_MEMORY;
    const bool sent = dbus_connection_send(ctx->connection, reply, nullptr);
    dbus_message_unref(reply);
    if (!sent) return ERROR_OUT_OF_MEMORY;
    dbus_connection_flush(ctx->connection);
    mutex_lock(&ctx->mutex);
    ctx->agent_request = nullptr;
    mutex_unlock(&ctx->mutex);
    dbus_message_unref(request);
    return ERROR_NONE;
}

error_t api_set_pair_agent(Device* device, bool registered) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    mutex_lock(&ctx->mutex);
    const int agents = registered ? ctx->pair_agents + 1 : std::max(ctx->pair_agents - 1, 0);
    mutex_unlock(&ctx->mutex);
    const bool with_user = agents > 0;
    error_t error = ERROR_NONE;
    if (with_user != ctx->agent_with_user) {
        // The capabilities are given at the registration
        unregister_agent_with_bluez(ctx);
        if (register_agent_with_bluez(ctx, with_user)) {
            ctx->agent_with_user = with_user;
        } else {
            LOG_W(TAG, "Failed to register the pairing agent again");
            register_agent_with_bluez(ctx, ctx->agent_with_user);
            error = ERROR_RESOURCE;
        }
    }
    // A failed registration is tried again by the next call, a released agent is gone either way
    if (error == ERROR_NONE || !registered) {
        mutex_lock(&ctx->mutex);
        ctx->pair_agents = agents;
        mutex_unlock(&ctx->mutex);
    }
    if (!with_user) {
        cancel_agent_request(ctx);
    }
    return error;
}

error_t api_get_connected_peers(Device* device, BtAddr* out, size_t* count) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    size_t written = 0;
    mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count && written < *count; i++) {
        const Peer& peer = ctx->snapshot.peers[i];
        if (peer.is_hid && peer.record.connected) {
            memcpy(out[written++], peer.record.addr, BT_ADDR_LEN);
        }
    }
    for (const auto& bound_peer : ctx->bound_peers) {
        if (written == *count) {
            break;
        }
        memcpy(out[written++], bound_peer.addr, BT_ADDR_LEN);
    }
    mutex_unlock(&ctx->mutex);
    *count = written;
    return ERROR_NONE;
}

const BluetoothApi bluez_bluetooth_api = {
    .get_radio_state = api_get_radio_state,
    .set_radio_enabled = api_set_radio_enabled,
    .scan_start = api_scan_start,
    .scan_stop = api_scan_stop,
    .is_scanning = api_is_scanning,
    .is_peripheral_active = api_is_peripheral_active,
    .pair = api_pair,
    .unpair = api_unpair,
    .get_paired_peers = api_get_paired_peers,
    .host_connect = api_host_connect,
    .host_disconnect = api_host_disconnect,
    .event_subscribe = api_event_subscribe,
    .event_unsubscribe = api_event_unsubscribe,
    .set_device_name = api_set_device_name,
    .get_device_name = api_get_device_name,
    .set_identity = api_set_identity,
    .get_identity = api_get_identity,
    // BlueZ connects LE peers only during or after its own discovery
    .host_connect_any = nullptr,
    .pair_respond = api_pair_respond,
    .set_pair_agent = api_set_pair_agent,
    .get_connected_peers = api_get_connected_peers,
};

// endregion

// region Driver lifecycle

// Hosts without BlueZ or without an adapter have no device
error_t probe(Device* device) {
    const PosixDbusLock dbus_lock;
    dbus_threads_init_default();
    // A started device is checked with its own connection, as connecting for every poll is slow
    auto* ctx = GET_CTX(device);
    DBusConnection* connection = ctx != nullptr ? ctx->connection : open_system_bus();
    if (connection == nullptr) {
        return ERROR_NOT_FOUND;
    }
    char adapter_path[PATH_LENGTH] = {};
    auto* snapshot = tt::newObject<Snapshot>();
    const bool found = snapshot != nullptr && read_objects(connection, adapter_path, snapshot);
    if (snapshot != nullptr) {
        tt::deleteObject(snapshot);
    }
    if (ctx == nullptr) {
        close_system_bus(connection);
    }
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

void destroy_ctx(BluezCtx* ctx) {
    if (ctx->connection != nullptr) {
        // Installed together with the filter
        if (ctx->signal_filter_added) {
            dbus_connection_remove_filter(ctx->connection, on_signal, ctx);
            dbus_connection_set_dispatch_status_function(ctx->connection, nullptr, nullptr, nullptr);
            dbus_connection_set_wakeup_main_function(ctx->connection, nullptr, nullptr, nullptr);
        }
        close_system_bus(ctx->connection);
    }
    if (ctx->wake_fd >= 0) {
        close(ctx->wake_fd);
    }
    mutex_destruct(&ctx->subscriptions_mutex);
    mutex_destruct(&ctx->refresh_mutex);
    mutex_destruct(&ctx->mutex);
    tt::deleteObject(ctx);
}

error_t start_device(Device* device) {
    const PosixDbusLock dbus_lock;
    dbus_threads_init_default();

    auto* ctx = tt::newObject<BluezCtx>();
    if (ctx == nullptr) return ERROR_OUT_OF_MEMORY;
    ctx->device = device;
    mutex_construct(&ctx->mutex);
    mutex_construct(&ctx->refresh_mutex);
    mutex_construct(&ctx->subscriptions_mutex);

    ctx->connection = open_system_bus();
    if (ctx->connection == nullptr || !read_objects(ctx->connection, ctx->adapter_path, &ctx->snapshot)) {
        destroy_ctx(ctx);
        return ERROR_NOT_FOUND;
    }
    ctx->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ctx->wake_fd < 0) {
        destroy_ctx(ctx);
        return ERROR_RESOURCE;
    }
    dbus_bus_add_match(ctx->connection, SIGNAL_MATCH_RULE, nullptr);
    ctx->signal_filter_added = dbus_connection_add_filter(ctx->connection, on_signal, ctx, nullptr);
    if (!ctx->signal_filter_added) {
        destroy_ctx(ctx);
        return ERROR_OUT_OF_MEMORY;
    }
    dbus_connection_set_dispatch_status_function(ctx->connection, on_dispatch_status, ctx, nullptr);
    dbus_connection_set_wakeup_main_function(ctx->connection, on_wakeup_main, ctx, nullptr);
    ctx->radio_state = ctx->snapshot.powered ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF;
    LOG_I(TAG, "Using %s", ctx->adapter_path);
    if (!register_agent(ctx)) {
        LOG_W(TAG, "Failed to register the pairing agent");
    }

    ctx->gatt = bluez_gatt_create(device, ctx->connection, on_peer_bound, ctx);
    if (ctx->gatt == nullptr) {
        unregister_agent(ctx);
        destroy_ctx(ctx);
        return ERROR_OUT_OF_MEMORY;
    }

    device_set_driver_data(device, ctx);

    ctx->running = true;
    ctx->thread = thread_alloc_full("bluez", 16384, worker_main, ctx, -1);
    if (ctx->thread == nullptr || thread_start(ctx->thread) != ERROR_NONE) {
        if (ctx->thread != nullptr) {
            thread_free(ctx->thread);
        }
        device_set_driver_data(device, nullptr);
        ctx->running = false;
        // Has no peers yet
        bluez_gatt_destroy(ctx->gatt);
        unregister_agent(ctx);
        destroy_ctx(ctx);
        return ERROR_RESOURCE;
    }
    watch_drivers(ctx);
    return ERROR_NONE;
}

// BlueZ keeps its state: stopping the device doesn't turn the radio off
error_t stop_device(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_NONE;

    // Before the wake fd closes
    unwatch_drivers(ctx);
    ctx->running = false;
    wake_worker(ctx);
    thread_join(ctx->thread, portMAX_DELAY, millis_to_ticks(10));
    thread_free(ctx->thread);

    // The drivers of the peers use the connection while they stop
    bluez_gatt_destroy(ctx->gatt);

    // Taken after the join, as the worker takes it too
    const PosixDbusLock dbus_lock;

    if (ctx->scanning) {
        call_no_args(ctx->connection, ctx->adapter_path, ADAPTER_INTERFACE, "StopDiscovery");
    }
    if (ctx->pending.call != nullptr) {
        dbus_pending_call_cancel(ctx->pending.call);
        dbus_pending_call_unref(ctx->pending.call);
    }
    unregister_agent(ctx);

    // Release the subscribers that never unsubscribed
    mutex_lock(&ctx->subscriptions_mutex);
    for (BtEventSubscription* sub = ctx->subscriptions; sub != nullptr;) {
        BtEventSubscription* next = sub->internal.next;
        mutex_lock(&sub->internal.ring_mutex);
        sub->internal.closed = true;
        mutex_unlock(&sub->internal.ring_mutex);
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
        sub = next;
    }
    ctx->subscriptions = nullptr;
    mutex_unlock(&ctx->subscriptions_mutex);

    device_set_driver_data(device, nullptr);
    destroy_ctx(ctx);
    return ERROR_NONE;
}

// endregion

// region Presence signals

constexpr auto* PRESENCE_TASK_NAME = "bluez_presence";
constexpr int PRESENCE_RECONNECT_MS = 5000;
constexpr const char* PRESENCE_MATCH_RULES[] = {
    "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager'",
    "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'",
};

/** @return true when the interfaces of InterfacesAdded or InterfacesRemoved include the adapter */
bool lists_adapter(DBusMessage* message) {
    DBusMessageIter iter;
    if (!dbus_message_iter_init(message, &iter) || !dbus_message_iter_next(&iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }
    DBusMessageIter items;
    dbus_message_iter_recurse(&iter, &items);
    while (dbus_message_iter_get_arg_type(&items) != DBUS_TYPE_INVALID) {
        DBusMessageIter item = items;
        // InterfacesAdded has a dictionary of interfaces, InterfacesRemoved an array of names
        if (dbus_message_iter_get_arg_type(&items) == DBUS_TYPE_DICT_ENTRY) {
            dbus_message_iter_recurse(&items, &item);
        }
        if (dbus_message_iter_get_arg_type(&item) == DBUS_TYPE_STRING) {
            const char* name = nullptr;
            dbus_message_iter_get_basic(&item, &name);
            if (strcmp(name, ADAPTER_INTERFACE) == 0) {
                return true;
            }
        }
        dbus_message_iter_next(&items);
    }
    return false;
}

/** An adapter was added or removed, or BlueZ started or stopped */
bool changes_presence(DBusMessage* message) {
    if (dbus_message_is_signal(message, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        return true;
    }
    return (dbus_message_is_signal(message, OBJECT_MANAGER_INTERFACE, "InterfacesAdded") ||
            dbus_message_is_signal(message, OBJECT_MANAGER_INTERFACE, "InterfacesRemoved")) &&
        lists_adapter(message);
}

// endregion

// region Presence watch

/** Watches the signals that change the presence of the device, so it's probed on a change instead of polled */
struct PresenceWatch {
    Mutex mutex {};
    Device* device = nullptr;
    bool started = false;

    PresenceWatch() { mutex_construct(&mutex); }
};

PresenceWatch& presence() {
    static PresenceWatch* instance = tt::newObject<PresenceWatch>();
    check(instance != nullptr);
    return *instance;
}

void notify_presence() {
    auto& state = presence();
    mutex_lock(&state.mutex);
    if (state.device != nullptr) {
        device_hotplug_notify(state.device);
    }
    mutex_unlock(&state.mutex);
}

DBusHandlerResult on_presence_signal(DBusConnection*, DBusMessage* message, void*) {
    if (dbus_message_get_type(message) == DBUS_MESSAGE_TYPE_SIGNAL && changes_presence(message)) {
        notify_presence();
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/** @return the connection with the signal matches, or nullptr when there is no system bus or the filter can't be added */
DBusConnection* open_presence_connection() {
    const PosixDbusLock dbus_lock;
    dbus_threads_init_default();
    DBusConnection* connection = open_system_bus();
    if (connection == nullptr) {
        return nullptr;
    }
    for (const char* rule : PRESENCE_MATCH_RULES) {
        dbus_bus_add_match(connection, rule, nullptr);
    }
    if (!dbus_connection_add_filter(connection, on_presence_signal, nullptr, nullptr)) {
        close_system_bus(connection);
        return nullptr;
    }
    return connection;
}

void close_presence_connection(DBusConnection* connection) {
    const PosixDbusLock dbus_lock;
    dbus_connection_remove_filter(connection, on_presence_signal, nullptr);
    close_system_bus(connection);
}

int32_t presence_main(void*) {
    while (true) {
        DBusConnection* connection = open_presence_connection();
        if (connection == nullptr) {
            delay_millis(PRESENCE_RECONNECT_MS);
            continue;
        }
        int fd = -1;
        {
            const PosixDbusLock dbus_lock;
            if (!dbus_connection_get_unix_fd(connection, &fd)) {
                fd = -1;
            }
        }
        // Signals that were sent before the matches were added are missed
        notify_presence();
        while (fd >= 0) {
            {
                const PosixDbusLock dbus_lock;
                dbus_connection_read_write(connection, 0);
                while (dbus_connection_dispatch(connection) == DBUS_DISPATCH_DATA_REMAINS) {
                }
            }
            pollfd poll_fd = { .fd = fd, .events = POLLIN, .revents = 0 };
            if (poll(&poll_fd, 1, -1) < 0 && errno != EINTR) {
                break;
            }
            if ((poll_fd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                LOG_W(TAG, "The connection for presence changes was lost");
                break;
            }
        }
        close_presence_connection(connection);
        delay_millis(PRESENCE_RECONNECT_MS);
    }
}

/** One device per driver is watched, others are polled */
error_t watch(Device* device, bool enable) {
    auto& state = presence();
    error_t error = ERROR_NONE;
    mutex_lock(&state.mutex);
    if (!enable) {
        if (state.device == device) {
            state.device = nullptr;
        }
    } else if (state.device != nullptr) {
        error = ERROR_RESOURCE_BUSY;
    } else if (!state.started) {
        // Connects on its own task, as connecting blocks. It runs until the system stops.
        auto* thread = thread_alloc_full(PRESENCE_TASK_NAME, 8192, presence_main, nullptr, -1);
        if (thread == nullptr) {
            error = ERROR_OUT_OF_MEMORY;
        } else {
            // A task that blocks in a system call keeps the CPU of the simulator, so it gets the priority of the idle
            // task, which then takes turns with it
            thread_set_priority(thread, THREAD_PRIORITY_NONE);
            if (thread_start(thread) != ERROR_NONE) {
                thread_free(thread);
                error = ERROR_RESOURCE;
            } else {
                state.started = true;
            }
        }
    }
    if (enable && error == ERROR_NONE) {
        state.device = device;
    }
    mutex_unlock(&state.mutex);
    return error;
}

// endregion


} // namespace

extern "C" {

Driver bluez_bluetooth_driver = {
    .name = "bluez_bluetooth",
    .compatible = (const char*[]) { "bluez,bluetooth", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = probe,
    .api = (const void*)&bluez_bluetooth_api,
    .device_type = &BLUETOOTH_TYPE,
    .watch = watch,
    .internal = nullptr
};

} // extern "C"
