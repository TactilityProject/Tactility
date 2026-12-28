// SPDX-License-Identifier: Apache-2.0

// The GATT client of BlueZ: connected peers become BLE_PEER_TYPE devices.
// Their characteristics and descriptors are D-Bus objects, and notifications arrive as
// PropertiesChanged signals of the Value of a characteristic, which the worker dispatches.

#include "bluez_gatt.h"

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/posix_dbus.h>
#include <tactility/time.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#define TAG "bluez_gatt"

namespace {

constexpr auto* BLUEZ_SERVICE = "org.bluez";
constexpr auto* SERVICE_INTERFACE = "org.bluez.GattService1";
constexpr auto* CHARACTERISTIC_INTERFACE = "org.bluez.GattCharacteristic1";
constexpr auto* DESCRIPTOR_INTERFACE = "org.bluez.GattDescriptor1";
constexpr auto* DEVICE_INTERFACE = "org.bluez.Device1";
constexpr auto* PROPERTIES_INTERFACE = "org.freedesktop.DBus.Properties";
constexpr auto* OBJECT_MANAGER_INTERFACE = "org.freedesktop.DBus.ObjectManager";
constexpr auto* NOTIFICATION_MATCH_RULE =
    "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
    "member='PropertiesChanged',arg0='org.bluez.GattCharacteristic1'";

constexpr auto* OWNER_MATCH_RULE =
    "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
    "member='NameOwnerChanged',arg0='org.bluez'";
constexpr auto* BUS_SERVICE = "org.freedesktop.DBus";

constexpr size_t MAX_PEER_DEVICES = 8;
// A peer whose driver failed to start is tried again after this time
constexpr uint32_t START_RETRY_MS = 10000;
// Waits for the drivers of the peer devices that can't stop yet when the client is destroyed
constexpr int DESTROY_TEARDOWN_ATTEMPTS = 50;
constexpr size_t DEVICE_NAME_SIZE = 16;
constexpr uint16_t DEFAULT_MTU = 23;
constexpr int MAX_TIMEOUT_MS = 60000;

struct MessageDeleter {
    void operator()(DBusMessage* message) const { dbus_message_unref(message); }
};
using Message = std::unique_ptr<DBusMessage, MessageDeleter>;

struct Attribute {
    uint16_t handle;
    std::string path;
    bool isDescriptor;
};

struct BluezPeer {
    BluezGatt* gatt = nullptr;
    std::string path;
    BtAddr addr = {};
    std::string name;
    char deviceName[DEVICE_NAME_SIZE] = {};
    uint16_t mtu = DEFAULT_MTU;
    std::vector<Attribute> attributes;
    // The services point into the characteristics, and those into the descriptors
    std::vector<BleGattService> services;
    std::vector<BleGattCharacteristic> characteristics;
    std::vector<BleGattDescriptor> descriptors;
    BlePeerConfig config = {};
    // From device_create(). Its release frees the peer, and the worker holds a reference until it removed the device.
    Device* device = nullptr;
    // Only used by the worker, which also dispatches the notifications
    bool active = false;
    // Cleared when the peer disconnected, before its device stops
    std::atomic<bool> connected {true};
    // Set when the device was announced as bound
    bool bound = false;
    // The device couldn't be stopped yet
    bool retiring = false;
};

struct UnsupportedPeer {
    BtAddr addr;
    // 0 when no driver supports the peer, else when its driver may be started again
    TickType_t retryAt;
};

} // namespace

struct BluezGatt {
    Device* bluetooth = nullptr;
    DBusConnection* connection = nullptr;
    BluezPeerBoundCallback onBound = nullptr;
    void* context = nullptr;
    BluezPeer* peers[MAX_PEER_DEVICES] = {};
    // Connected peers without a driver, which aren't tried again until they reconnect
    std::vector<UnsupportedPeer> unsupported;
    // The unique bus name of BlueZ, the only sender of notifications. Used by the dispatching worker.
    std::string bluezOwner;
};

