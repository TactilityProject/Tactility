// SPDX-License-Identifier: Apache-2.0
#include <bluetooth/bluetooth_paired_device.h>
#include <bluetooth/bluetooth_service.h>
#include <bluetooth/bluetooth_settings.h>
#include <bluetooth/private/bluetooth_service.h>

#include <service/manifest.h>

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/drivers/bluetooth_hid_device.h>
#include <tactility/drivers/bluetooth_midi.h>
#include <tactility/drivers/bluetooth_serial.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <tactility/safe_mode.h>
#include <tactility/time.h>

#include <tactility/std/vector.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>

constexpr auto* TAG = "bluetooth_service";

// The stack is in external RAM, so file access of this thread runs on the file operations task
constexpr size_t THREAD_STACK_SIZE = 6144;
constexpr TickType_t THREAD_POLL_INTERVAL = pdMS_TO_TICKS(250);
// Scans repeat while the radio is on, so new devices show up without opening the app
constexpr TickType_t AUTO_SCAN_INTERVAL = pdMS_TO_TICKS(10000);
// Connection events can be lost when the event queue is full, so connected_peers is compared with the driver
constexpr TickType_t RESYNC_INTERVAL = pdMS_TO_TICKS(5000);
// More than the connections that a driver supports
constexpr size_t RESYNC_PEER_CAPACITY = 16;
constexpr size_t MAX_SCAN_RESULTS = 64;

struct PeerAddress {
    BtAddr addr;
};

struct BluetoothService {
    Device* device = nullptr;
    // Runs while the radio is on. A thread that ended is freed when the next one starts or the service stops.
    Thread* thread = nullptr;
    // Guards thread and thread_active
    Mutex thread_mutex {};
    // Guards attaching and detaching the device, which happen on the service thread and on device events
    Mutex attach_mutex {};
    bool thread_active = false;
    EventSubscription* device_subscription = nullptr;
    // Makes the thread handle the radio state it found already on. Set before the thread starts.
    bool sync_radio_state = false;
    std::atomic<bool> running {false};
    // Set when the radio was turned on through the service. Other apps can use the radio without the service interfering.
    std::atomic<bool> managed {false};
    TaskEventGroup event_group {};
    EventSubscription* event_subscription = nullptr;
    EventSubscription* peer_subscription = nullptr;
    uint32_t stop_bit = 0;

    // Guards the fields below
    Mutex mutex {};
    tt::std::vector<BluetoothPeer> scan_results;
    // The peripherals that are connected with the central profile
    tt::std::vector<PeerAddress> connected_peers;
    // Peripherals that the user disconnected. They aren't connected automatically until the user connects them
    // or the radio restarts.
    tt::std::vector<PeerAddress> paused_peers;
    // Peripherals to connect to when a scan finds them, so they stay in scan_results
    tt::std::vector<PeerAddress> wanted_peers;

    // Only used by the service thread
    bool auto_scan_enabled = false;
    bool auto_scan_pending = false;
    TickType_t next_auto_scan_tick = 0;
    // The driver waits for saved peripherals to advertise, which a scan would cancel
    bool connect_any_pending = false;
    // The peripherals to wait for changed without an event of the driver
    std::atomic<bool> auto_connect_changed { false };
    TickType_t next_resync_tick = 0;
    // A difference is fixed when the next comparison finds it too, as events that were queued meanwhile can explain it
    tt::std::vector<BtProfileStateData> resync_pending;
};

static BluetoothService* service = nullptr;

static bool run_file_operation(file_ops_work_fn_t work, void* context);

/** Runs @a work on the file operations task and waits until it has finished */
template <typename Work>
static bool run_on_file_task(Work work) {
    return run_file_operation([](void* context) { (*static_cast<Work*>(context))(); }, &work);
}

static bool addr_equals(const BtAddr a, const BtAddr b) {
    return memcmp(a, b, BT_ADDR_LEN) == 0;
}

static void copy_name(char* destination, const char* source) {
    strncpy(destination, source, BT_NAME_MAX);
    destination[BT_NAME_MAX] = '\0';
}

static bool contains_peer(const tt::std::vector<PeerAddress>& peers, const BtAddr addr) {
    for (const auto& peer : peers) {
        if (addr_equals(peer.addr, addr)) {
            return true;
        }
    }
    return false;
}

// region Scan results

static void cache_peer(BluetoothService* data, const BtPeerRecord& record) {
    mutex_lock(&data->mutex);
    for (auto& existing : data->scan_results) {
        if (addr_equals(existing.addr, record.addr)) {
            if (record.name[0] != '\0') {
                copy_name(existing.name, record.name);
            }
            existing.rssi = record.rssi;
            existing.supported |= ble_peer_is_supported(record.service_uuids, record.service_uuid_count);
            if (record.appearance != 0) {
                existing.appearance = record.appearance;
            }
            mutex_unlock(&data->mutex);
            return;
        }
    }

    BluetoothPeer peer = {};
    memcpy(peer.addr, record.addr, BT_ADDR_LEN);
    copy_name(peer.name, record.name);
    peer.rssi = record.rssi;
    peer.paired = record.paired;
    peer.connected = record.connected;
    peer.supported = ble_peer_is_supported(record.service_uuids, record.service_uuid_count);
    peer.appearance = record.appearance;
    if (data->scan_results.size() < MAX_SCAN_RESULTS) {
        data->scan_results.push_back(peer);
    } else {
        // The nearest ones are the most useful, after the ones to connect to
        const auto rank = [data](const BluetoothPeer& ranked) {
            return std::pair(contains_peer(data->wanted_peers, ranked.addr), ranked.rssi);
        };
        auto& weakest = *std::ranges::min_element(data->scan_results, {}, rank);
        if (rank(peer) > rank(weakest)) {
            weakest = peer;
        }
    }
    mutex_unlock(&data->mutex);
}

