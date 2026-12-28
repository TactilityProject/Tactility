// SPDX-License-Identifier: Apache-2.0
#include <bluetooth/bluetooth_paired_device.h>
#include <bluetooth/bluetooth_service.h>
#include <bluetooth/bluetooth_settings.h>
#include <bluetooth/private/bluetooth_service.h>

#include <app/manifest.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/time.h>

#include <tactility/std/vector.hpp>

#include <cctype>
#include <cstdio>
#include <cstring>

constexpr size_t SCAN_RECORD_LIMIT = 32;
constexpr size_t CONNECTED_PEER_LIMIT = 8;
constexpr TickType_t SCAN_TIMEOUT = pdMS_TO_TICKS(15000);
constexpr TickType_t CONNECT_TIMEOUT = pdMS_TO_TICKS(30000);
constexpr TickType_t DISCONNECT_TIMEOUT = pdMS_TO_TICKS(5000);

static void print_usage() {
    printf(
        "usage: bt <command>\n"
        "  status\n"
        "  radio on|off\n"
        "  scan\n"
        "  paired\n"
        "  connect <address>\n"
        "  disconnect <address>\n"
        "  forget <address>\n"
    );
}

static int report_error(const char* action, error_t error) {
    printf("bt: %s failed: %s\n", action, error_to_string(error));
    return 1;
}

static const char* radio_state_to_string(BtRadioState state) {
    switch (state) {
        case BT_RADIO_STATE_OFF: return "off";
        case BT_RADIO_STATE_ON_PENDING: return "turning on";
        case BT_RADIO_STATE_ON: return "on";
        case BT_RADIO_STATE_OFF_PENDING: return "turning off";
    }
    return "unknown";
}

static const char* profile_to_string(int profile) {
    switch (profile) {
        case BT_PROFILE_CENTRAL: return "central";
        case BT_PROFILE_HID_DEVICE: return "hid";
        case BT_PROFILE_SPP: return "spp";
        case BT_PROFILE_MIDI: return "midi";
    }
    return "unknown";
}

/** Writes the address as aa:bb:cc:dd:ee:ff. out must hold 18 bytes. */
static void format_addr(const BtAddr addr, char* out) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
}

/** Parses aa:bb:cc:dd:ee:ff, or the same 12 hexadecimal digits without separators */
static bool parse_addr(const char* text, BtAddr out) {
    char hex[BLUETOOTH_ADDR_HEX_LENGTH + 1] = {};
    size_t length = 0;
    for (const char* c = text; *c != '\0'; c++) {
        if (*c == ':' && length % 2 == 0 && length > 0) {
            continue;
        }
        if (!isxdigit(static_cast<unsigned char>(*c)) || length == BLUETOOTH_ADDR_HEX_LENGTH) {
            return false;
        }
        hex[length++] = static_cast<char>(tolower(static_cast<unsigned char>(*c)));
    }
    return length == BLUETOOTH_ADDR_HEX_LENGTH && bluetooth_hex_to_addr(hex, out);
}

static bool parse_addr_argument(int argc, char* argv[], BtAddr out) {
    if (argc != 3 || !parse_addr(argv[2], out)) {
        printf("usage: bt %s <address>\n", argv[1]);
        return false;
    }
    return true;
}

static bool is_radio_on(Device* device) {
    BtRadioState state = BT_RADIO_STATE_OFF;
    bluetooth_get_radio_state(device, &state);
    if (state != BT_RADIO_STATE_ON) {
        printf("bt: radio is %s\n", radio_state_to_string(state));
        return false;
    }
    return true;
}

struct EventWait {
    TaskEventGroup event_group;
    EventSubscription* subscription;
};

/**
 * Subscribes to the device's events. Subscribe before the action that causes the awaited event, so it can't be missed.
 */
static error_t event_wait_begin(Device* device, EventWait* wait) {
    task_event_group_construct(&wait->event_group);
    const error_t error = event_subscribe_queue(bluetooth_event_channel(), device, &wait->event_group, BT_EVENT_QUEUE_CAPACITY, &wait->subscription);
    if (error != ERROR_NONE) {
        task_event_group_destruct(&wait->event_group);
    }
    return error;
}

