// SPDX-License-Identifier: Apache-2.0

// WiFi of the Linux host, through the D-Bus API of NetworkManager.
// NetworkManager owns the connections: connecting from Tactility creates or reuses a NetworkManager connection.
// A worker thread polls the state of NetworkManager and turns changes into WifiEvents.

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/wifi.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/posix_dbus.h>
#include <tactility/time.h>

#include <dbus/dbus.h>

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ifaddrs.h>
#include <memory>
#include <net/if.h>
#include <netinet/in.h>

#define TAG "nm_wifi"

namespace {

constexpr auto* NM_SERVICE = "org.freedesktop.NetworkManager";
constexpr auto* NM_PATH = "/org/freedesktop/NetworkManager";
constexpr auto* NM_INTERFACE = "org.freedesktop.NetworkManager";
constexpr auto* DEVICE_INTERFACE = "org.freedesktop.NetworkManager.Device";
constexpr auto* WIRELESS_INTERFACE = "org.freedesktop.NetworkManager.Device.Wireless";
constexpr auto* ACCESS_POINT_INTERFACE = "org.freedesktop.NetworkManager.AccessPoint";
constexpr auto* ACTIVE_CONNECTION_INTERFACE = "org.freedesktop.NetworkManager.Connection.Active";
constexpr auto* SETTINGS_PATH = "/org/freedesktop/NetworkManager/Settings";
constexpr auto* SETTINGS_INTERFACE = "org.freedesktop.NetworkManager.Settings";
constexpr auto* CONNECTION_INTERFACE = "org.freedesktop.NetworkManager.Settings.Connection";
constexpr auto* PROPERTIES_INTERFACE = "org.freedesktop.DBus.Properties";

constexpr int CALL_TIMEOUT_MS = 5000;
constexpr uint32_t POLL_INTERVAL_MS = 250;
constexpr uint32_t SCAN_TIMEOUT_MS = 15000;
constexpr uint32_t CONNECT_TIMEOUT_MS = 30000;
constexpr size_t PATH_LENGTH = 128;
constexpr size_t MAX_ACCESS_POINTS = 64;
constexpr size_t MAX_SAVED_CONNECTIONS = 4;

// NMActiveConnectionState
constexpr uint32_t NM_ACTIVE_CONNECTION_STATE_ACTIVATED = 2;
constexpr uint32_t NM_ACTIVE_CONNECTION_STATE_DEACTIVATED = 4;
// NMDeviceType
constexpr uint32_t NM_DEVICE_TYPE_WIFI = 2;
// NMDeviceState
constexpr uint32_t NM_DEVICE_STATE_PREPARE = 40;
constexpr uint32_t NM_DEVICE_STATE_ACTIVATED = 100;
constexpr uint32_t NM_DEVICE_STATE_FAILED = 120;
// NMDeviceStateReason
constexpr uint32_t NM_DEVICE_STATE_REASON_NO_SECRETS = 7;
constexpr uint32_t NM_DEVICE_STATE_REASON_SUPPLICANT_DISCONNECT = 8;
constexpr uint32_t NM_DEVICE_STATE_REASON_SSID_NOT_FOUND = 53;
// NM80211ApFlags and NM80211ApSecurityFlags
constexpr uint32_t NM_802_11_AP_FLAGS_PRIVACY = 0x1;
constexpr uint32_t NM_802_11_AP_SEC_KEY_MGMT_PSK = 0x100;
constexpr uint32_t NM_802_11_AP_SEC_KEY_MGMT_802_1X = 0x200;
constexpr uint32_t NM_802_11_AP_SEC_KEY_MGMT_SAE = 0x400;
constexpr uint32_t NM_802_11_AP_SEC_KEY_MGMT_OWE = 0x800;

struct MessageDeleter {
    void operator()(DBusMessage* message) const { dbus_message_unref(message); }
};
using Message = ::std::unique_ptr<DBusMessage, MessageDeleter>;

/** The part of the NetworkManager state that the worker compares between polls */
struct Snapshot {
    bool wireless_enabled = false;
    uint32_t device_state = 0;
    uint32_t state_reason = 0;
    int64_t last_scan = -1;
    char ssid[33] = {};
    uint8_t strength = 0;
    /** NMActiveConnectionState of NmWifiCtx::active_connection_path, 0 when there is none */
    uint32_t active_state = 0;
    /** NmWifiCtx::connect_generation when the reading started */
    uint32_t connect_generation = 0;
};

struct SavedConnections {
    char paths[MAX_SAVED_CONNECTIONS][PATH_LENGTH] = {};
    size_t count = 0;
};

struct AccessPointInfo {
    char ssid[33] = {};
    uint8_t strength = 0;
    uint32_t frequency = 0;
    uint32_t flags = 0;
    uint32_t wpa_flags = 0;
    uint32_t rsn_flags = 0;
};

struct NmWifiCtx {
    Device* device = nullptr;
    DBusConnection* connection = nullptr;
    char device_path[PATH_LENGTH] = {};
    char interface_name[IF_NAMESIZE] = {};

    Mutex mutex {};
    Snapshot snapshot {};
    WifiRadioState radio_state = WIFI_RADIO_STATE_OFF;
    WifiStationState station_state = WIFI_STATION_STATE_DISCONNECTED;
    bool scanning = false;
    int64_t scan_start_last_scan = -1;
    TickType_t scan_start_ticks = 0;
    char target_ssid[33] = {};
    /** A connection attempt of Tactility awaits its result */
    bool connect_pending = false;
    /** The activation of the attempt was accepted by NetworkManager */
    bool connect_submitted = false;
    TickType_t connect_start_ticks = 0;
    /** Incremented when an attempt starts and when its activation is accepted, so that older snapshots can't complete it */
    uint32_t connect_generation = 0;
    /** The active connection of the attempt, which decides its result */
    char active_connection_path[PATH_LENGTH] = {};
    /** The connection that new credentials created. It replaces the saved ones of the SSID when it connects. */
    char new_connection_path[PATH_LENGTH] = {};
    /** The saved connections of the SSID from before the attempt, which new credentials replace */
    SavedConnections replaced_connections {};

    Mutex subscriptions_mutex {};
    WifiEventSubscription* subscriptions = nullptr;