/** Caches the peers that scans found since the last call */
static void read_found_peers(BluetoothService* data) {
    BtPeerRecord record;
    while (data->peer_subscription != nullptr && event_poll(data->peer_subscription, nullptr, &record, sizeof(record), nullptr) == ERROR_NONE) {
        cache_peer(data, record);
    }
}

static void clear_scan_results(BluetoothService* data) {
    mutex_lock(&data->mutex);
    data->scan_results.clear();
    mutex_unlock(&data->mutex);
}

static bool find_scanned_name(BluetoothService* data, const BtAddr addr, char* out_name) {
    bool found = false;
    mutex_lock(&data->mutex);
    for (const auto& peer : data->scan_results) {
        if (addr_equals(peer.addr, addr)) {
            copy_name(out_name, peer.name);
            found = true;
            break;
        }
    }
    mutex_unlock(&data->mutex);
    return found;
}

// endregion

// region Paused peers

static void remove_peer(tt::std::vector<PeerAddress>& peers, const BtAddr addr) {
    std::erase_if(peers, [addr](const PeerAddress& peer) { return addr_equals(peer.addr, addr); });
}

static void pause_peer(BluetoothService* data, const BtAddr addr) {
    PeerAddress peer;
    memcpy(peer.addr, addr, BT_ADDR_LEN);
    mutex_lock(&data->mutex);
    if (!contains_peer(data->paused_peers, addr)) {
        data->paused_peers.push_back(peer);
    }
    mutex_unlock(&data->mutex);
}

static void resume_peer(BluetoothService* data, const BtAddr addr) {
    mutex_lock(&data->mutex);
    remove_peer(data->paused_peers, addr);
    mutex_unlock(&data->mutex);
}

static void resume_all_peers(BluetoothService* data) {
    mutex_lock(&data->mutex);
    data->paused_peers.clear();
    mutex_unlock(&data->mutex);
}

// endregion

// region Auto-scan

static void schedule_auto_scan(BluetoothService* data, TickType_t delay) {
    data->auto_scan_pending = data->auto_scan_enabled;
    data->next_auto_scan_tick = get_ticks() + delay;
}

static void run_auto_scan(BluetoothService* data) {
    data->auto_scan_pending = false;
    if (data->connect_any_pending) {
        schedule_auto_scan(data, AUTO_SCAN_INTERVAL);
        return;
    }
    if (!bluetooth_is_scanning(data->device) && bluetooth_scan_start(data->device) != ERROR_NONE) {
        schedule_auto_scan(data, AUTO_SCAN_INTERVAL);
    }
}

// endregion

// region Auto-connect

struct AutoConnectQuery {
    /** The saved peripherals to connect to */
    tt::std::vector<PeerAddress> central;
    bool hid_device = false;
};

static bool query_auto_connect(const BluetoothPairedDevice* device, void* context) {
    auto* query = static_cast<AutoConnectQuery*>(context);
    if (device->auto_connect) {
        if (device->profile == BT_PROFILE_CENTRAL) {
            PeerAddress peer;
            memcpy(peer.addr, device->addr, BT_ADDR_LEN);
            query->central.push_back(peer);
        }
        query->hid_device |= device->profile == BT_PROFILE_HID_DEVICE;
    }
    return true;
}

static AutoConnectQuery get_auto_connect_query() {
    AutoConnectQuery query;
    run_on_file_task([&query] { bluetooth_paired_device_for_each(&query, query_auto_connect); });
    return query;
}

/** @return the saved peripherals that should be connected, but aren't */
static tt::std::vector<PeerAddress> get_unconnected_central_peers(BluetoothService* data) {
    AutoConnectQuery query = get_auto_connect_query();
    mutex_lock(&data->mutex);
    std::erase_if(query.central, [data](const PeerAddress& peer) {
        return contains_peer(data->connected_peers, peer.addr) || contains_peer(data->paused_peers, peer.addr);
    });
    data->wanted_peers = query.central;
    mutex_unlock(&data->mutex);
    return std::move(query.central);
}

/**
 * Lets the driver connect the saved peripherals that aren't connected as soon as they advertise,
 * without a scan. Peripherals that the driver doesn't wait for yet are tried again after the next automatic scan.
 * @return false when the driver can't, so a scan has to find them
 */