static void event_wait_end(EventWait* wait) {
    event_unsubscribe(wait->subscription);
    task_event_group_destruct(&wait->event_group);
}

/**
 * Passes every event to on_event until it returns true. Calls on_wake each time the event group is signalled.
 * @retval ERROR_TIMEOUT on_event didn't return true in time
 */
template <typename OnEvent, typename OnWake>
static error_t event_wait_for(EventWait* wait, TickType_t timeout, OnEvent on_event, OnWake on_wake) {
    const TickType_t start = get_ticks();
    TickType_t elapsed = 0;
    while (elapsed < timeout) {
        task_event_group_wait_any(&wait->event_group, nullptr, timeout - elapsed);
        on_wake();
        BtEvent event {};
        while (event_poll(wait->subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            if (on_event(event)) {
                return ERROR_NONE;
            }
        }
        elapsed = get_ticks() - start;
    }
    return ERROR_TIMEOUT;
}

template <typename OnEvent>
static error_t event_wait_for(EventWait* wait, TickType_t timeout, OnEvent on_event) {
    return event_wait_for(wait, timeout, on_event, [] {});
}

static int command_status(Device* device) {
    BtRadioState radio_state = BT_RADIO_STATE_OFF;
    bluetooth_get_radio_state(device, &radio_state);
    printf("radio: %s\n", radio_state_to_string(radio_state));

    char name[BT_NAME_MAX + 1] = {};
    if (bluetooth_get_device_name(device, name, sizeof(name)) == ERROR_NONE && name[0] != '\0') {
        printf("name: %s\n", name);
    }
    if (radio_state != BT_RADIO_STATE_ON) {
        return 0;
    }

    printf("scanning: %s\n", bluetooth_is_scanning(device) ? "yes" : "no");
    BtAddr peers[CONNECTED_PEER_LIMIT];
    size_t count = CONNECTED_PEER_LIMIT;
    if (bluetooth_get_connected_peers(device, peers, &count) == ERROR_NONE) {
        printf("connected: %u\n", static_cast<unsigned>(count));
        for (size_t i = 0; i < count; i++) {
            char addr[18];
            format_addr(peers[i], addr);
            printf("  %s\n", addr);
        }
    }
    return 0;
}

static int command_radio(Device* device, int argc, char* argv[]) {
    if (argc != 3 || (strcmp(argv[2], "on") != 0 && strcmp(argv[2], "off") != 0)) {
        printf("usage: bt radio on|off\n");
        return 1;
    }

    const bool on = strcmp(argv[2], "on") == 0;
    if (on != bluetooth_is_radio_on_or_pending(device)) {
        const error_t error = bluetooth_service_set_radio_enabled(on);
        if (error != ERROR_NONE) {
            return report_error(on ? "radio on" : "radio off", error);
        }
    }
    const error_t error = bluetooth_settings_set_enable(on);
    if (error != ERROR_NONE) {
        return report_error("save radio state", error);
    }
    printf("radio: %s\n", on ? "on" : "off");
    return 0;
}

static void add_scan_record(tt::std::vector<BluetoothPeer>& peers, const BluetoothPeer& peer) {
    for (auto& existing : peers) {
        if (memcmp(existing.addr, peer.addr, BT_ADDR_LEN) == 0) {
            if (existing.name[0] == '\0') {
                memcpy(existing.name, peer.name, sizeof(existing.name));
            }
            existing.rssi = peer.rssi;
            return;
        }
    }
    if (peers.size() < SCAN_RECORD_LIMIT) {
        peers.push_back(peer);
    }
}

static int command_scan(Device* device) {
    if (!is_radio_on(device)) {
        return 1;
    }

    EventWait wait {};
    error_t error = event_wait_begin(device, &wait);
    if (error != ERROR_NONE) {
        return report_error("scan", error);
    }
    EventSubscription* peer_subscription = nullptr;
    error = event_subscribe_queue(bluetooth_peer_found_event_channel(), device, &wait.event_group, BT_EVENT_QUEUE_CAPACITY, &peer_subscription);
    if (error != ERROR_NONE) {
        event_wait_end(&wait);
        return report_error("scan", error);
    }

    // A scan that is already running also ends with SCAN_FINISHED
    if (!bluetooth_is_scanning(device)) {
        error = bluetooth_scan_start(device);
    }
    tt::std::vector<BluetoothPeer> peers;
    const auto read_peers = [&peers, peer_subscription] {
        BtPeerRecord record;
        while (event_poll(peer_subscription, nullptr, &record, sizeof(record), nullptr) == ERROR_NONE) {
            BluetoothPeer peer = {};
            memcpy(peer.addr, record.addr, BT_ADDR_LEN);
            memcpy(peer.name, record.name, sizeof(peer.name));
            peer.rssi = record.rssi;
            peer.paired = record.paired;
            add_scan_record(peers, peer);
        }
    };
    if (error == ERROR_NONE) {
        printf("Scanning...\n");
        error = event_wait_for(&wait, SCAN_TIMEOUT, [](const BtEvent& event) { return event.type == BT_EVENT_SCAN_FINISHED; }, read_peers);
        // The peers that arrived just before the end of the scan
        read_peers();
    }
    event_unsubscribe(peer_subscription);
    event_wait_end(&wait);
    if (error != ERROR_NONE) {
        return report_error("scan", error);
    }

    // The peers that a running scan found before this command subscribed
    bluetooth_service_for_each_scan_result(&peers, [](const BluetoothPeer* peer, void* context) {
        add_scan_record(*static_cast<tt::std::vector<BluetoothPeer>*>(context), *peer);
        return true;
    });

    if (peers.empty()) {
        printf("No devices found\n");
        return 0;
    }
    for (const auto& peer : peers) {
        char addr[18];
        format_addr(peer.addr, addr);
        printf("%s %4d dBm  %-32s %s\n", addr, peer.rssi, peer.name, peer.paired ? "*" : "");
    }
    printf("(* = paired)\n");
    return 0;
}

static int command_paired() {
    size_t count = 0;
    bluetooth_service_for_each_paired_peer(&count, [](const BluetoothPeer* peer, void* context) {
        char addr[18];
        format_addr(peer->addr, addr);
        printf("%s  %-32s %-7s %s\n", addr, peer->name, profile_to_string(peer->profile), peer->connected ? "connected" : "");
        (*static_cast<size_t*>(context))++;
        return true;
    });
    if (count == 0) {
        printf("No paired devices\n");
    }
    return 0;
}

static bool is_central_state(const BtEvent& event, const BtAddr addr) {
    return event.type == BT_EVENT_PROFILE_STATE_CHANGED &&
        event.profile_state.profile == BT_PROFILE_CENTRAL &&
        memcmp(event.profile_state.addr, addr, BT_ADDR_LEN) == 0;
}

static bool is_connected(const BtAddr addr) {
    struct Query {
        const uint8_t* addr;
        bool connected;
    } query = { addr, false };
    auto on_peer = [](const BluetoothPeer* peer, void* context) -> bool {
        auto* q = static_cast<Query*>(context);
        if (memcmp(peer->addr, q->addr, BT_ADDR_LEN) == 0 && peer->connected) {
            q->connected = true;
            return false;
        }
        return true;
    };
    bluetooth_service_for_each_paired_peer(&query, on_peer);
    if (!query.connected) {
        bluetooth_service_for_each_scan_result(&query, on_peer);
    }
    return query.connected;
}

static int command_connect(Device* device, int argc, char* argv[]) {
    BtAddr addr;
    if (!parse_addr_argument(argc, argv, addr) || !is_radio_on(device)) {
        return 1;
    }

    EventWait wait {};
    error_t error = event_wait_begin(device, &wait);
    if (error != ERROR_NONE) {
        return report_error("connect", error);
    }

    printf("Connecting to %s...\n", argv[2]);
    error = bluetooth_service_connect(addr, BT_PROFILE_CENTRAL);
    if (error != ERROR_NONE) {
        event_wait_end(&wait);
        return report_error("connect", error);
    }
    bool connected = false;
    error = event_wait_for(&wait, CONNECT_TIMEOUT, [&addr, &connected](const BtEvent& event) {
        if (!is_central_state(event, addr)) {
            return false;
        }
        connected = event.profile_state.state == BT_PROFILE_STATE_CONNECTED;
        return connected || event.profile_state.state == BT_PROFILE_STATE_IDLE;
    });
    event_wait_end(&wait);

    if (error != ERROR_NONE) {
        return report_error("connect", error);
    }
    if (!connected) {
        printf("bt: connect failed\n");
        return 1;
    }
    printf("Connected to %s\n", argv[2]);
    return 0;
}

static int command_disconnect(Device* device, int argc, char* argv[]) {
    BtAddr addr;
    if (!parse_addr_argument(argc, argv, addr) || !is_radio_on(device)) {
        return 1;
    }

    EventWait wait {};
    error_t error = event_wait_begin(device, &wait);
    if (error != ERROR_NONE) {
        return report_error("disconnect", error);
    }

    // A peer that isn't connected publishes no event
    if (!is_connected(addr)) {
        event_wait_end(&wait);
        printf("%s is not connected\n", argv[2]);
        return 0;
    }
    error = bluetooth_service_disconnect(addr, BT_PROFILE_CENTRAL);
    if (error != ERROR_NONE) {
        event_wait_end(&wait);
        return report_error("disconnect", error);
    }
    error = event_wait_for(&wait, DISCONNECT_TIMEOUT, [&addr](const BtEvent& event) {
        return is_central_state(event, addr) && event.profile_state.state == BT_PROFILE_STATE_IDLE;
    });
    event_wait_end(&wait);

    if (error != ERROR_NONE) {
        return report_error("disconnect", error);
    }
    printf("Disconnected\n");
    return 0;
}

static int command_forget(int argc, char* argv[]) {
    BtAddr addr;
    if (!parse_addr_argument(argc, argv, addr)) {
        return 1;
    }
    if (!bluetooth_paired_device_exists(addr)) {
        printf("bt: %s is not paired\n", argv[2]);
        return 1;
    }
    const error_t error = bluetooth_service_unpair(addr);
    if (error != ERROR_NONE) {
        return report_error("forget", error);
    }
    printf("Removed %s\n", argv[2]);
    return 0;
}

static int run_device_command(const char* command, int argc, char* argv[]) {
    Device* device = nullptr;
    if (device_get_first_by_type(&BLUETOOTH_TYPE, &device) != ERROR_NONE) {
        printf("bt: No Bluetooth device found\n");
        return 1;
    }

    int result;
    if (strcmp(command, "status") == 0) {
        result = command_status(device);
    } else if (strcmp(command, "radio") == 0) {
        result = command_radio(device, argc, argv);
    } else if (strcmp(command, "scan") == 0) {
        result = command_scan(device);
    } else if (strcmp(command, "paired") == 0) {
        result = command_paired();
    } else if (strcmp(command, "connect") == 0) {
        result = command_connect(device, argc, argv);
    } else if (strcmp(command, "disconnect") == 0) {
        result = command_disconnect(device, argc, argv);
    } else {
        result = command_forget(argc, argv);
    }

    device_put(device);
    return result;
}

static int32_t bt_command_main(int argc, char* argv[]) {
    if (argc < 2 || strcmp(argv[1], "help") == 0) {
        print_usage();
        return 0;
    }

    const char* command = argv[1];
    if (
        strcmp(command, "status") == 0 ||
        strcmp(command, "radio") == 0 ||
        strcmp(command, "scan") == 0 ||
        strcmp(command, "paired") == 0 ||
        strcmp(command, "connect") == 0 ||
        strcmp(command, "disconnect") == 0 ||
        strcmp(command, "forget") == 0
    ) {
        return run_device_command(command, argc, argv);
    }

    printf("bt: unknown command: %s\n", command);
    print_usage();
    return 1;
}

extern "C" {

const AppManifest bt_command_manifest = {
    .id = "bt",
    .name = "bt",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(bt_command_main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 5120, .desired_memory_capability = 0 },
};

}