    Thread* thread = nullptr;
    std::atomic<bool> running { false };
};

#define GET_CTX(device) (static_cast<NmWifiCtx*>(device_get_driver_data(device)))

// region D-Bus helpers

Message call(DBusConnection* connection, DBusMessage* message) {
    DBusError error;
    dbus_error_init(&error);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(connection, message, CALL_TIMEOUT_MS, &error);
    if (reply == nullptr) {
        LOG_W(TAG, "%s.%s failed: %s", dbus_message_get_interface(message), dbus_message_get_member(message), error.message);
        dbus_error_free(&error);
    }
    dbus_message_unref(message);
    return Message(reply);
}

Message call_no_args(DBusConnection* connection, const char* path, const char* interface, const char* method) {
    return call(connection, dbus_message_new_method_call(NM_SERVICE, path, interface, method));
}

/** @param[out] value the content of the variant, valid while the returned message lives */
Message get_property(DBusConnection* connection, const char* path, const char* interface, const char* name, DBusMessageIter* value) {
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, path, PROPERTIES_INTERFACE, "Get");
    dbus_message_append_args(message, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    Message reply = call(connection, message);
    if (reply == nullptr) {
        return nullptr;
    }
    DBusMessageIter iter;
    if (!dbus_message_iter_init(reply.get(), &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_VARIANT) {
        return nullptr;
    }
    dbus_message_iter_recurse(&iter, value);
    return reply;
}

/**
 * Reads the state of an active connection
 * @return the state, NM_ACTIVE_CONNECTION_STATE_DEACTIVATED when NetworkManager confirms that the object is gone, or 0 when the read failed otherwise
 */
uint32_t read_active_state(DBusConnection* connection, const char* path) {
    const char* interface = ACTIVE_CONNECTION_INTERFACE;
    const char* name = "State";
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, path, PROPERTIES_INTERFACE, "Get");
    dbus_message_append_args(message, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    DBusError error;
    dbus_error_init(&error);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(connection, message, CALL_TIMEOUT_MS, &error);
    dbus_message_unref(message);
    uint32_t state = 0;
    if (reply != nullptr) {
        DBusMessageIter iter;
        DBusMessageIter value;
        if (dbus_message_iter_init(reply, &iter) && dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_VARIANT) {
            dbus_message_iter_recurse(&iter, &value);
            if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
                dbus_message_iter_get_basic(&value, &state);
            }
        }
        dbus_message_unref(reply);
    } else if (dbus_error_is_set(&error) && strcmp(error.name, DBUS_ERROR_UNKNOWN_OBJECT) == 0) {
        state = NM_ACTIVE_CONNECTION_STATE_DEACTIVATED;
    } else {
        LOG_W(TAG, "Reading the state of the active connection failed: %s", error.message);
    }
    dbus_error_free(&error);
    return state;
}

/** For numbers and booleans. Strings are only valid while the reply lives, see get_string_property(). */
template<typename T>
bool get_basic_property(DBusConnection* connection, const char* path, const char* interface, const char* name, int type, T* out) {
    DBusMessageIter value;
    Message reply = get_property(connection, path, interface, name, &value);
    if (reply == nullptr || dbus_message_iter_get_arg_type(&value) != type) {
        return false;
    }
    dbus_message_iter_get_basic(&value, out);
    return true;
}

bool get_bool_property(DBusConnection* connection, const char* path, const char* interface, const char* name, bool* out) {
    dbus_bool_t value;
    if (!get_basic_property(connection, path, interface, name, DBUS_TYPE_BOOLEAN, &value)) {
        return false;
    }
    *out = value != 0;
    return true;
}

/** Copies a string or object path property while its reply lives */
bool get_string_property(DBusConnection* connection, const char* path, const char* interface, const char* name, int type, char* out, size_t out_size) {
    DBusMessageIter value;
    Message reply = get_property(connection, path, interface, name, &value);
    if (reply == nullptr || dbus_message_iter_get_arg_type(&value) != type) {
        return false;
    }
    const char* text = nullptr;
    dbus_message_iter_get_basic(&value, &text);
    strncpy(out, text, out_size - 1);
    out[out_size - 1] = '\0';
    return true;
}

bool get_path_property(DBusConnection* connection, const char* path, const char* interface, const char* name, char* out, size_t out_size) {
    return get_string_property(connection, path, interface, name, DBUS_TYPE_OBJECT_PATH, out, out_size);
}

/** Reads an SSID (array of bytes) into a null-terminated string */
void read_ssid(DBusMessageIter* array, char* ssid) {
    ssid[0] = '\0';
    if (dbus_message_iter_get_arg_type(array) != DBUS_TYPE_ARRAY || dbus_message_iter_get_element_type(array) != DBUS_TYPE_BYTE) {
        return;
    }
    DBusMessageIter bytes;
    dbus_message_iter_recurse(array, &bytes);
    const uint8_t* data = nullptr;
    int length = 0;
    dbus_message_iter_get_fixed_array(&bytes, &data, &length);
    length = std::min(length, 32);
    memcpy(ssid, data, length);
    ssid[length] = '\0';
}

void append_ssid(DBusMessageIter* iter, const char* ssid) {
    DBusMessageIter bytes;
    const auto* data = reinterpret_cast<const uint8_t*>(ssid);
    const int length = static_cast<int>(strlen(ssid));
    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE_AS_STRING, &bytes);
    dbus_message_iter_append_fixed_array(&bytes, DBUS_TYPE_BYTE, &data, length);
    dbus_message_iter_close_container(iter, &bytes);
}

/** Appends a {sv} dict entry with a string value */
void append_string_entry(DBusMessageIter* dict, const char* key, const char* value) {
    DBusMessageIter entry, variant;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(dict, &entry);
}

void append_ssid_entry(DBusMessageIter* dict, const char* ssid) {
    DBusMessageIter entry, variant;
    const char* key = "ssid";
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "ay", &variant);
    append_ssid(&variant, ssid);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(dict, &entry);
}

