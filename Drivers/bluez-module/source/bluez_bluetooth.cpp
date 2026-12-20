// SPDX-License-Identifier: Apache-2.0

// Bluetooth of the Linux host, through the D-Bus API of BlueZ.
// BlueZ owns the pairings. Tactility connects to HID devices (keyboards, mice) as their host.
// A worker thread polls the state of BlueZ, turns changes into BtEvents, completes the pairings
// and connections that were started asynchronously, and answers the pairing agent requests.

#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/posix_dbus.h>
#include <tactility/time.h>

#include <dbus/dbus.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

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
constexpr auto* LEGACY_PIN_CODE = "0000";

constexpr int CALL_TIMEOUT_MS = 5000;
constexpr int PAIR_TIMEOUT_MS = 60000;
constexpr uint32_t POLL_INTERVAL_MS = 200;
constexpr uint32_t SCAN_DURATION_MS = 10000;
constexpr size_t PATH_LENGTH = 128;
constexpr size_t MAX_PEERS = 64;

struct MessageDeleter {
    void operator()(DBusMessage* message) const { dbus_message_unref(message); }
};
using Message = ::std::unique_ptr<DBusMessage, MessageDeleter>;

struct Peer {
    char path[PATH_LENGTH] = {};
    BtPeerRecord record = {};
    bool has_rssi = false;
    bool is_hid = false;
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
        } else if (strcmp(key, "UUIDs") == 0 && type == DBUS_TYPE_ARRAY) {
            DBusMessageIter uuids;
            dbus_message_iter_recurse(&value, &uuids);
            while (dbus_message_iter_get_arg_type(&uuids) == DBUS_TYPE_STRING) {
                const char* uuid = nullptr;
                dbus_message_iter_get_basic(&uuids, &uuid);
                peer->is_hid = peer->is_hid || is_hid_uuid(uuid);
                dbus_message_iter_next(&uuids);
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
        mutex_lock(&sub->internal.ring_mutex);
        if (sub->internal.count < BT_EVENT_QUEUE_CAPACITY) {
            uint8_t tail = (sub->internal.head + sub->internal.count) % BT_EVENT_QUEUE_CAPACITY;
            sub->internal.queue[tail] = event;
            sub->internal.count++;
        }
        mutex_unlock(&sub->internal.ring_mutex);
        task_event_group_signal(sub->internal.event_group, sub->bit);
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
    event.profile_state.profile = BT_PROFILE_HID_HOST;
    event.profile_state.state = state;
    publish_event(ctx, event);
}

void publish_pair_result(BluezCtx* ctx, const BtAddr addr, BtPairResult result) {
    BtEvent event = {};
    event.type = BT_EVENT_PAIR_RESULT;
    memcpy(event.pair_result.addr, addr, BT_ADDR_LEN);
    event.pair_result.result = result;
    event.pair_result.profile = BT_PROFILE_HID_HOST;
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

// Only pairings that Tactility started are approved, and services only for devices that are paired already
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

bool register_agent(BluezCtx* ctx) {
    static const DBusObjectPathVTable vtable = { nullptr, agent_message, nullptr, nullptr, nullptr, nullptr };
    if (!dbus_connection_register_object_path(ctx->connection, AGENT_PATH, &vtable, ctx)) {
        return false;
    }
    const char* path = AGENT_PATH;
    const char* capability = AGENT_CAPABILITY;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, "/org/bluez", AGENT_MANAGER_INTERFACE, "RegisterAgent");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_STRING, &capability, DBUS_TYPE_INVALID);
    if (call(ctx->connection, message) == nullptr) {
        return false;
    }
    return true;
}

void unregister_agent(BluezCtx* ctx) {
    const char* path = AGENT_PATH;
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, "/org/bluez", AGENT_MANAGER_INTERFACE, "UnregisterAgent");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID);
    call(ctx->connection, message);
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
            event.profile_state.profile = BT_PROFILE_HID_HOST;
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
            event.profile_state.profile = BT_PROFILE_HID_HOST;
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

int32_t worker_main(void* context) {
    auto* ctx = static_cast<BluezCtx*>(context);
    while (ctx->running.load()) {
        {
            const PosixDbusLock dbus_lock;
            // Answers agent requests and completes asynchronous calls without blocking
            dbus_connection_read_write(ctx->connection, 0);
            while (dbus_connection_dispatch(ctx->connection) == DBUS_DISPATCH_DATA_REMAINS) {
            }
            complete_async_call(ctx);
            stop_scan_if_done(ctx);
            refresh(ctx);
        }
        delay_millis(POLL_INTERVAL_MS);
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
    mutex_lock(&sub->internal.ring_mutex);
    for (size_t i = 0; i < ctx->snapshot.peer_count && sub->internal.count < BT_EVENT_QUEUE_CAPACITY; i++) {
        const Peer& peer = ctx->snapshot.peers[i];
        if (peer.is_hid && peer.record.connected) {
            BtEvent event = {};
            event.type = BT_EVENT_PROFILE_STATE_CHANGED;
            memcpy(event.profile_state.addr, peer.record.addr, BT_ADDR_LEN);
            event.profile_state.profile = BT_PROFILE_HID_HOST;
            event.profile_state.state = BT_PROFILE_STATE_CONNECTED;
            sub->internal.queue[(sub->internal.head + sub->internal.count) % BT_EVENT_QUEUE_CAPACITY] = event;
            sub->internal.count++;
        }
    }
    const bool queued = sub->internal.count > 0;
    mutex_unlock(&sub->internal.ring_mutex);
    mutex_unlock(&ctx->mutex);
    mutex_unlock(&ctx->subscriptions_mutex);
    if (queued) {
        task_event_group_signal(event_group, bit);
    }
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
        close_system_bus(ctx->connection);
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
    ctx->radio_state = ctx->snapshot.powered ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF;
    LOG_I(TAG, "Using %s", ctx->adapter_path);
    if (!register_agent(ctx)) {
        LOG_W(TAG, "Failed to register the pairing agent");
    }

    device_set_driver_data(device, ctx);

    ctx->running = true;
    ctx->thread = thread_alloc_full("bluez", 16384, worker_main, ctx, -1);
    if (ctx->thread == nullptr || thread_start(ctx->thread) != ERROR_NONE) {
        if (ctx->thread != nullptr) {
            thread_free(ctx->thread);
        }
        device_set_driver_data(device, nullptr);
        unregister_agent(ctx);
        destroy_ctx(ctx);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

// BlueZ keeps its state: stopping the device doesn't turn the radio off
error_t stop_device(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_NONE;

    ctx->running = false;
    thread_join(ctx->thread, portMAX_DELAY, millis_to_ticks(10));
    thread_free(ctx->thread);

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
    .internal = nullptr
};

} // extern "C"