namespace {

// region D-Bus helpers

int to_timeout_ms(TickType_t timeout) {
    const TickType_t max_ticks = pdMS_TO_TICKS(MAX_TIMEOUT_MS);
    return static_cast<int>((std::min(timeout, max_ticks) * 1000) / configTICK_RATE_HZ);
}

/** Call with the D-Bus lock held */
Message call(DBusConnection* connection, DBusMessage* message, int timeout_ms, error_t* out_error) {
    DBusError error;
    dbus_error_init(&error);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(connection, message, std::max(timeout_ms, 1), &error);
    dbus_message_unref(message);
    *out_error = ERROR_NONE;
    if (reply == nullptr) {
        LOG_W(TAG, "Call failed: %s", error.message != nullptr ? error.message : "");
        if (error.name != nullptr && strcmp(error.name, DBUS_ERROR_NO_REPLY) == 0) {
            *out_error = ERROR_TIMEOUT;
        } else if (error.name != nullptr && strstr(error.name, "NotPermitted") != nullptr) {
            *out_error = ERROR_NOT_ALLOWED;
        } else if (error.name != nullptr && strstr(error.name, "NotSupported") != nullptr) {
            *out_error = ERROR_NOT_SUPPORTED;
        } else {
            *out_error = ERROR_RESOURCE;
        }
        dbus_error_free(&error);
    }
    return Message(reply);
}

void append_empty_options(DBusMessageIter* iter) {
    DBusMessageIter options;
    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "{sv}", &options);
    dbus_message_iter_close_container(iter, &options);
}

/** Reads the value of a variant that holds ay */
std::vector<uint8_t> read_bytes(DBusMessageIter* variant) {
    std::vector<uint8_t> bytes;
    if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY || dbus_message_iter_get_element_type(variant) != DBUS_TYPE_BYTE) {
        return bytes;
    }
    DBusMessageIter array;
    dbus_message_iter_recurse(variant, &array);
    const uint8_t* data = nullptr;
    int length = 0;
    dbus_message_iter_get_fixed_array(&array, &data, &length);
    bytes.assign(data, data + length);
    return bytes;
}

/** The ATT handle that BlueZ puts at the end of the object path, such as char000d */
uint16_t handle_from_path(const std::string& path) {
    const size_t start = path.size() >= 4 ? path.size() - 4 : 0;
    return static_cast<uint16_t>(strtoul(path.c_str() + start, nullptr, 16));
}

bool is_child_path(const char* path, const std::string& parent) {
    return strncmp(path, parent.c_str(), parent.size()) == 0 && path[parent.size()] == '/';
}

const char* get_string(DBusMessageIter* value) {
    const char* text = nullptr;
    const int type = dbus_message_iter_get_arg_type(value);
    if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH) {
        dbus_message_iter_get_basic(value, &text);
    }
    return text;
}

/** Calls function(key, value) for every entry of an a{sv} */
template<typename Function>
void for_each_property(DBusMessageIter* properties, Function function) {
    while (dbus_message_iter_get_arg_type(properties) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, value;
        const char* key = nullptr;
        dbus_message_iter_recurse(properties, &entry);
        dbus_message_iter_get_basic(&entry, &key);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &value);
        function(key, &value);
        dbus_message_iter_next(properties);
    }
}

// endregion

// region GATT database

struct FoundService {
    std::string path;
    BleUuid uuid;
};

struct FoundCharacteristic {
    std::string path;
    std::string service;
    BleUuid uuid;
    uint8_t properties;
};

struct FoundDescriptor {
    std::string path;
    std::string characteristic;
    BleUuid uuid;
};

uint8_t parse_flags(DBusMessageIter* value) {
    uint8_t properties = 0;
    if (dbus_message_iter_get_arg_type(value) != DBUS_TYPE_ARRAY) {
        return properties;
    }
    DBusMessageIter flags;
    dbus_message_iter_recurse(value, &flags);
    while (dbus_message_iter_get_arg_type(&flags) == DBUS_TYPE_STRING) {
        const char* flag = nullptr;
        dbus_message_iter_get_basic(&flags, &flag);
        if (strcmp(flag, "broadcast") == 0) properties |= BLE_GATT_PROPERTY_BROADCAST;
        else if (strcmp(flag, "read") == 0) properties |= BLE_GATT_PROPERTY_READ;
        else if (strcmp(flag, "write-without-response") == 0) properties |= BLE_GATT_PROPERTY_WRITE_NO_RESPONSE;
        else if (strcmp(flag, "write") == 0) properties |= BLE_GATT_PROPERTY_WRITE;
        else if (strcmp(flag, "notify") == 0) properties |= BLE_GATT_PROPERTY_NOTIFY;
        else if (strcmp(flag, "indicate") == 0) properties |= BLE_GATT_PROPERTY_INDICATE;
        dbus_message_iter_next(&flags);
    }
    return properties;
}