/** Opens the a{sv} of a setting in an a{sa{sv}} */
void open_setting(DBusMessageIter* settings, const char* name, DBusMessageIter* entry, DBusMessageIter* values) {
    dbus_message_iter_open_container(settings, DBUS_TYPE_DICT_ENTRY, nullptr, entry);
    dbus_message_iter_append_basic(entry, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(entry, DBUS_TYPE_ARRAY, "{sv}", values);
}

void close_setting(DBusMessageIter* settings, DBusMessageIter* entry, DBusMessageIter* values) {
    dbus_message_iter_close_container(entry, values);
    dbus_message_iter_close_container(settings, entry);
}

/**
 * Calls function for every object path in an "ao" reply
 * @return false when the reply has no object paths
 */
template<typename Function>
bool for_each_path(DBusMessage* reply, Function function) {
    DBusMessageIter iter, array;
    if (!dbus_message_iter_init(reply, &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }
    dbus_message_iter_recurse(&iter, &array);
    while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_OBJECT_PATH) {
        const char* path = nullptr;
        dbus_message_iter_get_basic(&array, &path);
        if (!function(path)) {
            break;
        }
        dbus_message_iter_next(&array);
    }
    return true;
}

// endregion

// region NetworkManager queries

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

/** Finds the first WiFi device of NetworkManager */
bool find_wifi_device(DBusConnection* connection, char* device_path, char* interface_name) {
    Message reply = call_no_args(connection, NM_PATH, NM_INTERFACE, "GetDevices");
    if (reply == nullptr) {
        return false;
    }
    bool found = false;
    for_each_path(reply.get(), [&](const char* path) {
        uint32_t type = 0;
        if (get_basic_property(connection, path, DEVICE_INTERFACE, "DeviceType", DBUS_TYPE_UINT32, &type) && type == NM_DEVICE_TYPE_WIFI) {
            strncpy(device_path, path, PATH_LENGTH - 1);
            if (interface_name != nullptr && !get_string_property(connection, path, DEVICE_INTERFACE, "Interface", DBUS_TYPE_STRING, interface_name, IF_NAMESIZE)) {
                interface_name[0] = '\0';
            }
            found = true;
        }
        return !found;
    });
    return found;
}

bool read_access_point(DBusConnection* connection, const char* path, AccessPointInfo* info) {
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, path, PROPERTIES_INTERFACE, "GetAll");
    const char* interface = ACCESS_POINT_INTERFACE;
    dbus_message_append_args(message, DBUS_TYPE_STRING, &interface, DBUS_TYPE_INVALID);
    Message reply = call(connection, message);
    DBusMessageIter iter, dict;
    if (reply == nullptr || !dbus_message_iter_init(reply.get(), &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }
    dbus_message_iter_recurse(&iter, &dict);
    while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry, value;
        const char* key = nullptr;
        dbus_message_iter_recurse(&dict, &entry);
        dbus_message_iter_get_basic(&entry, &key);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &value);
        const int type = dbus_message_iter_get_arg_type(&value);
        if (strcmp(key, "Ssid") == 0) {
            read_ssid(&value, info->ssid);
        } else if (strcmp(key, "Strength") == 0 && type == DBUS_TYPE_BYTE) {
            dbus_message_iter_get_basic(&value, &info->strength);
        } else if (strcmp(key, "Frequency") == 0 && type == DBUS_TYPE_UINT32) {
            dbus_message_iter_get_basic(&value, &info->frequency);
        } else if (strcmp(key, "Flags") == 0 && type == DBUS_TYPE_UINT32) {
            dbus_message_iter_get_basic(&value, &info->flags);
        } else if (strcmp(key, "WpaFlags") == 0 && type == DBUS_TYPE_UINT32) {
            dbus_message_iter_get_basic(&value, &info->wpa_flags);
        } else if (strcmp(key, "RsnFlags") == 0 && type == DBUS_TYPE_UINT32) {
            dbus_message_iter_get_basic(&value, &info->rsn_flags);
        }
        dbus_message_iter_next(&dict);
    }
    return true;
}

/** Reads the state that the worker compares between polls */
bool read_snapshot(NmWifiCtx* ctx, Snapshot* snapshot, const char* active_connection_path) {
    DBusConnection* connection = ctx->connection;
    if (!get_bool_property(connection, NM_PATH, NM_INTERFACE, "WirelessEnabled", &snapshot->wireless_enabled)) {
        return false;
    }

    // StateReason is a (uu) struct of the state and the reason of the last change
    DBusMessageIter value;
    Message reply = get_property(connection, ctx->device_path, DEVICE_INTERFACE, "StateReason", &value);
    if (reply == nullptr || dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_STRUCT) {
        return false;
    }
    DBusMessageIter fields;
    dbus_message_iter_recurse(&value, &fields);
    dbus_message_iter_get_basic(&fields, &snapshot->device_state);
    dbus_message_iter_next(&fields);
    dbus_message_iter_get_basic(&fields, &snapshot->state_reason);

    dbus_int64_t last_scan = -1;
    get_basic_property(connection, ctx->device_path, WIRELESS_INTERFACE, "LastScan", DBUS_TYPE_INT64, &last_scan);
    snapshot->last_scan = last_scan;

    // An active connection that NetworkManager removed has ended
    // A failed read leaves the state unknown, which the deadline of the attempt ends
    snapshot->active_state = 0;
    if (active_connection_path[0] != '\0') {
        snapshot->active_state = read_active_state(connection, active_connection_path);
    }

    char access_point_path[PATH_LENGTH] = {};
    snapshot->ssid[0] = '\0';
    snapshot->strength = 0;
    if (get_path_property(connection, ctx->device_path, WIRELESS_INTERFACE, "ActiveAccessPoint", access_point_path, sizeof(access_point_path)) &&
        strcmp(access_point_path, "/") != 0) {
        AccessPointInfo info;
        if (read_access_point(connection, access_point_path, &info)) {
            strcpy(snapshot->ssid, info.ssid);
            snapshot->strength = info.strength;
        }
    }
    return true;
}

WifiStationState to_station_state(uint32_t device_state) {
    if (device_state == NM_DEVICE_STATE_ACTIVATED) {
        return WIFI_STATION_STATE_CONNECTED;
    }
    if (device_state >= NM_DEVICE_STATE_PREPARE && device_state < NM_DEVICE_STATE_ACTIVATED) {
        return WIFI_STATION_STATE_CONNECTION_PENDING;
    }
    return WIFI_STATION_STATE_DISCONNECTED;
}

