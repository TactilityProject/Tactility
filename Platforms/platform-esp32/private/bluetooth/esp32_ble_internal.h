#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <tactility/drivers/bluetooth.h>
#include <tactility/error.h>
#include <tactility/file_ops.h>
// Must be included before any NimBLE header: log_common.h (pulled in by ble_hs.h)
// defines LOG_LEVEL_* as macros with the same names as tactility/log.h's LogLevel enum.
// Including tactility/log.h first ensures the enum is compiled before the macros shadow it.
#include <tactility/log.h>

#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_hs.h>
#include <host/ble_uuid.h>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>

constexpr size_t BLE_SCAN_RESULTS_MAX = 64;

// ---- Per-module headers (structs, accessors, sub-API externs) ----

/** A pairing that waits for the answer of the user */
struct BlePendingPairing {
    uint16_t conn_handle;
    BtAddr addr;
    uint8_t action;
};

#include <bluetooth/esp32_ble_spp.h>
#include <bluetooth/esp32_ble_midi.h>
#include <bluetooth/esp32_ble_hid.h>

struct BleCtx {
    // Mutexes
    SemaphoreHandle_t radio_mutex;  // guards radio state transitions
    // Guards GAP/GATT advertising & profile-switch calls (on_sync()'s advertising decision vs.
    // hid/spp/midi's _start()/_stop()). Deliberately separate from radio_mutex: radio_mutex can
    // be held for the duration of nimble_port_stop(), which blocks waiting for the NimBLE host
    // task to exit its run loop - taking that same mutex from code that can run ON the host task
    // (on_sync()) would deadlock disable against it. Nothing held under gap_mutex ever waits on
    // host-task progress, so it's safe to take from the host task itself.
    SemaphoreHandle_t gap_mutex;

    // Radio / scan state (atomic — read from multiple tasks)
    std::atomic<BtRadioState> radio_state;
    std::atomic<bool>         scan_active;
    // Set while the central has peers that are connecting or connected
    std::atomic<bool>         central_active;

    // Guards pending_pairings
    Mutex pairing_mutex;
    BlePendingPairing pending_pairings[CONFIG_BT_NIMBLE_MAX_CONNECTIONS];
    std::atomic<int> pair_agents;

    // Connection handles + active flags (atomic — accessed from multiple tasks)
    std::atomic<uint16_t> spp_conn_handle;
    std::atomic<bool>     spp_active;
    std::atomic<uint16_t> midi_conn_handle;
    std::atomic<bool>     midi_active;
    std::atomic<bool>     midi_use_indicate;  // true when client subscribed for INDICATE (e.g. Windows)
    std::atomic<bool>     hid_active;
    std::atomic<bool>     link_encrypted;
    // Established links in either role, maintained from the GAP connect and disconnect events.
    // Tells an idle radio from one in use before swapping the bond set.
    std::atomic<int>      conn_count;
    std::atomic<int>      pending_reset_count;

    // Timers
    esp_timer_handle_t midi_keepalive_timer; // 2-second periodic Active Sensing
    esp_timer_handle_t adv_restart_timer;    // one-shot after connect failure (500 ms)
    // One-shot timer used to dispatch dispatchDisable off the NimBLE host task.
    // nimble_port_stop() must not be called from the NimBLE host task itself.
    esp_timer_handle_t disable_timer;
    // Given by host_task() right after nimble_port_run() returns (i.e. the host
    // task has fully drained g_eventq_dflt and will process no further NimBLE
    // events). dispatch_disable() must wait on this before nimble_port_deinit(),
    // otherwise a reset event still executing on the host task can dereference
    // timer/callout state that deinit just freed. See on_reset()/dispatch_disable().
    SemaphoreHandle_t host_task_done_sem;
    // Posted to NimBLE's own default event queue (nimble_port_get_dflt_eventq())
    // from on_reset() instead of kicking disable_timer directly. ble_hs_reset()
    // calls reset_cb (on_reset) synchronously, then unconditionally falls through
    // to ble_hs_sync() -> ble_hs_timer_sched(), which touches the global static
    // ble_hs_timer with no locking. Firing disable_timer (and thus
    // nimble_port_stop() -> ble_hs_stop() -> ble_npl_callout_deinit(&ble_hs_timer))
    // from on_reset() races that in-flight ble_hs_sync() call on the SAME host
    // task from a DIFFERENT task (esp_timer task), nulling out ble_hs_timer's
    // callout mid-use -> null deref crash in ble_npl_callout_is_active(). Posting
    // this event instead defers the giveup until the host task's event loop is
    // idle again (FIFO-after the in-flight reset), so by the time disable_timer
    // fires, ble_hs_sync() for this reset has already returned and there is no
    // concurrent user of ble_hs_timer left on the host task.
    struct ble_npl_event giveup_event;

    // BLE device name (set before or after radio enable; applied in dispatch_enable)
    char device_name[BLE_DEVICE_NAME_MAX + 1];