static bool connect_saved_central_peers(BluetoothService* data) {
    tt::std::vector<uint8_t> addrs;
    for (const auto& peer : get_unconnected_central_peers(data)) {
        addrs.insert(addrs.end(), peer.addr, peer.addr + BT_ADDR_LEN);
    }
    if (addrs.empty()) {
        if (data->connect_any_pending) {
            // Ends the wait for peripherals that shouldn't be connected anymore
            bluetooth_host_connect_any(data->device, nullptr, 0);
            data->connect_any_pending = false;
        }
        return true;
    }
    const size_t count = addrs.size() / BT_ADDR_LEN;
    // Replaces a wait that is pending
    const error_t error = bluetooth_host_connect_any(data->device, reinterpret_cast<const BtAddr*>(addrs.data()), count);
    data->connect_any_pending = error == ERROR_NONE;
    if (error == ERROR_NONE) {
        LOG_I(TAG, "Waiting for %u saved peripherals", (unsigned)count);
        return true;
    }
    // Busy: a scan or connection runs, and its end tries again
    return error == ERROR_RESOURCE_BUSY || error == ERROR_NOT_FOUND;
}

static void auto_start_profiles(BluetoothService* data) {
    // HID device profiles are not auto-started. The identity, address and bond set belong
    // to the app that starts the profile, so a service start would expose the current
    // identity as a keyboard with no app behind it. A paired host reconnects once an app
    // starts the profile.
    if (bluetooth_settings_get_spp_auto_start()) {
        LOG_I(TAG, "Auto-starting SPP server");
        if (Device* serial = bluetooth_serial_get()) {
            bluetooth_serial_start(serial);
            device_put(serial);
        }
    }
    if (bluetooth_settings_get_midi_auto_start()) {
        LOG_I(TAG, "Auto-starting MIDI server");
        if (Device* midi = bluetooth_midi_get()) {
            bluetooth_midi_start(midi);
            device_put(midi);
        }
    }
    // After the profiles, as their start ends a wait for saved peripherals
    AutoConnectQuery query = get_auto_connect_query();
    if (!query.central.empty() && !connect_saved_central_peers(data)) {
        LOG_I(TAG, "Central auto-connect peer found, starting scan");
        bluetooth_scan_start(data->device);
    }
}

// Lets the driver wait for the saved peripherals. When it can't, this connects to the first one that appeared
// in the last scan and isn't connected. The next one is connected when this one is, or after the next automatic scan.
static void auto_connect_central(BluetoothService* data) {
    if (connect_saved_central_peers(data)) {
        return;
    }
    for (const auto& peer : get_unconnected_central_peers(data)) {
        char name[BT_NAME_MAX + 1];
        if (find_scanned_name(data, peer.addr, name)) {
            char addr_hex[BLUETOOTH_ADDR_HEX_LENGTH + 1];
            bluetooth_addr_to_hex(peer.addr, addr_hex);
            LOG_I(TAG, "Auto-connecting to %s", addr_hex);
            if (bluetooth_host_connect(data->device, peer.addr) == ERROR_NONE) {
                return;
            }
        }
    }
}

// endregion

// region Events

static void save_connected_peer(BluetoothService* data, const BtProfileStateData& state) {
    BluetoothPairedDevice stored;
    bool exists = false;
    run_on_file_task([&] { exists = bluetooth_paired_device_load(state.addr, &stored) == ERROR_NONE; });

    if (state.profile == BT_PROFILE_CENTRAL) {
        // A peripheral is saved once its connection is ready, because it needs no separate pairing step
        BluetoothPairedDevice device = {};
        memcpy(device.addr, state.addr, BT_ADDR_LEN);
        device.auto_connect = exists ? stored.auto_connect : true;
        device.profile = BT_PROFILE_CENTRAL;
        if (!find_scanned_name(data, state.addr, device.name) && exists) {
            copy_name(device.name, stored.name);
        }
        run_on_file_task([&device] { bluetooth_paired_device_save(&device); });
    } else if (exists && stored.profile != static_cast<int>(state.profile)) {
        stored.profile = static_cast<int>(state.profile);
        run_on_file_task([&stored] { bluetooth_paired_device_save(&stored); });
    }
}

static void on_profile_state_changed(BluetoothService* data, const BtProfileStateData& state) {
    static const BtAddr NO_ADDR = {};
    if (state.profile == BT_PROFILE_CENTRAL && state.state == BT_PROFILE_STATE_IDLE && addr_equals(state.addr, NO_ADDR)) {
        // The driver stopped waiting for saved peripherals without a connection. The auto-scan finds them now.
        data->connect_any_pending = false;
        return;
    }
    if (state.profile == BT_PROFILE_CENTRAL) {
        mutex_lock(&data->mutex);
        auto& peers = data->connected_peers;
        if (state.state == BT_PROFILE_STATE_CONNECTED) {
            if (!contains_peer(peers, state.addr)) {
                PeerAddress peer;
                memcpy(peer.addr, state.addr, BT_ADDR_LEN);
                peers.push_back(peer);
            }
        } else {
            remove_peer(peers, state.addr);
        }
        mutex_unlock(&data->mutex);
    }

    if (state.profile == BT_PROFILE_CENTRAL && state.state != BT_PROFILE_STATE_IDLE) {
        // The connection that was waited for, or one that cancelled the wait
        data->connect_any_pending = false;
    }

    if (state.state == BT_PROFILE_STATE_CONNECTED) {
        save_connected_peer(data, state);
        if (state.profile == BT_PROFILE_CENTRAL && data->managed) {
            auto_connect_central(data);
        }
    } else if (state.state == BT_PROFILE_STATE_IDLE && state.profile == BT_PROFILE_CENTRAL) {
        // Search again when a peer wants to be auto-connected. After a scan, auto_connect_central() runs when it finishes.
        if (data->managed && !connect_saved_central_peers(data) &&
            !get_unconnected_central_peers(data).empty() && !bluetooth_is_scanning(data->device)) {
            bluetooth_scan_start(data->device);
        }
    }
}

