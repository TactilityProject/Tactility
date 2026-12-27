#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>
#include <tactility/event.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

// ---- Device name ----

/**
 * Maximum BLE device name length in bytes, excluding the NUL terminator.
 * Must match CONFIG_BT_NIMBLE_GAP_DEVICE_NAME_MAX_LEN (set in device.py for BT devices).
 * ble_svc_gap_device_name_set() returns BLE_HS_EINVAL for names longer than this.
 */
#define BLE_DEVICE_NAME_MAX 64

// ---- Identity ----

/**
 * Maximum BLE identity length in bytes, excluding the NUL terminator.
 * The identity is never advertised: it is hashed into the radio's advertising address and
 * used to select which bond store the radio loads.
 */
#define BLE_IDENTITY_MAX 64

// ---- Address ----

#define BT_ADDR_LEN 6

typedef uint8_t BtAddr[BT_ADDR_LEN];

/** A 16, 32 or 128-bit UUID, stored as 128 bits in the little endian byte order of the air interface (see ble_peer.h) */
struct BleUuid {
    uint8_t bytes[16];
};

// ---- Radio ----

enum BtRadioState {
    BT_RADIO_STATE_OFF,
    BT_RADIO_STATE_ON_PENDING,
    BT_RADIO_STATE_ON,
    BT_RADIO_STATE_OFF_PENDING,
};

// ---- Peer record ----

#define BT_NAME_MAX 248

/** The most advertised service UUIDs a peer record holds */
#define BT_PEER_SERVICE_UUIDS_MAX 4

struct BtPeerRecord {
    BtAddr addr;
    /** BLE address type (BLE_ADDR_PUBLIC=0, BLE_ADDR_RANDOM=1, etc.) */
    uint8_t addr_type;
    char name[BT_NAME_MAX + 1];
    int8_t rssi;
    bool paired;
    bool connected;
    /** The service UUIDs the peer advertises, at most BT_PEER_SERVICE_UUIDS_MAX */
    struct BleUuid service_uuids[BT_PEER_SERVICE_UUIDS_MAX];
    uint8_t service_uuid_count;
    /** The advertised GAP appearance, 0 when unknown */
    uint16_t appearance;
    bool has_manufacturer_data;
    /** The company id of the advertised manufacturer data */
    uint16_t manufacturer_id;
};

// ---- Profile identifiers ----

enum BtProfileId {
    /** Connect to a peripheral, which gets the driver of its services (see ble_peer.h) */
    BT_PROFILE_CENTRAL,
    /** Present this device as a BLE HID peripheral (keyboard, gamepad) */
    BT_PROFILE_HID_DEVICE,
    /** BLE SPP serial port (Nordic UART Service / custom GATT) */
    BT_PROFILE_SPP,
    /** BLE MIDI (GATT-based) */
    BT_PROFILE_MIDI,
};

enum BtProfileState {
    BT_PROFILE_STATE_IDLE,
    BT_PROFILE_STATE_CONNECTING,
    BT_PROFILE_STATE_CONNECTED,
    BT_PROFILE_STATE_DISCONNECTING,
};

// ---- Events ----

enum BtEventType {
    /** Radio state changed */
    BT_EVENT_RADIO_STATE_CHANGED,
    /** Started scanning for peers */
    BT_EVENT_SCAN_STARTED,
    /** Finished scanning for peers */
    BT_EVENT_SCAN_FINISHED,
    /** A peer was found during a scan. Emitted on bluetooth_peer_found_event_channel(). */
    BT_EVENT_PEER_FOUND,
    /** Pairing needs the user: see BtPairAction, answer with bluetooth_pair_respond() */
    BT_EVENT_PAIR_REQUEST,
    /** Pairing attempt completed */
    BT_EVENT_PAIR_RESULT,
    /** A peer's connection state changed */
    BT_EVENT_CONNECT_STATE_CHANGED,
    /** A profile's state changed */
    BT_EVENT_PROFILE_STATE_CHANGED,
    /** Data was received on the BLE SPP (NUS) RX characteristic */
    BT_EVENT_SPP_DATA_RECEIVED,
    /** Data was received on the BLE MIDI I/O characteristic */
    BT_EVENT_MIDI_DATA_RECEIVED,
};