WifiStationConnectionError to_connection_error(uint32_t reason) {
    switch (reason) {
        case NM_DEVICE_STATE_REASON_NO_SECRETS:
        case NM_DEVICE_STATE_REASON_SUPPLICANT_DISCONNECT:
            return WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS;
        case NM_DEVICE_STATE_REASON_SSID_NOT_FOUND:
            return WIFI_STATION_CONNECTION_ERROR_TARGET_NOT_FOUND;
        default:
            return WIFI_STATION_CONNECTION_ERROR_TIMEOUT;
    }
}

WifiAuthenticationType to_authentication_type(const AccessPointInfo& info) {
    const uint32_t security = info.wpa_flags | info.rsn_flags;
    if (security & NM_802_11_AP_SEC_KEY_MGMT_802_1X) {
        return WIFI_AUTHENTICATION_TYPE_WPA2_ENTERPRISE;
    }
    if (security & NM_802_11_AP_SEC_KEY_MGMT_SAE) {
        return (security & NM_802_11_AP_SEC_KEY_MGMT_PSK) ? WIFI_AUTHENTICATION_TYPE_WPA2_WPA3_PSK : WIFI_AUTHENTICATION_TYPE_WPA3_PSK;
    }
    if (security & NM_802_11_AP_SEC_KEY_MGMT_OWE) {
        return WIFI_AUTHENTICATION_TYPE_OWE;
    }
    const bool wpa = (info.wpa_flags & NM_802_11_AP_SEC_KEY_MGMT_PSK) != 0;
    const bool rsn = (info.rsn_flags & NM_802_11_AP_SEC_KEY_MGMT_PSK) != 0;
    if (wpa && rsn) {
        return WIFI_AUTHENTICATION_TYPE_WPA_WPA2_PSK;
    }
    if (rsn) {
        return WIFI_AUTHENTICATION_TYPE_WPA2_PSK;
    }
    if (wpa) {
        return WIFI_AUTHENTICATION_TYPE_WPA_PSK;
    }
    return (info.flags & NM_802_11_AP_FLAGS_PRIVACY) ? WIFI_AUTHENTICATION_TYPE_WEP : WIFI_AUTHENTICATION_TYPE_OPEN;
}

int32_t to_channel(uint32_t frequency) {
    if (frequency == 2484) {
        return 14;
    }
    if (frequency >= 2412 && frequency < 2484) {
        return static_cast<int32_t>((frequency - 2407) / 5);
    }
    if (frequency >= 5000 && frequency < 5900) {
        return static_cast<int32_t>((frequency - 5000) / 5);
    }
    return 0;
}

/** NetworkManager reports the signal quality in percent */
int8_t to_rssi(uint8_t strength) {
    return static_cast<int8_t>(strength / 2 - 100);
}

/**
 * Finds the access point with the strongest signal for an SSID
 * @return false when the SSID isn't in the scan results
 */
bool find_access_point(NmWifiCtx* ctx, const char* ssid, char* path, AccessPointInfo* info) {
    Message reply = call_no_args(ctx->connection, ctx->device_path, WIRELESS_INTERFACE, "GetAllAccessPoints");
    if (reply == nullptr) {
        return false;
    }
    bool found = false;
    for_each_path(reply.get(), [&](const char* access_point_path) {
        AccessPointInfo candidate;
        if (read_access_point(ctx->connection, access_point_path, &candidate) && strcmp(candidate.ssid, ssid) == 0 &&
            (!found || candidate.strength > info->strength)) {
            *info = candidate;
            strncpy(path, access_point_path, PATH_LENGTH - 1);
            found = true;
        }
        return true;
    });
    return found;
}

/** @return true when the settings of a saved connection are for the WiFi network with this SSID */
bool connection_has_ssid(DBusMessage* settings_reply, const char* ssid) {
    DBusMessageIter iter, settings;
    if (!dbus_message_iter_init(settings_reply, &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
        return false;
    }
    dbus_message_iter_recurse(&iter, &settings);
    while (dbus_message_iter_get_arg_type(&settings) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter setting, values;
        const char* setting_name = nullptr;
        dbus_message_iter_recurse(&settings, &setting);
        dbus_message_iter_get_basic(&setting, &setting_name);
        dbus_message_iter_next(&setting);
        if (strcmp(setting_name, "802-11-wireless") == 0) {
            dbus_message_iter_recurse(&setting, &values);
            while (dbus_message_iter_get_arg_type(&values) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter entry, value;
                const char* key = nullptr;
                dbus_message_iter_recurse(&values, &entry);
                dbus_message_iter_get_basic(&entry, &key);
                dbus_message_iter_next(&entry);
                if (strcmp(key, "ssid") == 0) {
                    dbus_message_iter_recurse(&entry, &value);
                    char connection_ssid[33];
                    read_ssid(&value, connection_ssid);
                    return strcmp(connection_ssid, ssid) == 0;
                }
                dbus_message_iter_next(&values);
            }
            return false;
        }
        dbus_message_iter_next(&settings);
    }
    return false;
}

/** Calls function for the path of every saved connection of an SSID */
template<typename Function>
void for_each_saved_connection(NmWifiCtx* ctx, const char* ssid, Function function) {
    Message reply = call_no_args(ctx->connection, SETTINGS_PATH, SETTINGS_INTERFACE, "ListConnections");
    if (reply == nullptr) {
        return;
    }
    for_each_path(reply.get(), [&](const char* connection_path) {
        Message settings = call_no_args(ctx->connection, connection_path, CONNECTION_INTERFACE, "GetSettings");
        if (settings != nullptr && connection_has_ssid(settings.get(), ssid)) {
            function(connection_path);
        }
        return true;
    });
}

/** Lists the saved connections of an SSID, as far as they fit */
void find_saved_connections(NmWifiCtx* ctx, const char* ssid, SavedConnections* saved) {
    saved->count = 0;
    for_each_saved_connection(ctx, ssid, [&](const char* connection_path) {
        if (saved->count < MAX_SAVED_CONNECTIONS) {
            snprintf(saved->paths[saved->count++], PATH_LENGTH, "%s", connection_path);
        }
    });
}

void delete_connection(NmWifiCtx* ctx, const char* connection_path) {
    call_no_args(ctx->connection, connection_path, CONNECTION_INTERFACE, "Delete");
}

void deactivate_connection(NmWifiCtx* ctx, const char* active_path) {
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, NM_PATH, NM_INTERFACE, "DeactivateConnection");
    dbus_message_append_args(message, DBUS_TYPE_OBJECT_PATH, &active_path, DBUS_TYPE_INVALID);
    call(ctx->connection, message);
}