/** Reads the primary services of the peer with their characteristics and descriptors. Call with the D-Bus lock held. */
bool read_database(BluezGatt* gatt, BluezPeer* peer) {
    error_t error;
    Message reply = call(gatt->connection, dbus_message_new_method_call(BLUEZ_SERVICE, "/", OBJECT_MANAGER_INTERFACE, "GetManagedObjects"), 5000, &error);
    DBusMessageIter iter, objects;
    if (reply == nullptr || !dbus_message_iter_init(reply.get(), &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }

    std::vector<FoundService> services;
    std::vector<FoundCharacteristic> characteristics;
    std::vector<FoundDescriptor> descriptors;
    dbus_message_iter_recurse(&iter, &objects);
    while (dbus_message_iter_get_arg_type(&objects) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter object, interfaces;
        const char* path = nullptr;
        dbus_message_iter_recurse(&objects, &object);
        dbus_message_iter_get_basic(&object, &path);
        dbus_message_iter_next(&object);
        dbus_message_iter_recurse(&object, &interfaces);
        if (is_child_path(path, peer->path)) {
            while (dbus_message_iter_get_arg_type(&interfaces) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter interface_entry, properties;
                const char* interface = nullptr;
                dbus_message_iter_recurse(&interfaces, &interface_entry);
                dbus_message_iter_get_basic(&interface_entry, &interface);
                dbus_message_iter_next(&interface_entry);
                dbus_message_iter_recurse(&interface_entry, &properties);
                const char* uuid = nullptr;
                const char* parent = nullptr;
                bool primary = true;
                uint8_t flags = 0;
                for_each_property(&properties, [&](const char* key, DBusMessageIter* value) {
                    if (strcmp(key, "UUID") == 0) {
                        uuid = get_string(value);
                    } else if (strcmp(key, "Service") == 0 || strcmp(key, "Characteristic") == 0) {
                        parent = get_string(value);
                    } else if (strcmp(key, "Primary") == 0 && dbus_message_iter_get_arg_type(value) == DBUS_TYPE_BOOLEAN) {
                        dbus_bool_t is_primary = TRUE;
                        dbus_message_iter_get_basic(value, &is_primary);
                        primary = is_primary != 0;
                    } else if (strcmp(key, "Flags") == 0) {
                        flags = parse_flags(value);
                    } else if (strcmp(key, "MTU") == 0 && dbus_message_iter_get_arg_type(value) == DBUS_TYPE_UINT16) {
                        dbus_uint16_t mtu = DEFAULT_MTU;
                        dbus_message_iter_get_basic(value, &mtu);
                        peer->mtu = mtu;
                    }
                });
                BleUuid parsed;
                if (uuid != nullptr && ble_uuid_parse(uuid, &parsed)) {
                    if (strcmp(interface, SERVICE_INTERFACE) == 0 && primary) {
                        services.push_back({ path, parsed });
                    } else if (strcmp(interface, CHARACTERISTIC_INTERFACE) == 0 && parent != nullptr) {
                        characteristics.push_back({ path, parent, parsed, flags });
                    } else if (strcmp(interface, DESCRIPTOR_INTERFACE) == 0 && parent != nullptr) {
                        descriptors.push_back({ path, parent, parsed });
                    }
                }
                dbus_message_iter_next(&interfaces);
            }
        }
        dbus_message_iter_next(&objects);
    }

    auto by_handle = [](const auto& a, const auto& b) { return handle_from_path(a.path) < handle_from_path(b.path); };
    std::sort(services.begin(), services.end(), by_handle);
    std::sort(characteristics.begin(), characteristics.end(), by_handle);
    std::sort(descriptors.begin(), descriptors.end(), by_handle);

    // Reserved, as the services and characteristics point into the vectors
    peer->services.reserve(services.size());
    peer->characteristics.reserve(characteristics.size());
    peer->descriptors.reserve(descriptors.size());
    for (const auto& found_service : services) {
        BleGattService service = {};
        service.uuid = found_service.uuid;
        service.characteristics = peer->characteristics.data() + peer->characteristics.size();
        for (const auto& found_characteristic : characteristics) {
            if (found_characteristic.service != found_service.path) {
                continue;
            }
            BleGattCharacteristic characteristic = {};
            characteristic.uuid = found_characteristic.uuid;
            characteristic.handle = handle_from_path(found_characteristic.path);
            characteristic.properties = found_characteristic.properties;
            characteristic.descriptors = peer->descriptors.data() + peer->descriptors.size();
            peer->attributes.push_back({ characteristic.handle, found_characteristic.path, false });
            for (const auto& found_descriptor : descriptors) {
                if (found_descriptor.characteristic != found_characteristic.path) {
                    continue;
                }
                BleGattDescriptor descriptor = { found_descriptor.uuid, handle_from_path(found_descriptor.path) };
                peer->descriptors.push_back(descriptor);
                peer->attributes.push_back({ descriptor.handle, found_descriptor.path, true });
                characteristic.descriptor_count++;
            }
            peer->characteristics.push_back(characteristic);
            service.characteristic_count++;
        }
        peer->services.push_back(service);
    }
    return true;
}

const Attribute* find_attribute(const BluezPeer* peer, uint16_t handle) {
    for (const auto& attribute : peer->attributes) {
        if (attribute.handle == handle) {
            return &attribute;
        }
    }
    return nullptr;
}

// endregion

// region Transport

error_t transport_read(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t timeout) {
    auto* peer = static_cast<BluezPeer*>(context);
    // Taken before the check, as bluez_gatt_destroy() takes it between the disconnect and freeing the client
    const PosixDbusLock dbus_lock;
    if (!peer->connected) {
        return ERROR_INVALID_STATE;
    }
    const Attribute* attribute = find_attribute(peer, handle);
    if (attribute == nullptr) {
        return ERROR_NOT_FOUND;
    }
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, attribute->path.c_str(),
        attribute->isDescriptor ? DESCRIPTOR_INTERFACE : CHARACTERISTIC_INTERFACE, "ReadValue");
    DBusMessageIter iter;
    dbus_message_iter_init_append(message, &iter);
    append_empty_options(&iter);
    error_t error;
    Message reply = call(peer->gatt->connection, message, to_timeout_ms(timeout), &error);
    if (reply == nullptr) {
        return error;
    }
    if (!dbus_message_iter_init(reply.get(), &iter)) {
        return ERROR_RESOURCE;
    }
    const std::vector<uint8_t> value = read_bytes(&iter);
    *out_length = value.size();
    memcpy(data, value.data(), std::min(capacity, value.size()));
    return ERROR_NONE;
}