static void on_pair_result(const BtPairResultData& result) {
    run_on_file_task([&result] {
        if (result.result == BT_PAIR_RESULT_SUCCESS) {
            if (!bluetooth_paired_device_exists(result.addr)) {
                BluetoothPairedDevice device = {};
                memcpy(device.addr, result.addr, BT_ADDR_LEN);
                device.auto_connect = true;
                device.profile = result.profile;
                bluetooth_paired_device_save(&device);
            }
        } else if (result.result == BT_PAIR_RESULT_BOND_LOST) {
            bluetooth_paired_device_remove(result.addr);
        }
    });
}

static void on_bluetooth_event(BluetoothService* data, const BtEvent& event) {
    switch (event.type) {
        case BT_EVENT_RADIO_STATE_CHANGED:
            data->auto_scan_enabled = event.radio_state == BT_RADIO_STATE_ON && data->managed;
            schedule_auto_scan(data, 0);
            if (event.radio_state == BT_RADIO_STATE_ON && data->managed) {
                auto_start_profiles(data);
            } else if (event.radio_state == BT_RADIO_STATE_OFF) {
                // The event can be older than a request to turn the radio back on, which must stay managed
                BtRadioState current = BT_RADIO_STATE_OFF;
                if (bluetooth_get_radio_state(data->device, &current) != ERROR_NONE || current == BT_RADIO_STATE_OFF) {
                    data->managed = false;
                    resume_all_peers(data);
                }
                data->connect_any_pending = false;
                clear_scan_results(data);
            }
            break;

        case BT_EVENT_SCAN_STARTED:
            // The scan cancelled the wait for saved peripherals
            data->connect_any_pending = false;
            clear_scan_results(data);
            break;

        case BT_EVENT_SCAN_FINISHED:
            // Auto-connect uses the peers of this scan
            read_found_peers(data);
            schedule_auto_scan(data, AUTO_SCAN_INTERVAL);
            if (data->managed) {
                auto_connect_central(data);
            }
            break;

        case BT_EVENT_PAIR_RESULT:
            on_pair_result(event.pair_result);
            break;

        case BT_EVENT_PROFILE_STATE_CHANGED:
            on_profile_state_changed(data, event.profile_state);
            break;

        default:
            break;
    }
}

/** Learns about the peers that connected before the service subscribed, e.g. when the host OS manages the radio */
static void load_connected_peers(BluetoothService* data) {
    BtAddr peers[RESYNC_PEER_CAPACITY];
    size_t count = RESYNC_PEER_CAPACITY;
    if (bluetooth_get_connected_peers(data->device, peers, &count) != ERROR_NONE) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        BtProfileStateData state {};
        memcpy(state.addr, peers[i], BT_ADDR_LEN);
        state.profile = BT_PROFILE_CENTRAL;
        state.state = BT_PROFILE_STATE_CONNECTED;
        on_profile_state_changed(data, state);
    }
}

/** Applies the connection events that were lost, for differences that two comparisons in a row found */
static void resync_connected_peers(BluetoothService* data) {
    BtAddr driver_peers[RESYNC_PEER_CAPACITY];
    size_t count = RESYNC_PEER_CAPACITY;
    if (bluetooth_get_connected_peers(data->device, driver_peers, &count) != ERROR_NONE) {
        return;
    }

    mutex_lock(&data->mutex);
    const tt::std::vector<PeerAddress> known = data->connected_peers;
    mutex_unlock(&data->mutex);

    tt::std::vector<BtProfileStateData> fixes;
    for (size_t i = 0; i < count; i++) {
        if (!contains_peer(known, driver_peers[i])) {
            BtProfileStateData state {};
            memcpy(state.addr, driver_peers[i], BT_ADDR_LEN);
            state.profile = BT_PROFILE_CENTRAL;
            state.state = BT_PROFILE_STATE_CONNECTED;
            fixes.push_back(state);
        }
    }
    // A full list may leave out connected peers
    const bool complete = count < RESYNC_PEER_CAPACITY;
    for (const auto& peer : known) {
        bool listed = !complete;
        for (size_t i = 0; i < count && !listed; i++) {
            listed = addr_equals(peer.addr, driver_peers[i]);
        }
        if (!listed) {
            BtProfileStateData state {};
            memcpy(state.addr, peer.addr, BT_ADDR_LEN);
            state.profile = BT_PROFILE_CENTRAL;
            state.state = BT_PROFILE_STATE_IDLE;
            fixes.push_back(state);
        }
    }

    const tt::std::vector<BtProfileStateData> pending = std::move(data->resync_pending);
    data->resync_pending.clear();
    for (const auto& state : fixes) {
        const bool confirmed = std::any_of(pending.begin(), pending.end(), [&state](const BtProfileStateData& previous) {
            return addr_equals(previous.addr, state.addr) && previous.state == state.state;
        });
        if (confirmed) {
            LOG_W(TAG, "Connected peers out of sync, fixing one");
            on_profile_state_changed(data, state);
        } else {
            data->resync_pending.push_back(state);
        }
    }
}

// endregion

// region Service