enum BtPairResult {
    BT_PAIR_RESULT_SUCCESS,
    BT_PAIR_RESULT_FAILED,
    BT_PAIR_RESULT_REJECTED,
    /** The peer lost its keys, so the bond is removed. A peripheral that this device connected to only pairs again when the user connects it again. */
    BT_PAIR_RESULT_BOND_LOST,
};

enum BtPairAction {
    /** Show the passkey, which the user types on the peer. Needs no answer. */
    BT_PAIR_ACTION_DISPLAY_PASSKEY,
    /** Show the passkey, the user confirms that the peer shows the same one */
    BT_PAIR_ACTION_CONFIRM_PASSKEY,
    /** The user enters the passkey that the peer shows */
    BT_PAIR_ACTION_ENTER_PASSKEY,
};

struct BtPairRequestData {
    BtAddr addr;
    enum BtPairAction action;
    /** The passkey to show, 0 for BT_PAIR_ACTION_ENTER_PASSKEY */
    uint32_t passkey;
};

struct BtPairResultData {
    BtAddr addr;
    enum BtPairResult result;
    /** Profile active when pairing completed (BtProfileId value) */
    int profile;
};

struct BtProfileStateData {
    BtAddr addr;
    enum BtProfileId profile;
    enum BtProfileState state;
};

struct BtEvent {
    enum BtEventType type;
    union {
        enum BtRadioState radio_state;
        struct BtPeerRecord peer;
        struct BtPairRequestData pair_request;
        struct BtPairResultData pair_result;
        struct BtProfileStateData profile_state;
    };
};

/** A queue depth that suits most subscribers of bluetooth_event_channel() and bluetooth_peer_found_event_channel() */
#define BT_EVENT_QUEUE_CAPACITY 8

// ---- Top-level Bluetooth API ----

struct BluetoothApi {
    /**
     * Get the radio state.
     * @param[in] device the bluetooth device
     * @param[out] state the current radio state
     * @return ERROR_NONE on success
     */
    error_t (*get_radio_state)(struct Device* device, enum BtRadioState* state);

    /**
     * Enable or disable the Bluetooth radio.
     * @param[in] device the bluetooth device
     * @param[in] enabled true to enable, false to disable
     * @return ERROR_NONE on success
     */
    error_t (*set_radio_enabled)(struct Device* device, bool enabled);

    /**
     * Start scanning for nearby BLE devices.
     * @param[in] device the bluetooth device
     * @return ERROR_NONE on success
     */
    error_t (*scan_start)(struct Device* device);

    /**
     * Stop an active scan.
     * @param[in] device the bluetooth device
     * @return ERROR_NONE on success
     */
    error_t (*scan_stop)(struct Device* device);

    /**
     * @param[in] device the bluetooth device
     * @return true when a scan is in progress
     */
    bool (*is_scanning)(struct Device* device);

    /**
     * @param[in] device the bluetooth device
     * @return true when a peripheral profile (HID device, SPP or MIDI) is active
     */
    bool (*is_peripheral_active)(struct Device* device);

    /**
     * Initiate pairing with a peer.
     * @param[in] device the bluetooth device
     * @param[in] addr the peer address
     * @return ERROR_NONE on success
     */
    error_t (*pair)(struct Device* device, const BtAddr addr);

    /**
     * Remove a previously paired peer.
     * @param[in] device the bluetooth device
     * @param[in] addr the peer address
     * @return ERROR_NONE on success
     */
    error_t (*unpair)(struct Device* device, const BtAddr addr);