/** @param[out] active_path the active connection of the activation */
bool activate_saved_connection(NmWifiCtx* ctx, const char* connection_path, char* active_path) {
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, NM_PATH, NM_INTERFACE, "ActivateConnection");
    const char* device_path = ctx->device_path;
    const char* specific_object = "/";
    dbus_message_append_args(message,
        DBUS_TYPE_OBJECT_PATH, &connection_path,
        DBUS_TYPE_OBJECT_PATH, &device_path,
        DBUS_TYPE_OBJECT_PATH, &specific_object,
        DBUS_TYPE_INVALID);
    Message reply = call(ctx->connection, message);
    const char* path = nullptr;
    if (reply == nullptr || !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID)) {
        return false;
    }
    snprintf(active_path, PATH_LENGTH, "%s", path);
    return true;
}

/**
 * Saves a new connection and activates it
 * @param[out] connection_path the new connection
 * @param[out] active_path the active connection of the activation
 */
bool add_and_activate_connection(NmWifiCtx* ctx, const char* ssid, const char* password, const char* access_point_path, const AccessPointInfo& access_point, char* connection_path, char* active_path) {
    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, NM_PATH, NM_INTERFACE, "AddAndActivateConnection");
    DBusMessageIter iter, settings, entry, values;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sa{sv}}", &settings);

    open_setting(&settings, "connection", &entry, &values);
    append_string_entry(&values, "id", ssid);
    append_string_entry(&values, "type", "802-11-wireless");
    close_setting(&settings, &entry, &values);

    open_setting(&settings, "802-11-wireless", &entry, &values);
    append_ssid_entry(&values, ssid);
    append_string_entry(&values, "mode", "infrastructure");
    close_setting(&settings, &entry, &values);

    if (password[0] != '\0') {
        const uint32_t security = access_point.wpa_flags | access_point.rsn_flags;
        const bool sae_only = (security & NM_802_11_AP_SEC_KEY_MGMT_SAE) && !(security & NM_802_11_AP_SEC_KEY_MGMT_PSK);
        open_setting(&settings, "802-11-wireless-security", &entry, &values);
        append_string_entry(&values, "key-mgmt", sae_only ? "sae" : "wpa-psk");
        append_string_entry(&values, "psk", password);
        close_setting(&settings, &entry, &values);
    }

    dbus_message_iter_close_container(&iter, &settings);
    const char* device_path = ctx->device_path;
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &device_path);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &access_point_path);
    Message reply = call(ctx->connection, message);
    connection_path[0] = '\0';
    const char* path = nullptr;
    const char* active = nullptr;
    if (reply == nullptr ||
        !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_OBJECT_PATH, &active, DBUS_TYPE_INVALID)) {
        return false;
    }
    snprintf(connection_path, PATH_LENGTH, "%s", path);
    snprintf(active_path, PATH_LENGTH, "%s", active);
    return true;
}

// endregion

// region Events