    // Explicit identity (bluetooth_set_identity()). Empty means "use device_name".
    char identity[BLE_IDENTITY_MAX + 1];
    // Identity string that was resolved when the radio came up. A later rename does not change
    // it, so this (not the possibly-newer device_name) is what bluetooth_get_identity() reports
    // while the radio is on.
    char identity_resolved[BLE_IDENTITY_MAX + 1];
    // Resolved at radio enable: hash of identity (or device_name). Selects the bond store
    // slot and is folded into the advertising address. 0 while the radio has never been on.
    uint32_t identity_hash;
    // Address type used for advertising: BLE_OWN_ADDR_RANDOM once the identity address was
    // installed in on_sync(), BLE_OWN_ADDR_PUBLIC if that failed (or never ran).
    std::atomic<uint8_t> own_addr_type;

    // Scan data (guarded by scan_mutex), allocated only while the radio is on
    SemaphoreHandle_t scan_mutex;
    BtPeerRecord*     scan_results;
    ble_addr_t*       scan_addrs;
    size_t            scan_count;

    // Device reference (passed to subscribers via BtEvent delivery)
    struct Device* device;

    // Child devices (created by esp32_ble_start_device, destroyed by stop_device)
    struct Device* serial_child;
    struct Device* midi_child;
    struct Device* hid_device_child;
};

// Always returns the root BLE device's BleCtx regardless of which device is passed.
BleCtx* ble_get_ctx(struct Device* device);

// ---- General field accessors (defined in esp32_ble.cpp) ----

BtRadioState ble_get_radio_state(struct Device* device);

bool ble_central_is_active(struct Device* device);

bool ble_get_scan_active(struct Device* device);
void ble_set_scan_active(struct Device* device, bool v);

// ---- Scan data management (defined in esp32_ble_scan.cpp) ----
void ble_scan_clear_results(struct Device* device);

/**
 * Stop the background scan and cancel a connection attempt in flight. A profile start needs an
 * idle GAP. Does not wait for the cancel, see ble_prepare_profile_start().
 */
void ble_scan_abort(struct Device* device);

/**
 * Prepare the radio for a peripheral profile start. Aborts the background scan, then waits off
 * the host task until the GAP is idle.
 * @return false when the GAP is still busy after the timeout, the caller may still try.
 */
bool ble_prepare_profile_start(struct Device* device);

// ---- Event publishing ----
void ble_publish_event(struct Device* device, struct BtEvent event);

// ---- Advertising helpers (defined in esp32_ble.cpp) ----
void ble_start_advertising(struct Device* device, const ble_uuid128_t* svc_uuid);
void ble_start_advertising_hid(struct Device* device, uint16_t appearance);
void ble_schedule_adv_restart(struct Device* device, uint64_t delay_us);

// ---- Per-identity bond store + advertising address (defined in esp32_ble_identity.cpp) ----

/** FNV-1a hash of the identity string, never returns 0 or OWNER_TRANSITION. */
uint32_t ble_identity_hash(const char* identity);

/**
 * Derive a static random BLE address from the controller's public address and the identity
 * hash. The same controller and identity always yield the same address, different identities
 * yield different addresses.
 */
bool ble_identity_derive_addr(uint32_t identity_hash, const uint8_t base[BT_ADDR_LEN], uint8_t out[BT_ADDR_LEN]);

/**
 * Make @a identity_hash's bonds the active set. NimBLE keys bond records by peer address only,
 * so identities sharing one namespace would collide on the same peer. This swaps whole sets
 * between "nimble_bond" and one "btid_<hash>" archive namespace per identity, crash-safely.
 *
 * Touches NVS only. dispatch_enable() calls it with the host down,
 * ble_identity_apply_pending() on an idle running host.
 *
 * @return false when the swap could not be committed, the previous set stays active.
 */
bool ble_identity_bond_slot_activate(uint32_t identity_hash);

/**
 * Copies the bond with a peripheral of the central role from the bond store to the central bonds,
 * which every identity uses. No-op without a bond.
 * Writes NVS, so only on the NimBLE host task or the file operations task.
 * @return false when the bond could not be saved
 */
bool ble_central_bonds_save(const ble_addr_t* peer_addr);

/**
 * Removes a peripheral from the central bonds. Writes NVS, see ble_central_bonds_save().
 * @return false when the bond could not be removed, so it would be installed again
 */
bool ble_central_bonds_remove(const uint8_t addr[BT_ADDR_LEN]);

/**
 * Removes the bonds with a peer from the bond store and the central bonds, whatever the type of its address.
 * Writes NVS, see ble_central_bonds_save().
 * @param[in] radio_off the bonds are loaded from NVS first, which needs radio_mutex to keep the radio off
 * @return false when a bond could not be removed
 */
bool ble_bonds_remove(const uint8_t addr[BT_ADDR_LEN], bool radio_off);

/**
 * Finds the bond with a peer by its address value, as callers don't know the type of the address.
 * @param[out] out_addr the address with its type
 */
bool ble_bonds_find(const uint8_t addr[BT_ADDR_LEN], ble_addr_t* out_addr);

/**
 * Writes the central bonds to the bond store, on the file operations task.
 * Called after the store loaded a bond set.
 */
void ble_central_bonds_install();