    /**
     * Get the list of currently paired peers.
     * @param[in] device the bluetooth device
     * @param[out] out the buffer to write records into (may be NULL to query count only)
     * @param[in, out] count in: capacity of out, out: actual number of paired peers
     * @return ERROR_NONE on success
     */
    error_t (*get_paired_peers)(struct Device* device, struct BtPeerRecord* out, size_t* count);

    /**
     * Connect to a peer as the central device. Several peers can be connected.
     * Peripheral profiles are started with their own bluetooth_<profile>_start() call instead.
     * @param[in] device the bluetooth device
     * @param[in] addr the peer address
     * @return ERROR_NONE on success
     */
    error_t (*host_connect)(struct Device* device, const BtAddr addr);

    /**
     * Disconnect the peer connected as the central device.
     * @param[in] device the bluetooth device
     * @param[in] addr the peer address
     * @return ERROR_NONE on success
     */
    error_t (*host_disconnect)(struct Device* device, const BtAddr addr);

    /**
     * Set the BLE device name used in advertising and the GAP service.
     * Can be called before or after the radio is enabled.
     * If called while advertising is active, advertising restarts with the new name.
     * @param[in] device the bluetooth device
     * @param[in] name   NUL-terminated name (max BLE_DEVICE_NAME_MAX bytes)
     * @return ERROR_NONE on success, ERROR_INVALID_ARGUMENT if name is too long or NULL
     */
    error_t (*set_device_name)(struct Device* device, const char* name);

    /**
     * Get the current BLE device name.
     * @param[in]  device  the bluetooth device
     * @param[out] buf     buffer to write the name into
     * @param[in]  buf_len size of buf (must be >= BLE_DEVICE_NAME_MAX + 1)
     * @return ERROR_NONE on success
     */
    error_t (*get_device_name)(struct Device* device, char* buf, size_t buf_len);

    /**
     * Set the stable identity this radio advertises under.
     * The identity determines the static random advertising address and which bond set is
     * loaded, so different identities appear as separate bonded devices on the peer even
     * though they share one controller. Only its hash is used, the string is never transmitted.
     *
     * Defaults to the device name (see set_device_name()). While the radio is off the change
     * applies on the next enable. While it is on the change is pending until the next
     * peripheral profile start with the radio idle, or until the radio cycles. get_identity()
     * reports the identity in use.
     *
     * @param[in] device   the bluetooth device
     * @param[in] identity NUL-terminated identity (max BLE_IDENTITY_MAX bytes), NULL or ""
     *                     reverts to the device name
     * @return ERROR_NONE on success
     * @return ERROR_INVALID_ARGUMENT if identity is too long
     */
    error_t (*set_identity)(struct Device* device, const char* identity);

    /**
     * Get the identity the radio is currently advertising under (the resolved one, i.e. the
     * device name when no explicit identity was ever set).
     * @param[in]  device  the bluetooth device
     * @param[out] buf     buffer to write the NUL-terminated identity into
     * @param[in]  buf_len size of buf (must be >= BLE_IDENTITY_MAX + 1)
     * @return ERROR_NONE on success
     */
    error_t (*get_identity)(struct Device* device, char* buf, size_t buf_len);

    /**
     * Connect to whichever of these peers advertises first, without a scan.
     * Stays pending until one connects. A scan, host_connect() or another call ends it, so a
     * call with a count of 0 only ends the pending one.
     * NULL when not supported.
     * @param[in] device the bluetooth device
     * @param[in] addrs the peer addresses, NULL when count is 0
     * @param[in] count the number of addresses
     * @retval ERROR_RESOURCE_BUSY another connection is being made
     * @retval ERROR_NOT_FOUND no peer to wait for now, as each is connected or failed recently. Try again later.
     * @retval ERROR_RESOURCE the driver can't wait for these peers, so they need a scan
     */
    error_t (*host_connect_any)(struct Device* device, const BtAddr* addrs, size_t count);