void fire_event(NmWifiCtx* ctx, WifiEvent event) {
    mutex_lock(&ctx->subscriptions_mutex);
    for (WifiEventSubscription* sub = ctx->subscriptions; sub != nullptr; sub = sub->internal.next) {
        mutex_lock(&sub->internal.ring_mutex);
        if (sub->internal.count < WIFI_EVENT_QUEUE_CAPACITY) {
            uint8_t tail = (sub->internal.head + sub->internal.count) % WIFI_EVENT_QUEUE_CAPACITY;
            sub->internal.queue[tail] = event;
            sub->internal.count++;
        }
        mutex_unlock(&sub->internal.ring_mutex);
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
    mutex_unlock(&ctx->subscriptions_mutex);
}

void fire_simple_event(NmWifiCtx* ctx, WifiEventType type) {
    WifiEvent event = {};
    event.type = type;
    fire_event(ctx, event);
}

struct PendingEvents {
    WifiEvent events[6];
    size_t count = 0;

    void add(WifiEvent event) {
        if (count < std::size(events)) {
            events[count++] = event;
        }
    }
};

/** Applies a new snapshot to the state. Call with the mutex held. */
void apply_snapshot(NmWifiCtx* ctx, const Snapshot& snapshot, PendingEvents* pending) {
    ctx->snapshot = snapshot;

    const WifiRadioState radio_state = snapshot.wireless_enabled ? WIFI_RADIO_STATE_ON : WIFI_RADIO_STATE_OFF;
    if (radio_state != ctx->radio_state) {
        ctx->radio_state = radio_state;
        WifiEvent event = {};
        event.type = WIFI_EVENT_TYPE_RADIO_STATE_CHANGED;
        event.radio_state = radio_state;
        pending->add(event);
    }

    const WifiStationState station_state = to_station_state(snapshot.device_state);
    if (station_state != ctx->station_state) {
        ctx->station_state = station_state;
        WifiEvent event = {};
        event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
        event.station_state = station_state;
        pending->add(event);
    }

    // A snapshot of before the activation of the attempt says nothing about its result
    if (ctx->connect_pending && ctx->connect_submitted && snapshot.connect_generation == ctx->connect_generation) {
        WifiEvent result = {};
        result.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
        if (snapshot.active_state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
            result.connection_error = WIFI_STATION_CONNECTION_ERROR_NONE;
            ctx->connect_pending = false;
            pending->add(result);
        } else if (snapshot.active_state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED) {
            result.connection_error = to_connection_error(snapshot.state_reason);
            ctx->connect_pending = false;
            pending->add(result);
        }
    } else if (!ctx->connect_pending && station_state == WIFI_STATION_STATE_CONNECTED) {
        // Connections that NetworkManager made itself
        strcpy(ctx->target_ssid, snapshot.ssid);
    }

    if (ctx->scanning && snapshot.last_scan > ctx->scan_start_last_scan) {
        ctx->scanning = false;
        WifiEvent event = {};
        event.type = WIFI_EVENT_TYPE_SCAN_FINISHED;
        pending->add(event);
    }
}

/** Ends the operations that took too long, also when NetworkManager can't be read. Call with the mutex held. */
void apply_deadlines(NmWifiCtx* ctx, PendingEvents* pending) {
    if (ctx->connect_pending && get_ticks() - ctx->connect_start_ticks > millis_to_ticks(CONNECT_TIMEOUT_MS)) {
        ctx->connect_pending = false;
        WifiEvent result = {};
        result.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
        result.connection_error = WIFI_STATION_CONNECTION_ERROR_TIMEOUT;
        pending->add(result);
    }
    if (ctx->scanning && get_ticks() - ctx->scan_start_ticks > millis_to_ticks(SCAN_TIMEOUT_MS)) {
        ctx->scanning = false;
        WifiEvent event = {};
        event.type = WIFI_EVENT_TYPE_SCAN_FINISHED;
        pending->add(event);
    }
}

/** Reads the state of NetworkManager and fires the events of its changes */
void refresh(NmWifiCtx* ctx) {
    Snapshot snapshot;
    char active_connection_path[PATH_LENGTH];
    mutex_lock(&ctx->mutex);
    snapshot.connect_generation = ctx->connect_generation;
    snprintf(active_connection_path, sizeof(active_connection_path), "%s", ctx->active_connection_path);
    mutex_unlock(&ctx->mutex);
    const bool read = read_snapshot(ctx, &snapshot, active_connection_path);

    PendingEvents pending;
    char new_connection_path[PATH_LENGTH] = {};
    SavedConnections replaced;
    bool connected = false;
    mutex_lock(&ctx->mutex);
    if (read) {
        apply_snapshot(ctx, snapshot, &pending);
    }
    apply_deadlines(ctx, &pending);
    // The result of an attempt with new credentials decides which saved connections stay
    for (size_t i = 0; i < pending.count && ctx->new_connection_path[0] != '\0'; i++) {
        if (pending.events[i].type == WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT) {
            snprintf(new_connection_path, sizeof(new_connection_path), "%s", ctx->new_connection_path);
            replaced = ctx->replaced_connections;
            connected = pending.events[i].connection_error == WIFI_STATION_CONNECTION_ERROR_NONE;
            ctx->new_connection_path[0] = '\0';
            ctx->replaced_connections.count = 0;
        }
    }
    mutex_unlock(&ctx->mutex);

    if (new_connection_path[0] != '\0') {
        if (connected) {
            for (size_t i = 0; i < replaced.count; i++) {
                delete_connection(ctx, replaced.paths[i]);
            }
        } else {
            delete_connection(ctx, new_connection_path);
        }
    }
    for (size_t i = 0; i < pending.count; i++) {
        fire_event(ctx, pending.events[i]);
    }
}

int32_t worker_main(void* context) {
    auto* ctx = static_cast<NmWifiCtx*>(context);
    while (ctx->running.load()) {
        {
            const PosixDbusLock dbus_lock;
            refresh(ctx);
        }
        delay_millis(POLL_INTERVAL_MS);
    }
    return 0;
}

// endregion

// region WifiApi

error_t api_set_radio(Device* device, bool enabled) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;

    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, NM_PATH, PROPERTIES_INTERFACE, "Set");
    const char* interface = NM_INTERFACE;
    const char* name = "WirelessEnabled";
    const dbus_bool_t value = enabled ? TRUE : FALSE;
    DBusMessageIter iter, variant;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &interface);
    dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, DBUS_TYPE_BOOLEAN_AS_STRING, &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &value);
    dbus_message_iter_close_container(&iter, &variant);
    if (call(ctx->connection, message) == nullptr) {
        return ERROR_NOT_ALLOWED;
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_set_radio_on(Device* device) {
    return api_set_radio(device, true);
}

error_t api_set_radio_off(Device* device) {
    return api_set_radio(device, false);
}

error_t api_get_radio_state(Device* device, WifiRadioState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->radio_state;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_get_station_state(Device* device, WifiStationState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->station_state;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_get_access_point_state(Device* device, WifiAccessPointState* state) {
    if (GET_CTX(device) == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    *state = WIFI_ACCESS_POINT_STATE_STOPPED;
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

error_t api_scan(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;

    mutex_lock(&ctx->mutex);
    if (ctx->radio_state != WIFI_RADIO_STATE_ON || ctx->scanning) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    ctx->scanning = true;
    ctx->scan_start_last_scan = ctx->snapshot.last_scan;
    ctx->scan_start_ticks = get_ticks();
    mutex_unlock(&ctx->mutex);

    fire_simple_event(ctx, WIFI_EVENT_TYPE_SCAN_STARTED);

    DBusMessage* message = dbus_message_new_method_call(NM_SERVICE, ctx->device_path, WIRELESS_INTERFACE, "RequestScan");
    DBusMessageIter iter, options;
    dbus_message_iter_init_append(message, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &options);
    dbus_message_iter_close_container(&iter, &options);
    if (call(ctx->connection, message) == nullptr) {
        // NetworkManager refuses scans shortly after the previous one: its results are recent
        mutex_lock(&ctx->mutex);
        ctx->scanning = false;
        mutex_unlock(&ctx->mutex);
        fire_simple_event(ctx, WIFI_EVENT_TYPE_SCAN_FINISHED);
    }
    return ERROR_NONE;
}

error_t api_get_scan_results(Device* device, WifiApRecord* results, size_t* num_results) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || results == nullptr || num_results == nullptr) return ERROR_INVALID_ARGUMENT;
    const PosixDbusLock dbus_lock;

    Message reply = call_no_args(ctx->connection, ctx->device_path, WIRELESS_INTERFACE, "GetAllAccessPoints");
    if (reply == nullptr) {
        return ERROR_RESOURCE;
    }

    // One record per SSID, for the access point with the strongest signal
    size_t count = 0;
    for_each_path(reply.get(), [&](const char* path) {
        AccessPointInfo info;
        if (!read_access_point(ctx->connection, path, &info) || info.ssid[0] == '\0') {
            return true;
        }
        const int8_t rssi = to_rssi(info.strength);
        WifiApRecord* record = std::find_if(results, results + count, [&](const WifiApRecord& existing) {
            return strcmp(existing.ssid, info.ssid) == 0;
        });
        if (record == results + count) {
            if (count == *num_results) {
                return true;
            }
            count++;
        } else if (record->rssi >= rssi) {
            return true;
        }
        memset(record->ssid, 0, sizeof(record->ssid));
        strcpy(record->ssid, info.ssid);
        record->rssi = rssi;
        record->channel = to_channel(info.frequency);
        record->authentication_type = to_authentication_type(info);
        return count < MAX_ACCESS_POINTS;
    });

    std::sort(results, results + count, [](const WifiApRecord& a, const WifiApRecord& b) { return a.rssi > b.rssi; });
    *num_results = count;
    return ERROR_NONE;
}

error_t api_station_get_ipv4_address(Device* device, char* ipv4) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ipv4 == nullptr) return ERROR_INVALID_ARGUMENT;

    strcpy(ipv4, "0.0.0.0");
    ifaddrs* addresses = nullptr;
    if (getifaddrs(&addresses) != 0) {
        return ERROR_RESOURCE;
    }
    for (ifaddrs* address = addresses; address != nullptr; address = address->ifa_next) {
        if (address->ifa_addr != nullptr && address->ifa_addr->sa_family == AF_INET && strcmp(address->ifa_name, ctx->interface_name) == 0) {
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(address->ifa_addr)->sin_addr, ipv4, INET_ADDRSTRLEN);
            break;
        }
    }
    freeifaddrs(addresses);
    return ERROR_NONE;
}