error_t transport_write(void* context, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout) {
    auto* peer = static_cast<BluezPeer*>(context);
    // Taken before the check, as bluez_gatt_destroy() takes it between the disconnect and freeing the client
    const PosixDbusLock dbus_lock;
    if (!peer->connected) {
        return ERROR_INVALID_STATE;
    }
    const Attribute* attribute = find_attribute(peer, handle);
    if (attribute == nullptr) {
        return ERROR_NOT_FOUND;
    }
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, attribute->path.c_str(),
        attribute->isDescriptor ? DESCRIPTOR_INTERFACE : CHARACTERISTIC_INTERFACE, "WriteValue");
    DBusMessageIter iter, array, options, entry, variant;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE_AS_STRING, &array);
    dbus_message_iter_append_fixed_array(&array, DBUS_TYPE_BYTE, &data, static_cast<int>(length));
    dbus_message_iter_close_container(&iter, &array);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &options);
    if (!attribute->isDescriptor) {
        const char* key = "type";
        const char* type = with_response ? "request" : "command";
        dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant);
        dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &type);
        dbus_message_iter_close_container(&entry, &variant);
        dbus_message_iter_close_container(&options, &entry);
    }
    dbus_message_iter_close_container(&iter, &options);

    if (timeout == 0) {
        dbus_message_set_no_reply(message, TRUE);
        const bool sent = dbus_connection_send(peer->gatt->connection, message, nullptr);
        dbus_message_unref(message);
        return sent ? ERROR_NONE : ERROR_RESOURCE;
    }
    error_t error;
    call(peer->gatt->connection, message, to_timeout_ms(timeout), &error);
    return error;
}