    /**
     * Answer a BT_EVENT_PAIR_REQUEST. NULL when not supported.
     * @param[in] device the bluetooth device
     * @param[in] addr the peer address of the request
     * @param[in] accept false rejects the pairing
     * @param[in] passkey the passkey the user entered for BT_PAIR_ACTION_ENTER_PASSKEY
     * @retval ERROR_NOT_FOUND no pairing with the peer waits for an answer
     */
    error_t (*pair_respond)(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey);

    /**
     * Register or unregister a pairing agent: a subscriber that answers BT_EVENT_PAIR_REQUEST.
     * Registrations are counted. Without an agent the driver pairs without passkeys.
     * NULL when not supported.
     */
    error_t (*set_pair_agent)(struct Device* device, bool registered);

    /**
     * Lists the peripherals that are connected to this device as central and bound to a driver.
     * NULL when not supported.
     * @param[in] device the bluetooth device
     * @param[out] out the addresses
     * @param[in,out] count the capacity of out, then the number of peers that were written
     */
    error_t (*get_connected_peers)(struct Device* device, BtAddr* out, size_t* count);
};

extern const struct DeviceType BLUETOOTH_TYPE;

// ---- Public C API ----
// These are the only functions external code should call.
// The BluetoothApi struct above is the internal driver interface only.

error_t bluetooth_get_radio_state(struct Device* device, enum BtRadioState* state);
error_t bluetooth_set_radio_enabled(struct Device* device, bool enabled);

/**
 * Called after the radio accepted a request to turn on or off, on the task that made the request.
 * It must not call bluetooth_set_radio_enabled().
 */
typedef void (*BtRadioRequestCallback)(struct Device* device, bool enabled, void* context);

/**
 * Listen to the requests to turn a radio on or off.
 * Code that only works while the radio is on can start its task from the callback, so it needs none to wait for the radio.
 * @retval ERROR_RESOURCE when there is no room for another callback
 */
error_t bluetooth_radio_request_callback_add(BtRadioRequestCallback callback, void* context);

/** @retval ERROR_NOT_FOUND when the callback was not added */
error_t bluetooth_radio_request_callback_remove(BtRadioRequestCallback callback, void* context);

/** @return true when the radio is on or turning on */
bool    bluetooth_is_radio_on_or_pending(struct Device* device);
error_t bluetooth_scan_start(struct Device* device);
error_t bluetooth_scan_stop(struct Device* device);
bool    bluetooth_is_scanning(struct Device* device);
/** @return true when a peripheral profile (HID device, SPP or MIDI) is active */
bool    bluetooth_is_peripheral_active(struct Device* device);
error_t bluetooth_pair(struct Device* device, const BtAddr addr);
error_t bluetooth_unpair(struct Device* device, const BtAddr addr);
error_t bluetooth_get_paired_peers(struct Device* device, struct BtPeerRecord* out, size_t* count);

/** Connect to a peer as the central device. Its driver is bound by its services (see ble_peer.h). */
error_t bluetooth_host_connect(struct Device* device, const BtAddr addr);
/** Disconnect the peer connected as the central device. */
error_t bluetooth_host_disconnect(struct Device* device, const BtAddr addr);

/**
 * Connect to whichever of these peers advertises first, without a scan (see BluetoothApi::host_connect_any).
 * @retval ERROR_NOT_SUPPORTED connect them one by one after a scan
 */
error_t bluetooth_host_connect_any(struct Device* device, const BtAddr* addrs, size_t count);

/**
 * Answer a BT_EVENT_PAIR_REQUEST.
 * @param[in] accept false rejects the pairing
 * @param[in] passkey the passkey the user entered for BT_PAIR_ACTION_ENTER_PASSKEY, else ignored
 * @retval ERROR_NOT_FOUND no pairing with the peer waits for an answer
 * @retval ERROR_NOT_SUPPORTED the driver pairs without the user
 */
error_t bluetooth_pair_respond(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey);