error_t api_station_get_target_ssid(Device* device, char* ssid) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ssid == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    strcpy(ssid, ctx->target_ssid);
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_station_connect(Device* device, const char* ssid, const char* password, int32_t /*channel*/) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ssid == nullptr) return ERROR_INVALID_ARGUMENT;
    const PosixDbusLock dbus_lock;
    if (password == nullptr) {
        password = "";
    }

    mutex_lock(&ctx->mutex);
    if (ctx->radio_state != WIFI_RADIO_STATE_ON) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    strncpy(ctx->target_ssid, ssid, sizeof(ctx->target_ssid) - 1);
    ctx->target_ssid[sizeof(ctx->target_ssid) - 1] = '\0';
    ctx->connect_pending = true;
    ctx->connect_submitted = false;
    ctx->connect_start_ticks = get_ticks();
    const uint32_t attempt = ++ctx->connect_generation;
    ctx->active_connection_path[0] = '\0';
    ctx->new_connection_path[0] = '\0';
    ctx->replaced_connections.count = 0;
    mutex_unlock(&ctx->mutex);

    char access_point_path[PATH_LENGTH] = "/";
    AccessPointInfo access_point;
    find_access_point(ctx, ssid, access_point_path, &access_point);

    SavedConnections saved;
    find_saved_connections(ctx, ssid, &saved);
    char new_connection_path[PATH_LENGTH] = {};
    char active_path[PATH_LENGTH] = {};
    bool activated;
    if (saved.count > 0 && password[0] == '\0') {
        activated = activate_saved_connection(ctx, saved.paths[0], active_path);
    } else {
        activated = add_and_activate_connection(ctx, ssid, password, access_point_path, access_point, new_connection_path, active_path);
    }

    // The attempt can have ended meanwhile, e.g. by a disconnect
    bool cancelled = false;
    bool idle = false;
    bool failed = false;
    mutex_lock(&ctx->mutex);
    const bool current = ctx->connect_pending && ctx->connect_generation == attempt;
    if (activated && current) {
        snprintf(ctx->active_connection_path, sizeof(ctx->active_connection_path), "%s", active_path);
        snprintf(ctx->new_connection_path, sizeof(ctx->new_connection_path), "%s", new_connection_path);
        // New credentials replace the saved connections once they connect
        if (new_connection_path[0] != '\0') {
            ctx->replaced_connections = saved;
        }
        ctx->connect_submitted = true;
        ctx->connect_generation++;
    } else if (activated) {
        cancelled = true;
        // A newer attempt can share the active connection, so only an ended attempt is deactivated
        idle = !ctx->connect_pending;
    } else if (current) {
        ctx->connect_pending = false;
        failed = true;
    }
    mutex_unlock(&ctx->mutex);

    if (cancelled && new_connection_path[0] != '\0') {
        delete_connection(ctx, new_connection_path);
    } else if (cancelled && idle) {
        deactivate_connection(ctx, active_path);
    }
    if (failed) {
        WifiEvent result = {};
        result.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
        result.connection_error = WIFI_STATION_CONNECTION_ERROR_TARGET_NOT_FOUND;
        fire_event(ctx, result);
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_station_disconnect(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    const PosixDbusLock dbus_lock;
    // The profile that a cancelled attempt created is removed, as the attempt can't connect anymore
    char new_connection_path[PATH_LENGTH] = {};
    mutex_lock(&ctx->mutex);
    ctx->connect_pending = false;
    snprintf(new_connection_path, sizeof(new_connection_path), "%s", ctx->new_connection_path);
    ctx->new_connection_path[0] = '\0';
    ctx->replaced_connections.count = 0;
    mutex_unlock(&ctx->mutex);
    // Fails when the device isn't connected, which is the requested state
    call_no_args(ctx->connection, ctx->device_path, DEVICE_INTERFACE, "Disconnect");
    if (new_connection_path[0] != '\0') {
        delete_connection(ctx, new_connection_path);
    }
    refresh(ctx);
    return ERROR_NONE;
}

error_t api_station_get_rssi(Device* device, int32_t* rssi) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || rssi == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    const bool connected = ctx->station_state == WIFI_STATION_STATE_CONNECTED;
    *rssi = to_rssi(ctx->snapshot.strength);
    mutex_unlock(&ctx->mutex);
    return connected ? ERROR_NONE : ERROR_INVALID_STATE;
}

error_t api_event_subscribe(Device* device, WifiEventSubscription* sub, TaskEventGroup* event_group) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr || event_group == nullptr) return ERROR_INVALID_ARGUMENT;

    uint32_t bit;
    error_t claim_result = task_event_group_claim_bit(event_group, &bit);
    if (claim_result != ERROR_NONE) {
        return claim_result;
    }

    mutex_lock(&ctx->subscriptions_mutex);
    for (WifiEventSubscription* existing = ctx->subscriptions; existing != nullptr; existing = existing->internal.next) {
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
    mutex_unlock(&ctx->subscriptions_mutex);
    return ERROR_NONE;
}