error_t transport_set_notify(void* context, uint16_t handle, bool enabled, TickType_t timeout) {
    auto* peer = static_cast<BluezPeer*>(context);
    // Taken before the check, as bluez_gatt_destroy() takes it between the disconnect and freeing the client
    const PosixDbusLock dbus_lock;
    if (!peer->connected) {
        return ERROR_INVALID_STATE;
    }
    const Attribute* attribute = find_attribute(peer, handle);
    if (attribute == nullptr || attribute->isDescriptor) {
        return ERROR_NOT_FOUND;
    }
    DBusMessage* message = dbus_message_new_method_call(BLUEZ_SERVICE, attribute->path.c_str(),
        CHARACTERISTIC_INTERFACE, enabled ? "StartNotify" : "StopNotify");
    error_t error;
    call(peer->gatt->connection, message, to_timeout_ms(timeout), &error);
    return error;
}

uint16_t transport_get_mtu(void* context) {
    return static_cast<BluezPeer*>(context)->mtu;
}

error_t transport_disconnect(void* context) {
    auto* peer = static_cast<BluezPeer*>(context);
    // Taken before the check, as bluez_gatt_destroy() takes it between the disconnect and freeing the client
    const PosixDbusLock dbus_lock;
    if (!peer->connected) {
        return ERROR_INVALID_STATE;
    }
    error_t error;
    call(peer->gatt->connection, dbus_message_new_method_call(BLUEZ_SERVICE, peer->path.c_str(), DEVICE_INTERFACE, "Disconnect"), 5000, &error);
    return error;
}

bool transport_is_connected(void* context) {
    return static_cast<BluezPeer*>(context)->connected.load();
}

// BlueZ doesn't expose the signal strength and the parameters of a connected LE link
const BlePeerTransportApi TRANSPORT_API = {
    .read = transport_read,
    .write = transport_write,
    .set_notify = transport_set_notify,
    .get_mtu = transport_get_mtu,
    .disconnect = transport_disconnect,
    .is_connected = transport_is_connected,
    .get_rssi = nullptr,
    .set_connection_params = nullptr,
    .set_phy = nullptr,
    .set_data_length = nullptr,
};

// endregion

// region Notifications