static int32_t thread_main(void* context) {
    auto* data = static_cast<BluetoothService*>(context);
    load_connected_peers(data);
    if (data->sync_radio_state) {
        data->sync_radio_state = false;
        BtEvent on_event {};
        on_event.type = BT_EVENT_RADIO_STATE_CHANGED;
        on_event.radio_state = BT_RADIO_STATE_ON;
        on_bluetooth_event(data, on_event);
    }
    while (data->running.load()) {
        task_event_group_wait_any(&data->event_group, nullptr, THREAD_POLL_INTERVAL);
        if (!data->running.load()) {
            break;
        }

        BtEvent event {};
        while (data->event_subscription != nullptr && event_poll(data->event_subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            on_bluetooth_event(data, event);
        }
        // After the events, as the start of a scan clears the results
        read_found_peers(data);

        if (data->auto_connect_changed.exchange(false) && data->connect_any_pending) {
            connect_saved_central_peers(data);
        }

        if (data->auto_scan_pending && static_cast<int32_t>(get_ticks() - data->next_auto_scan_tick) >= 0) {
            run_auto_scan(data);
        }

        if (static_cast<int32_t>(get_ticks() - data->next_resync_tick) >= 0) {
            data->next_resync_tick = get_ticks() + RESYNC_INTERVAL;
            resync_connected_peers(data);
        }

        // Nothing happens while the radio is off. Events that arrive meanwhile wait for the next thread.
        mutex_lock(&data->thread_mutex);
        BtRadioState state = BT_RADIO_STATE_OFF;
        if (bluetooth_get_radio_state(data->device, &state) == ERROR_NONE && state == BT_RADIO_STATE_OFF) {
            // What the off event does, as the thread can end before it arrives
            data->managed = false;
            data->auto_scan_enabled = false;
            data->auto_scan_pending = false;
            data->connect_any_pending = false;
            clear_scan_results(data);
            resume_all_peers(data);
            data->thread_active = false;
            mutex_unlock(&data->thread_mutex);
            LOG_I(TAG, "Radio off, thread stops");
            return 0;
        }
        mutex_unlock(&data->thread_mutex);
    }
    return 0;
}

/**
 * Starts the thread unless it is running. Called after the radio was turned on.
 * @return whether the thread runs
 */
static bool start_thread(BluetoothService* data) {
    mutex_lock(&data->thread_mutex);
    if (data->thread_active) {
        mutex_unlock(&data->thread_mutex);
        return true;
    }
    if (data->thread != nullptr) {
        // It ended by itself
        thread_join(data->thread, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(data->thread);
        data->thread = nullptr;
    }
    data->thread = thread_alloc_full("bluetooth", THREAD_STACK_SIZE, thread_main, data, -1);
    if (data->thread != nullptr) {
        thread_set_stack_external(data->thread, true);
    }
    if (data->thread == nullptr || thread_start(data->thread) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start the thread");
        if (data->thread != nullptr) {
            thread_free(data->thread);
            data->thread = nullptr;
        }
    } else {
        data->thread_active = true;
    }
    const bool active = data->thread_active;
    mutex_unlock(&data->thread_mutex);
    return active;
}

static void stop_thread(BluetoothService* data) {
    data->running = false;
    task_event_group_signal(&data->event_group, data->stop_bit);
    mutex_lock(&data->thread_mutex);
    Thread* thread = data->thread;
    data->thread = nullptr;
    data->thread_active = false;
    mutex_unlock(&data->thread_mutex);
    // Joined without the lock, which the thread takes
    if (thread != nullptr) {
        thread_join(thread, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(thread);
    }
}

static void* create_service(const ServiceManifest* /*manifest*/) {
    auto* data = tt::newObject<BluetoothService>();
    if (data != nullptr) {
        mutex_construct(&data->mutex);
        mutex_construct(&data->thread_mutex);
        mutex_construct(&data->attach_mutex);
    }
    return data;
}

static void destroy_service(const ServiceManifest* /*manifest*/, void* context) {
    auto* data = static_cast<BluetoothService*>(context);
    mutex_destruct(&data->mutex);
    mutex_destruct(&data->thread_mutex);
    mutex_destruct(&data->attach_mutex);
    tt::deleteObject(data);
}

static void release_resources(BluetoothService* data) {
    for (auto** subscription : { &data->event_subscription, &data->peer_subscription }) {
        if (*subscription != nullptr) {
            event_unsubscribe(*subscription);
            *subscription = nullptr;
        }
    }
    task_event_group_destruct(&data->event_group);
    device_put(data->device);
    data->device = nullptr;
}

/** Starts using a Bluetooth device. The device is referenced. Call with attach_mutex held. */
static error_t attach_device(BluetoothService* data, Device* device) {
    data->device = device;
    // State of a previous attachment doesn't apply to this one
    data->managed = false;
    data->auto_scan_enabled = false;
    data->auto_scan_pending = false;
    data->connect_any_pending = false;
    data->resync_pending.clear();
    mutex_lock(&data->mutex);
    data->connected_peers.clear();
    data->paused_peers.clear();
    data->scan_results.clear();
    mutex_unlock(&data->mutex);

    task_event_group_construct(&data->event_group);
    if (task_event_group_claim_bit(&data->event_group, &data->stop_bit) != ERROR_NONE) {
        release_resources(data);
        return ERROR_RESOURCE;
    }

    if (event_subscribe_queue(bluetooth_event_channel(), device, &data->event_group, BT_EVENT_QUEUE_CAPACITY, &data->event_subscription) != ERROR_NONE ||
        event_subscribe_queue(bluetooth_peer_found_event_channel(), device, &data->event_group, BT_EVENT_QUEUE_CAPACITY, &data->peer_subscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to subscribe to Bluetooth events");
    }

    // Runs here instead of after boot, so the radio comes up before Wi-Fi does. Both bring up the same co-processor
    // transport on boards with ESP-Hosted, and doing it concurrently makes both fail.
    data->running = true;
    BtRadioState radio_state = BT_RADIO_STATE_OFF;
    if (bluetooth_settings_get_enable() && !safe_mode_is_active()) {
        LOG_I(TAG, "Auto-enabling Bluetooth");
        data->managed = true;
        // Enabling a radio that is on already causes no event
        data->sync_radio_state = bluetooth_get_radio_state(device, &radio_state) == ERROR_NONE && radio_state == BT_RADIO_STATE_ON;
        if (bluetooth_set_radio_enabled(device, true) != ERROR_NONE) {
            LOG_E(TAG, "Failed to enable Bluetooth radio");
        } else if (!start_thread(data)) {
            // Nothing would handle the radio's events
            data->managed = false;
            bluetooth_set_radio_enabled(device, false);
        }
    } else if (bluetooth_get_radio_state(device, &radio_state) == ERROR_NONE && radio_state == BT_RADIO_STATE_ON) {
        // A radio that is on already (e.g. of the host OS) has events too, but it isn't managed: no automatic scans
        if (!start_thread(data)) {
            data->running = false;
            release_resources(data);
            return ERROR_RESOURCE;
        }
    }

    service = data;
    return ERROR_NONE;
}

/** Call with attach_mutex held */
static void detach_device(BluetoothService* data) {
    if (data->device == nullptr) {
        return;
    }
    service = nullptr;
    stop_thread(data);
    release_resources(data);
}

// A device that is probed starts after the service, and can stop and start again
static void on_device_event(const void*, const void* event_data, size_t, void* context) {
    auto* data = static_cast<BluetoothService*>(context);
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(event_data);
    if (device_get_type(device) != &BLUETOOTH_TYPE) {
        return;
    }
    mutex_lock(&data->attach_mutex);
    if ((event == DEVICE_EVENT_STARTED || event == DEVICE_EVENT_STOP_FAILED) && data->device == nullptr && device_get(device) == ERROR_NONE) {
        LOG_I(TAG, "Bluetooth device %s started", device->name);
        attach_device(data, device);
    } else if (event == DEVICE_EVENT_STOPPING && data->device == device) {
        detach_device(data);
    }
    mutex_unlock(&data->attach_mutex);
}

static error_t on_start(ServiceInstance* /*instance*/, void* context) {
    auto* data = static_cast<BluetoothService*>(context);
    error_t result = event_subscribe_callback(device_event_channel(), nullptr, on_device_event, data, &data->device_subscription);
    if (result != ERROR_NONE) {
        return result;
    }

    mutex_lock(&data->attach_mutex);
    // The device can have attached through its event already
    Device* device = nullptr;
    if (data->device == nullptr) {
        if (device_get_first_active_by_type(&BLUETOOTH_TYPE, &device) == ERROR_NONE) {
            result = attach_device(data, device);
        } else {
            LOG_I(TAG, "No Bluetooth device yet");
        }
    }
    mutex_unlock(&data->attach_mutex);

    // The service manager doesn't call on_stop() for a failed start
    if (result != ERROR_NONE) {
        event_unsubscribe(data->device_subscription);
        // An event can have attached a device after the failure
        mutex_lock(&data->attach_mutex);
        detach_device(data);
        mutex_unlock(&data->attach_mutex);
    }
    return result;
}

static void on_stop(ServiceInstance* /*instance*/, void* context) {
    auto* data = static_cast<BluetoothService*>(context);
    event_unsubscribe(data->device_subscription);
    mutex_lock(&data->attach_mutex);
    detach_device(data);
    mutex_unlock(&data->attach_mutex);
}

// endregion

// region Public API

static BluetoothPeer peer_from_paired_device(const BluetoothPairedDevice& device) {
    BluetoothPeer peer = {};
    memcpy(peer.addr, device.addr, BT_ADDR_LEN);
    copy_name(peer.name, device.name);
    peer.paired = true;
    peer.profile = device.profile;
    return peer;
}

struct PairedPeerQuery {
    void* context;
    bool (*on_peer)(const BluetoothPeer* peer, void* context);
    const tt::std::vector<PeerAddress>* connected;
    tt::std::vector<PeerAddress> listed;
    bool stopped;
};

static bool on_paired_device(const BluetoothPairedDevice* device, void* context) {
    auto* query = static_cast<PairedPeerQuery*>(context);
    BluetoothPeer peer = peer_from_paired_device(*device);
    if (contains_peer(*query->connected, peer.addr)) {
        peer.connected = true;
        PeerAddress listed;
        memcpy(listed.addr, peer.addr, BT_ADDR_LEN);
        query->listed.push_back(listed);
    }
    query->stopped = !query->on_peer(&peer, query->context);
    return !query->stopped;
}

// region File operations
// Callers can run on tasks with a stack in external RAM (e.g. the LVGL task), which must not access files or flash

/** Runs work on the file operations task and waits until it has finished */
static bool run_file_operation(file_ops_work_fn_t work, void* context) {
    TaskEventGroup group {};
    task_event_group_construct(&group);
    FileOpsSubscription subscription {};
    bool completed = false;
    file_ops_tag(&subscription, "bluetooth");
    if (file_ops_subscribe(&subscription, &group) == ERROR_NONE) {
        if (file_ops_queue(work, context, &subscription) == ERROR_NONE) {
            completed = file_ops_await(&subscription, portMAX_DELAY) == ERROR_NONE;
        }
        file_ops_unsubscribe(&subscription);
    }
    task_event_group_destruct(&group);
    return completed;
}

struct AutoStartJob {
    BtProfileId profile;
    bool enabled;
};

/** File operation: it runs on the file operations task, which frees the job */
static void save_auto_start_in_background(void* context) {
    auto* job = static_cast<AutoStartJob*>(context);
    if (job->profile == BT_PROFILE_SPP) {
        bluetooth_settings_set_spp_auto_start(job->enabled);
    } else if (job->profile == BT_PROFILE_MIDI) {
        bluetooth_settings_set_midi_auto_start(job->enabled);
    }
    delete job;
}

static void queue_save_auto_start(BtProfileId profile, bool enabled) {
    auto* job = new (::std::nothrow) AutoStartJob { profile, enabled };
    if (job == nullptr || file_ops_queue(save_auto_start_in_background, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue saving the auto start setting");
        delete job;
    }
}

struct AutoConnectJob {
    BtAddr addr;
    bool enabled;
};

/** File operation: it runs on the file operations task, which frees the job */
static void save_auto_connect_in_background(void* context) {
    auto* job = static_cast<AutoConnectJob*>(context);
    BluetoothPairedDevice device;
    if (bluetooth_paired_device_load(job->addr, &device) == ERROR_NONE) {
        device.auto_connect = job->enabled;
        if (bluetooth_paired_device_save(&device) != ERROR_NONE) {
            LOG_E(TAG, "Failed to save the auto-connect setting");
        }
    }
    delete job;
}

struct RemovePairedJob {
    BtAddr addr;
};

/** File operation: it runs on the file operations task, which frees the job */
static void remove_paired_in_background(void* context) {
    auto* job = static_cast<RemovePairedJob*>(context);
    bluetooth_paired_device_remove(job->addr);
    delete job;
}

static error_t queue_remove_paired(const BtAddr addr) {
    auto* job = new (::std::nothrow) RemovePairedJob {};
    if (job == nullptr) {
        LOG_E(TAG, "Failed to queue removing the paired device");
        return ERROR_OUT_OF_MEMORY;
    }
    memcpy(job->addr, addr, BT_ADDR_LEN);
    const error_t error = file_ops_queue(remove_paired_in_background, job, nullptr);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue removing the paired device");
        delete job;
    }
    return error;
}

struct PairedDeviceCollection {
    tt::std::vector<BluetoothPairedDevice> devices;
};

static bool collect_paired_device(const BluetoothPairedDevice* device, void* context) {
    static_cast<PairedDeviceCollection*>(context)->devices.push_back(*device);
    return true;
}

/** File operation: it runs on the file operations task */
static void collect_paired_devices_in_background(void* context) {
    bluetooth_paired_device_for_each(context, collect_paired_device);
}

// endregion

extern "C" {

const ServiceManifest bluetooth_service_manifest = {
    .id = BLUETOOTH_SERVICE_ID,
    .create_service = create_service,
    .destroy_service = destroy_service,
    .on_start = on_start,
    .on_stop = on_stop,
};

void bluetooth_service_for_each_scan_result(void* context, bool (*on_peer)(const BluetoothPeer* peer, void* context)) {
    // The service object outlives a detach, which only clears the pointer
    BluetoothService* current = service;
    if (current == nullptr) {
        return;
    }
    mutex_lock(&current->mutex);
    for (const auto& peer : current->scan_results) {
        if (!on_peer(&peer, context)) {
            break;
        }
    }
    mutex_unlock(&current->mutex);
}

void bluetooth_service_for_each_paired_peer(void* context, bool (*on_peer)(const BluetoothPeer* peer, void* context)) {
    if (service == nullptr) {
        return;
    }

    mutex_lock(&service->mutex);
    const tt::std::vector<PeerAddress> connected = service->connected_peers;
    mutex_unlock(&service->mutex);
    PairedPeerQuery query = {
        .context = context,
        .on_peer = on_peer,
        .connected = &connected,
        .listed = {},
        .stopped = false,
    };

    PairedDeviceCollection collection;
    if (!run_file_operation(collect_paired_devices_in_background, &collection)) {
        LOG_E(TAG, "Failed to read the paired devices");
        return;
    }
    for (const auto& device : collection.devices) {
        if (!on_paired_device(&device, &query)) {
            break;
        }
    }

    // The file system can lag behind a save, so a connected peer is listed even when its file isn't found yet
    for (const auto& connected_peer : connected) {
        if (query.stopped || contains_peer(query.listed, connected_peer.addr)) {
            continue;
        }
        BluetoothPeer peer = {};
        memcpy(peer.addr, connected_peer.addr, BT_ADDR_LEN);
        find_scanned_name(service, connected_peer.addr, peer.name);
        peer.paired = true;
        peer.connected = true;
        peer.profile = BT_PROFILE_CENTRAL;
        query.stopped = !on_peer(&peer, context);
    }
}

error_t bluetooth_service_set_radio_enabled(bool enabled) {
    if (service == nullptr) {
        return ERROR_INVALID_STATE;
    }
    error_t error;
    if (enabled) {
        // An ending thread clears managed when it reads the radio as off. Held until the radio left that state,
        // so the claim can't be cleared by a thread that read the state before it.
        mutex_lock(&service->thread_mutex);
        service->managed = true;
        BtRadioState state = BT_RADIO_STATE_ON;
        if (bluetooth_get_radio_state(service->device, &state) == ERROR_NONE && state != BT_RADIO_STATE_ON) {
            resume_all_peers(service);
        }
        error = bluetooth_set_radio_enabled(service->device, true);
        mutex_unlock(&service->thread_mutex);
    } else {
        error = bluetooth_set_radio_enabled(service->device, false);
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "service_set_radio_enabled(%d) failed: %s", enabled ? 1 : 0, error_to_string(error));
    } else if (enabled && !start_thread(service)) {
        // Nothing would handle the radio's events
        service->managed = false;
        bluetooth_set_radio_enabled(service->device, false);
        error = ERROR_RESOURCE;
    }
    return error;
}

error_t bluetooth_service_connect(const BtAddr addr, enum BtProfileId profile) {
    if (service == nullptr) {
        return ERROR_INVALID_STATE;
    }
    LOG_I(TAG, "connect(profile=%d)", static_cast<int>(profile));
    error_t error = ERROR_NOT_FOUND;
    switch (profile) {
        case BT_PROFILE_CENTRAL:
            resume_peer(service, addr);
            error = bluetooth_host_connect(service->device, addr);
            break;
        case BT_PROFILE_HID_DEVICE:
            if (Device* hid_device = bluetooth_hid_device_get()) {
                error = bluetooth_hid_device_start(hid_device, BT_HID_DEVICE_MODE_KEYBOARD);
                device_put(hid_device);
            }
            break;
        case BT_PROFILE_SPP:
            if (Device* serial = bluetooth_serial_get()) {
                error = bluetooth_serial_start(serial);
                queue_save_auto_start(BT_PROFILE_SPP, true);
                device_put(serial);
            }
            break;
        case BT_PROFILE_MIDI:
            if (Device* midi = bluetooth_midi_get()) {
                error = bluetooth_midi_start(midi);
                queue_save_auto_start(BT_PROFILE_MIDI, true);
                device_put(midi);
            }
            break;
    }
    return error;
}

/** Lets the thread update the peripherals that the driver waits for */
static void refresh_auto_connect(BluetoothService* data) {
    data->auto_connect_changed.store(true);
    mutex_lock(&data->thread_mutex);
    if (data->thread_active) {
        task_event_group_signal(&data->event_group, data->stop_bit);
    }
    mutex_unlock(&data->thread_mutex);
}

error_t bluetooth_service_disconnect(const BtAddr addr, enum BtProfileId profile) {
    if (service == nullptr) {
        return ERROR_INVALID_STATE;
    }
    LOG_I(TAG, "disconnect(profile=%d)", static_cast<int>(profile));
    error_t error = ERROR_NOT_FOUND;
    switch (profile) {
        case BT_PROFILE_CENTRAL:
            // Before the disconnect, as its event connects the saved peripherals again
            pause_peer(service, addr);
            error = bluetooth_host_disconnect(service->device, addr);
            if (error != ERROR_NONE) {
                // Without a disconnect event, a wait for saved peripherals would still connect this one
                refresh_auto_connect(service);
            }
            break;
        case BT_PROFILE_HID_DEVICE:
            if (Device* hid_device = bluetooth_hid_device_get()) {
                error = bluetooth_hid_device_stop(hid_device);
                device_put(hid_device);
            }
            break;
        case BT_PROFILE_SPP:
            if (Device* serial = bluetooth_serial_get()) {
                error = bluetooth_serial_stop(serial);
                device_put(serial);
            }
            break;
        case BT_PROFILE_MIDI:
            if (Device* midi = bluetooth_midi_get()) {
                error = bluetooth_midi_stop(midi);
                device_put(midi);
            }
            break;
    }
    return error;
}

void bluetooth_service_set_auto_connect(const BtAddr addr, bool enabled) {
    auto* job = new (::std::nothrow) AutoConnectJob {};
    if (job != nullptr) {
        memcpy(job->addr, addr, BT_ADDR_LEN);
        job->enabled = enabled;
    }
    if (job == nullptr || file_ops_queue(save_auto_connect_in_background, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue saving the auto-connect setting");
        delete job;
        return;
    }
    if (service != nullptr) {
        if (enabled) {
            resume_peer(service, addr);
        }
        // The thread reads the saved devices after the save, which runs on the same task
        refresh_auto_connect(service);
    }
}

error_t bluetooth_service_unpair(const BtAddr addr) {
    if (service == nullptr) {
        return ERROR_INVALID_STATE;
    }
    const error_t error = bluetooth_unpair(service->device, addr);
    // The saved peer stays while its bond does, so the bond can't be trusted unseen
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        LOG_W(TAG, "unpair failed: %s", error_to_string(error));
        return error;
    }
    return queue_remove_paired(addr);
}

}

// endregion