/**
 * Register (or unregister) the caller as pairing agent while it can answer BT_EVENT_PAIR_REQUEST,
 * e.g. while a Bluetooth settings screen is shown. Registrations are counted.
 * With an agent, pairing asks for passkeys (MITM protection). Without one, it pairs without them.
 * @retval ERROR_NOT_SUPPORTED the driver pairs without the user
 */
error_t bluetooth_set_pair_agent(struct Device* device, bool registered);

/**
 * Lists the peripherals that are connected as central and bound to a driver (see BluetoothApi::get_connected_peers).
 * @retval ERROR_NOT_SUPPORTED the driver can't list them
 */
error_t bluetooth_get_connected_peers(struct Device* device, BtAddr* out, size_t* count);
error_t bluetooth_set_device_name(struct Device* device, const char* name);
error_t bluetooth_get_device_name(struct Device* device, char* buf, size_t buf_len);

/**
 * Set the stable identity this radio advertises under (see BluetoothApi::set_identity).
 * Defaults to the device name when never set. Applies on the next radio enable, or at the
 * next peripheral profile start while the radio is on and idle.
 * @param[in] device   the bluetooth device
 * @param[in] identity NUL-terminated identity (max BLE_IDENTITY_MAX bytes), NULL or "" reverts
 *                     to the device name
 * @return ERROR_NONE on success, ERROR_INVALID_ARGUMENT if too long
 */
error_t bluetooth_set_identity(struct Device* device, const char* identity);

/**
 * Get the identity the radio is currently advertising under.
 * @param[in]  device  the bluetooth device
 * @param[out] buf     buffer to write the NUL-terminated identity into
 * @param[in]  buf_len size of buf (must be >= BLE_IDENTITY_MAX + 1)
 * @return ERROR_NONE on success
 */
error_t bluetooth_get_identity(struct Device* device, char* buf, size_t buf_len);

/**
 * The channel of the events of all Bluetooth devices, with the device as source and a BtEvent as data.
 * It has all events except BT_EVENT_PEER_FOUND. A subscription stays while the device or its radio stops and starts.
 * Get the peers that connected before the subscription with bluetooth_get_connected_peers().
 * Callbacks run on the task of the driver, so they must not block or call the device.
 */
struct EventChannel* bluetooth_event_channel(void);

/**
 * The channel of the peers that scans find, with the Bluetooth device as source and a BtPeerRecord as data.
 * A scan can report a peer many times, so its events are apart from the ones that must not be lost.
 * Subscribers of both channels read the peers first when they handle BT_EVENT_SCAN_FINISHED.
 */
struct EventChannel* bluetooth_peer_found_event_channel(void);

/**
 * For drivers: emits an event. BT_EVENT_PEER_FOUND goes to bluetooth_peer_found_event_channel(), the others to
 * bluetooth_event_channel().
 * @param[in] device the bluetooth device
 * @param[in] event the event
 */
error_t bluetooth_event_emit(struct Device* device, const struct BtEvent* event);

/**
 * @deprecated Use event_subscribe_queue() with bluetooth_event_channel() and bluetooth_peer_found_event_channel().
 * Fields other than `bit` are for internal use only.
 */
struct BtEventSubscription {
    /** The bit of the event group that an event signals */
    uint32_t bit;

    struct {
        struct EventSubscription* subscription;
        struct EventSubscription* peer_found_subscription;
        struct TaskEventGroup* event_group;
        /** Guards the queue */
        struct Mutex mutex;
        struct BtEvent queue[BT_EVENT_QUEUE_CAPACITY];
        uint8_t head;
        uint8_t count;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with bluetooth_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with bluetooth_event_channel()")))
error_t bluetooth_event_subscribe(struct Device* device, struct BtEventSubscription* sub, struct TaskEventGroup* event_group);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t bluetooth_event_unsubscribe(struct Device* device, struct BtEventSubscription* sub);

/** @deprecated Use event_poll() */
__attribute__((deprecated("Use event_poll()")))
error_t bluetooth_event_poll(struct BtEventSubscription* sub, struct BtEvent* out_event);

#ifdef __cplusplus
}
#endif