DBusHandlerResult on_message(DBusConnection*, DBusMessage* message, void* context) {
    auto* gatt = static_cast<BluezGatt*>(context);
    const char* sender = dbus_message_get_sender(message);
    if (dbus_message_is_signal(message, BUS_SERVICE, "NameOwnerChanged") && sender != nullptr && strcmp(sender, BUS_SERVICE) == 0) {
        const char* name = nullptr;
        const char* old_owner = nullptr;
        const char* new_owner = nullptr;
        if (dbus_message_get_args(message, nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old_owner, DBUS_TYPE_STRING, &new_owner, DBUS_TYPE_INVALID) &&
            strcmp(name, BLUEZ_SERVICE) == 0) {
            gatt->bluezOwner = new_owner;
        }
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    if (!dbus_message_is_signal(message, PROPERTIES_INTERFACE, "PropertiesChanged")) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    // Other clients of the bus can send signals to this connection too
    if (sender == nullptr || gatt->bluezOwner.empty() || gatt->bluezOwner != sender) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    const char* path = dbus_message_get_path(message);
    DBusMessageIter iter, properties;
    const char* interface = nullptr;
    if (path == nullptr || !dbus_message_iter_init(message, &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_STRING) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    dbus_message_iter_get_basic(&iter, &interface);
    if (strcmp(interface, CHARACTERISTIC_INTERFACE) != 0 || !dbus_message_iter_next(&iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    for (auto* peer : gatt->peers) {
        if (peer == nullptr || !peer->active || !is_child_path(path, peer->path)) {
            continue;
        }
        const uint16_t handle = handle_from_path(path);
        dbus_message_iter_recurse(&iter, &properties);
        for_each_property(&properties, [peer, handle](const char* key, DBusMessageIter* value) {
            if (strcmp(key, "Value") == 0) {
                const std::vector<uint8_t> bytes = read_bytes(value);
                ble_peer_notify(peer->device, handle, bytes.data(), bytes.size());
            }
        });
        break;
    }
    // Other filters can be interested too
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

// endregion

// region Peer devices

bool is_unsupported(const BluezGatt* gatt, const BtAddr addr) {
    const TickType_t now = get_ticks();
    return std::any_of(gatt->unsupported.begin(), gatt->unsupported.end(), [addr, now](const UnsupportedPeer& peer) {
        return memcmp(peer.addr, addr, BT_ADDR_LEN) == 0 && (peer.retryAt == 0 || static_cast<int32_t>(peer.retryAt - now) > 0);
    });
}

void set_unsupported(BluezGatt* gatt, const BtAddr addr, TickType_t retryAt) {
    auto& unsupported = gatt->unsupported;
    unsupported.erase(std::remove_if(unsupported.begin(), unsupported.end(), [addr](const UnsupportedPeer& peer) {
        return memcmp(peer.addr, addr, BT_ADDR_LEN) == 0;
    }), unsupported.end());
    UnsupportedPeer peer;
    memcpy(peer.addr, addr, BT_ADDR_LEN);
    peer.retryAt = retryAt;
    unsupported.push_back(peer);
}

void release_peer(void* peer) {
    tt::deleteObject(static_cast<BluezPeer*>(peer));
}

bool is_connected(const BluezConnectedPeer* peers, size_t count, const BtAddr addr) {
    for (size_t i = 0; i < count; i++) {
        if (memcmp(peers[i].addr, addr, BT_ADDR_LEN) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * Tears the device of a peer down, and frees the peer when that completed
 * @return true when the peer was freed
 */
bool remove_peer(BluezGatt* gatt, size_t slot) {
    BluezPeer* peer = gatt->peers[slot];
    peer->active = false;
    peer->connected.store(false);
    if (peer->bound) {
        peer->bound = false;
        if (gatt->onBound != nullptr) {
            gatt->onBound(gatt->context, peer->addr, false);
        }
    }
    if (device_stop_remove(peer->device) != ERROR_NONE) {
        if (!peer->retiring) {
            LOG_W(TAG, "%s can't stop yet, it is removed later", peer->deviceName);
        }
        peer->retiring = true;
        return false;
    }
    gatt->peers[slot] = nullptr;
    device_put(peer->device);
    return true;
}

void add_peer(BluezGatt* gatt, const BluezConnectedPeer& connected) {
    auto* free_slot = std::find(std::begin(gatt->peers), std::end(gatt->peers), nullptr);
    if (free_slot == std::end(gatt->peers)) {
        return;
    }
    auto* peer = tt::newObject<BluezPeer>();
    if (peer == nullptr) {
        return;
    }
    peer->gatt = gatt;
    peer->path = connected.path;
    memcpy(peer->addr, connected.addr, BT_ADDR_LEN);
    peer->name = connected.name;
    snprintf(peer->deviceName, sizeof(peer->deviceName), "ble_peer%u", static_cast<unsigned>(free_slot - std::begin(gatt->peers)));

    bool read;
    {
        const PosixDbusLock dbus_lock;
        read = read_database(gatt, peer);
    }
    if (!read) {
        tt::deleteObject(peer);
        return;
    }
    memcpy(peer->config.addr, peer->addr, BT_ADDR_LEN);
    peer->config.name = peer->name.c_str();
    peer->config.services = peer->services.data();
    peer->config.service_count = peer->services.size();
    peer->config.transport = &TRANSPORT_API;
    peer->config.transport_context = peer;

    std::vector<BleUuid> uuids;
    for (const auto& service : peer->services) {
        uuids.push_back(service.uuid);
    }
    if (!ble_peer_is_supported(uuids.data(), uuids.size())) {
        // BlueZ itself can use the connection, e.g. for HID, so it stays
        set_unsupported(gatt, peer->addr, 0);
        tt::deleteObject(peer);
        return;
    }
    if (device_create(gatt->bluetooth, peer->deviceName, &peer->config, sizeof(peer->config), &peer->device) != ERROR_NONE) {
        tt::deleteObject(peer);
        return;
    }
    device_set_release(peer->device, release_peer, peer);
    if (ble_peer_add_start(peer->device) != ERROR_NONE) {
        set_unsupported(gatt, peer->addr, get_ticks() + millis_to_ticks(START_RETRY_MS));
        peer->connected.store(false);
        device_destroy(peer->device);
        return;
    }
    peer->active = true;
    peer->bound = true;
    *free_slot = peer;
    if (gatt->onBound != nullptr) {
        gatt->onBound(gatt->context, peer->addr, true);
    }
}

// endregion

} // namespace

BluezGatt* bluez_gatt_create(Device* bluetooth, DBusConnection* connection, BluezPeerBoundCallback on_bound, void* context) {
    auto* gatt = tt::newObject<BluezGatt>();
    if (gatt == nullptr) {
        return nullptr;
    }
    gatt->bluetooth = bluetooth;
    gatt->connection = connection;
    gatt->onBound = on_bound;
    gatt->context = context;
    dbus_bus_add_match(connection, NOTIFICATION_MATCH_RULE, nullptr);
    dbus_bus_add_match(connection, OWNER_MATCH_RULE, nullptr);
    if (!dbus_connection_add_filter(connection, on_message, gatt, nullptr)) {
        dbus_bus_remove_match(connection, OWNER_MATCH_RULE, nullptr);
        dbus_bus_remove_match(connection, NOTIFICATION_MATCH_RULE, nullptr);
        tt::deleteObject(gatt);
        return nullptr;
    }
    const char* name = BLUEZ_SERVICE;
    DBusMessage* message = dbus_message_new_method_call(BUS_SERVICE, "/org/freedesktop/DBus", BUS_SERVICE, "GetNameOwner");
    dbus_message_append_args(message, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    error_t error;
    const Message reply = call(connection, message, 5000, &error);
    const char* owner = nullptr;
    if (reply != nullptr && dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID)) {
        gatt->bluezOwner = owner;
    }
    return gatt;
}

void bluez_gatt_destroy(BluezGatt* gatt) {
    bool freed = false;
    for (int attempt = 0; attempt < DESTROY_TEARDOWN_ATTEMPTS && !freed; attempt++) {
        if (attempt > 0) {
            delay_millis(20);
        }
        freed = true;
        for (size_t i = 0; i < MAX_PEER_DEVICES; i++) {
            if (gatt->peers[i] != nullptr && !remove_peer(gatt, i)) {
                freed = false;
            }
        }
    }
    {
        const PosixDbusLock dbus_lock;
        dbus_connection_remove_filter(gatt->connection, on_message, gatt);
        dbus_bus_remove_match(gatt->connection, OWNER_MATCH_RULE, nullptr);
        dbus_bus_remove_match(gatt->connection, NOTIFICATION_MATCH_RULE, nullptr);
    }
    if (!freed) {
        // Their drivers still use the client
        LOG_E(TAG, "Peer devices can't stop, their memory is leaked");
        return;
    }
    tt::deleteObject(gatt);
}

void bluez_gatt_sync(BluezGatt* gatt, const BluezConnectedPeer* peers, size_t count) {
    for (size_t i = 0; i < MAX_PEER_DEVICES; i++) {
        if (gatt->peers[i] != nullptr && (gatt->peers[i]->retiring || !is_connected(peers, count, gatt->peers[i]->addr))) {
            remove_peer(gatt, i);
        }
    }
    gatt->unsupported.erase(std::remove_if(gatt->unsupported.begin(), gatt->unsupported.end(), [peers, count](const UnsupportedPeer& peer) {
        return !is_connected(peers, count, peer.addr);
    }), gatt->unsupported.end());

    for (size_t i = 0; i < count; i++) {
        const bool exists = std::any_of(std::begin(gatt->peers), std::end(gatt->peers), [&](const BluezPeer* peer) {
            return peer != nullptr && memcmp(peer->addr, peers[i].addr, BT_ADDR_LEN) == 0;
        });
        if (!exists && !is_unsupported(gatt, peers[i].addr)) {
            add_peer(gatt, peers[i]);
        }
    }
}

void bluez_gatt_retry_unsupported(BluezGatt* gatt) {
    gatt->unsupported.erase(std::remove_if(gatt->unsupported.begin(), gatt->unsupported.end(), [](const UnsupportedPeer& peer) {
        return peer.retryAt == 0;
    }), gatt->unsupported.end());
}