/**
 * Run @a work on the file operations task and wait until it has finished. Flash and NVS writes
 * must not run on tasks with a stack in external RAM, which includes the LVGL task.
 * @warning Must not be called from the file operations task or while holding a lock that @a work takes.
 * @return false when the work could not be queued
 */
bool ble_run_file_operation(file_ops_work_fn_t work, void* context);

/**
 * Apply the pending identity to a radio that is already on, so a profile start does not
 * advertise under another app's identity. Called by the peripheral profile start functions
 * before they take gap_mutex.
 *
 * The bond set and the identity address only change together and only while the host is idle.
 * A busy radio keeps its identity for the session.
 *
 * @return true when the active identity afterwards is the pending one. Also true when there is
 *         nothing to do or when the radio is off and dispatch_enable() will resolve it.
 */
bool ble_identity_apply_pending(struct Device* device);

// ---- GAP scan callback (defined in esp32_ble_scan.cpp) ----
/** The GAP event handler of the peripheral role */
int ble_gap_event_handler(struct ble_gap_event* event, void* arg);

// The radio state machine: brings the NimBLE host up and down

/** Sets the context of the NimBLE host callbacks, nullptr when the device stops */
void ble_radio_attach(BleCtx* ctx);

/** Turns the radio on. Call with radio_mutex held. */
void ble_radio_enable(BleCtx* ctx);

/** Turns the radio off. Call with radio_mutex held, never on the NimBLE host task. */
void ble_radio_disable(BleCtx* ctx);

/** The callback of BleCtx::disable_timer: turns the radio off when the controller doesn't respond */
void ble_radio_disable_timer_callback(void* arg);

/** Sets the IO capabilities for pairing: with a pairing agent it asks for passkeys */
void ble_pairing_apply_io_capabilities(struct Device* device);

/** Handles BLE_GAP_EVENT_PASSKEY_ACTION of both roles. Runs on the NimBLE host task. */
void ble_pairing_on_passkey_action(struct Device* device, const struct ble_gap_event* event);

/** Forgets a pairing that waits for an answer, at a disconnect or a change of the encryption */
void ble_pairing_forget(struct Device* device, uint16_t conn_handle);

error_t ble_pairing_respond(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey);

error_t ble_pairing_set_agent(struct Device* device, bool registered);

int  ble_gap_disc_event_handler(struct ble_gap_event* event, void* arg);

// ---- Child driver definitions (one per profile sub-module) ----
extern struct Driver esp32_ble_serial_driver;
extern struct Driver esp32_ble_midi_driver;
extern struct Driver esp32_ble_hid_device_driver;

// ---- SPP GATT (defined in esp32_ble_spp.cpp) ----
// device must be the serial child Device*.
void    ble_spp_init_gatt_handles(struct Device* serial_child);
error_t ble_spp_start_internal(struct Device* serial_child);

// ---- MIDI GATT (defined in esp32_ble_midi.cpp) ----
// device must be the midi child Device*.
error_t ble_midi_start_internal(struct Device* midi_child);

// ---- Cross-module GATT char / service arrays ----
// Non-const: the .arg field is set to the child Device* at init time so that
// NimBLE access callbacks can retrieve the context without a global pointer.
extern struct ble_gatt_chr_def nus_chars_with_handle[];  // esp32_ble_spp.cpp
extern struct ble_gatt_chr_def midi_chars[];              // esp32_ble_midi.cpp

// ---- Cross-module service UUIDs ----
extern const ble_uuid128_t NUS_SVC_UUID;   // esp32_ble_spp.cpp
extern const ble_uuid128_t MIDI_SVC_UUID;  // esp32_ble_midi.cpp

// ---- Cross-module GATT handle variables ----
extern uint16_t nus_tx_handle;              // esp32_ble_spp.cpp
extern uint16_t midi_io_handle;             // esp32_ble_midi.cpp
extern uint16_t hid_kb_input_handle;        // esp32_ble_hid.cpp
extern uint16_t hid_consumer_input_handle;  // esp32_ble_hid.cpp
extern uint16_t hid_mouse_input_handle;     // esp32_ble_hid.cpp
extern uint16_t hid_gamepad_input_handle;   // esp32_ble_hid.cpp

// ---- HID active report map / appearance ----
extern const uint8_t* active_hid_rpt_map;    // esp32_ble_hid.cpp
extern size_t         active_hid_rpt_map_len; // esp32_ble_hid.cpp
extern uint16_t       hid_appearance;         // esp32_ble_hid.cpp
extern BleHidProfile  current_hid_profile;    // esp32_ble_hid.cpp

// ---- HCI gate (ble_hci_gate.c) — P4/esp-hosted only ----
// Controls whether hci_rx_handler forwards packets to NimBLE.
// Set true after nimble_port_init(), false before nimble_port_stop().
#if defined(CONFIG_ESP_HOSTED_ENABLED)
#ifdef __cplusplus
extern "C" {
#endif
void ble_hci_gate_set_active(bool active);
bool ble_hci_gate_wait_idle(int max_ms);
#ifdef __cplusplus
}
#endif
#endif // CONFIG_ESP_HOSTED_ENABLED

#endif // CONFIG_BT_NIMBLE_ENABLED