error_t api_event_unsubscribe(Device* device, WifiEventSubscription* sub) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || sub == nullptr) return ERROR_INVALID_ARGUMENT;

    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&ctx->subscriptions_mutex);
    for (WifiEventSubscription** link = &ctx->subscriptions; *link != nullptr; link = &(*link)->internal.next) {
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

error_t api_access_point_start(Device*, const WifiAccessPointConfig*) {
    return ERROR_NOT_SUPPORTED;
}

error_t api_access_point_stop(Device*) {
    return ERROR_NONE;
}

error_t api_access_point_get_ipv4_address(Device*, char*) {
    return ERROR_INVALID_STATE;
}

const WifiApi networkmanager_wifi_api = {
    .set_radio_on = api_set_radio_on,
    .set_radio_off = api_set_radio_off,
    .get_radio_state = api_get_radio_state,
    .get_station_state = api_get_station_state,
    .get_access_point_state = api_get_access_point_state,
    .is_scanning = api_is_scanning,
    .scan = api_scan,
    .get_scan_results = api_get_scan_results,
    .station_get_ipv4_address = api_station_get_ipv4_address,
    .station_get_target_ssid = api_station_get_target_ssid,
    .station_connect = api_station_connect,
    .station_disconnect = api_station_disconnect,
    .station_get_rssi = api_station_get_rssi,
    .event_subscribe = api_event_subscribe,
    .event_unsubscribe = api_event_unsubscribe,
    .get_firmware_ops = nullptr,
    .access_point_start = api_access_point_start,
    .access_point_stop = api_access_point_stop,
    .access_point_get_ipv4_address = api_access_point_get_ipv4_address
};

// endregion

// region Driver lifecycle

// Hosts without NetworkManager or without WiFi have no device
error_t probe(Device* device) {
    const PosixDbusLock dbus_lock;
    dbus_threads_init_default();
    // A started device is checked with its own connection, as connecting for every poll is slow
    auto* ctx = GET_CTX(device);
    DBusConnection* connection = ctx != nullptr ? ctx->connection : open_system_bus();
    if (connection == nullptr) {
        return ERROR_NOT_FOUND;
    }
    char device_path[PATH_LENGTH] = {};
    const bool found = find_wifi_device(connection, device_path, nullptr);
    if (ctx == nullptr) {
        close_system_bus(connection);
    }
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

void destroy_ctx(NmWifiCtx* ctx) {
    if (ctx->connection != nullptr) {
        close_system_bus(ctx->connection);
    }
    mutex_destruct(&ctx->subscriptions_mutex);
    mutex_destruct(&ctx->mutex);
    tt::deleteObject(ctx);
}

error_t start_device(Device* device) {
    const PosixDbusLock dbus_lock;
    dbus_threads_init_default();

    auto* ctx = tt::newObject<NmWifiCtx>();
    if (ctx == nullptr) return ERROR_OUT_OF_MEMORY;
    ctx->device = device;
    mutex_construct(&ctx->mutex);
    mutex_construct(&ctx->subscriptions_mutex);

    ctx->connection = open_system_bus();
    if (ctx->connection == nullptr || !find_wifi_device(ctx->connection, ctx->device_path, ctx->interface_name)) {
        destroy_ctx(ctx);
        return ERROR_NOT_FOUND;
    }
    LOG_I(TAG, "Using %s (%s)", ctx->interface_name, ctx->device_path);

    // The state is known before the first API call, without events for it
    Snapshot snapshot;
    if (read_snapshot(ctx, &snapshot, "")) {
        PendingEvents ignored;
        apply_snapshot(ctx, snapshot, &ignored);
    }

    device_set_driver_data(device, ctx);

    ctx->running = true;
    ctx->thread = thread_alloc_full("nm-wifi", 16384, worker_main, ctx, -1);
    if (ctx->thread == nullptr || thread_start(ctx->thread) != ERROR_NONE) {
        if (ctx->thread != nullptr) {
            thread_free(ctx->thread);
        }
        device_set_driver_data(device, nullptr);
        destroy_ctx(ctx);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

// NetworkManager keeps its state: stopping the device doesn't turn the radio off
error_t stop_device(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_NONE;

    ctx->running = false;
    thread_join(ctx->thread, portMAX_DELAY, millis_to_ticks(10));
    thread_free(ctx->thread);

    // Taken after the join, as the worker takes it too
    const PosixDbusLock dbus_lock;

    // Release the subscribers that never unsubscribed
    mutex_lock(&ctx->subscriptions_mutex);
    for (WifiEventSubscription* sub = ctx->subscriptions; sub != nullptr;) {
        WifiEventSubscription* next = sub->internal.next;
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

constexpr auto* PRESENCE_TASK_NAME = "nm_presence";
constexpr int PRESENCE_RECONNECT_MS = 5000;
constexpr const char* PRESENCE_MATCH_RULES[] = {
    "type='signal',sender='org.freedesktop.NetworkManager',path='/org/freedesktop/NetworkManager',interface='org.freedesktop.NetworkManager',member='DeviceAdded'",
    "type='signal',sender='org.freedesktop.NetworkManager',path='/org/freedesktop/NetworkManager',interface='org.freedesktop.NetworkManager',member='DeviceRemoved'",
    "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.NetworkManager'",
};

/** A network device was added or removed, or NetworkManager started or stopped */
bool changes_presence(DBusMessage* message) {
    return dbus_message_is_signal(message, DBUS_INTERFACE_DBUS, "NameOwnerChanged") ||
        dbus_message_is_signal(message, NM_INTERFACE, "DeviceAdded") ||
        dbus_message_is_signal(message, NM_INTERFACE, "DeviceRemoved");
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

Driver networkmanager_wifi_driver = {
    .name = "networkmanager_wifi",
    .compatible = (const char*[]) { "freedesktop,networkmanager-wifi", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = probe,
    .api = (const void*)&networkmanager_wifi_api,
    .device_type = &WIFI_TYPE,
    .watch = watch,
    .internal = nullptr
};

} // extern "C"
