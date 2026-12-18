// SPDX-License-Identifier: Apache-2.0
#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>
#include <bluetooth/esp32_ble_central.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_id.h>
#include <host/ble_store.h>
#include <host/util/util.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>
#include <store/config/ble_store_config.h>

#include <cstring>

constexpr auto* TAG = "esp32_ble_radio";
#include <tactility/log.h>
#include <tactility/memory.h>
#include <esp_mac.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include <esp_bt.h>
#endif
#include <esp_timer.h>

#if defined(CONFIG_ESP_HOSTED_ENABLED)
#include <esp_hosted.h>
extern "C" {
#include <esp_hosted_misc.h>
}
#endif

// ble_store_config_init() is not declared in the public header in some IDF versions.
extern "C" void ble_store_config_init(void);

// Delay before on_sync() restarts advertising for an already-active profile.
constexpr uint64_t ADV_ON_SYNC_DELAY_US = 100'000;

// The context of the NimBLE host callbacks, whose signature (on_sync, on_reset) can't carry a
// Device*. All other callbacks receive Device* via their void* arg parameter.
static BleCtx* s_ctx = nullptr;

static void on_sync();
static void on_reset(int reason);
static void host_task(void* param);

void ble_radio_attach(BleCtx* ctx) {
    s_ctx = ctx;
}

// ---- NimBLE host sync / reset callbacks ----

/**
 * Install the advertising address of the active identity: the controller's public BD_ADDR
 * with the identity hash mixed in, as a static random address. Also used when the identity
 * changes on a running radio, before any advertising starts.
 */
static void apply_identity_own_addr(BleCtx* ctx) {
    if (ctx->identity_hash == 0) {
        ctx->own_addr_type.store(BLE_OWN_ADDR_PUBLIC);
        return;
    }

    uint8_t base[BT_ADDR_LEN] = {};
    if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, base, nullptr) != 0) {
        // Fallback for controllers that have not reported their BD_ADDR over HCI yet. On a
        // hosted setup this is the host's MAC, which is still stable across reboots.
        esp_read_mac(base, ESP_MAC_BT);
    }

    uint8_t addr[BT_ADDR_LEN];
    if (!ble_identity_derive_addr(ctx->identity_hash, base, addr)) {
        ctx->own_addr_type.store(BLE_OWN_ADDR_PUBLIC);
        return;
    }

    int rc = ble_hs_id_set_rnd(addr);
    if (rc != 0) {
        // Advertising falls back to the public address, so peers share one identity.
        ctx->own_addr_type.store(BLE_OWN_ADDR_PUBLIC);
        LOG_E(TAG, "identity: set random address failed (rc=%d), advertising with public address", rc);
        return;
    }

    ctx->own_addr_type.store(BLE_OWN_ADDR_RANDOM);
    LOG_I(TAG, "identity %08lx advertising as %02x:%02x:%02x:%02x:%02x:%02x (static random)",
             (unsigned long)ctx->identity_hash,
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

/**
 * Apply the pending identity to a radio that is already on, see esp32_ble_internal.h. Runs on
 * the caller's task, never on the NimBLE host task.
 */
bool ble_identity_apply_pending(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx == nullptr) return false;

    // radio_mutex then gap_mutex, the order ble_radio_enable() and api_set_device_name() use.
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    if (ctx->radio_state.load() != BT_RADIO_STATE_ON) {
        // ble_radio_enable() resolves the identity from the pending values when it comes up.
        xSemaphoreGive(ctx->radio_mutex);
        return true;
    }
    const char* pending = (ctx->identity[0] != '\0') ? ctx->identity : ctx->device_name;
    const uint32_t pending_hash = ble_identity_hash(pending);
    if (pending_hash == ctx->identity_hash) {
        xSemaphoreGive(ctx->radio_mutex);
        return true;
    }

    // Waiting for bonded peripherals is not a connection, end it so it does not hold the identity
    ble_central_cancel_connect_any(true);
    // No connection may start between the check below and the switch of the bond set
    const bool admission_paused = ble_central_pause_admission();
    xSemaphoreTake(ctx->gap_mutex, portMAX_DELAY);

    // A background scan is not a profile, abort it so it does not hold the GAP or the identity.
    ble_scan_abort(device);

    // The bond set and the address only change while nothing is connected or active. A live
    // link was authenticated against the old set, and an active profile owns the identity.
    const bool idle = admission_paused && !ble_gap_adv_active() && !ble_gap_disc_active() && !ble_gap_conn_active() &&
                      ctx->conn_count.load() == 0 &&
                      ctx->name_res_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE &&
                      !ctx->spp_active.load() && !ctx->midi_active.load() && !ctx->hid_active.load() &&
                      !ble_central_is_active(device);
    if (!idle) {
        xSemaphoreGive(ctx->gap_mutex);
        ble_central_resume_admission();
        xSemaphoreGive(ctx->radio_mutex);
        LOG_I(TAG, "identity: radio busy, '%s' joins the current identity '%s'",
              pending, ctx->identity_resolved);
        return false;
    }

    if (!ble_identity_bond_slot_activate(pending_hash)) {
        xSemaphoreGive(ctx->gap_mutex);
        ble_central_resume_admission();
        xSemaphoreGive(ctx->radio_mutex);
        LOG_W(TAG, "identity: could not activate the bond set of '%s'; staying on '%s'",
              pending, ctx->identity_resolved);
        return false;
    }
    // Drop the cached NVS records and load the newly active bond set.
    ble_store_config_init();

    ctx->identity_hash = pending_hash;
    strncpy(ctx->identity_resolved, pending, BLE_IDENTITY_MAX);
    ctx->identity_resolved[BLE_IDENTITY_MAX] = '\0';
    // Install the identity address before any advertising starts.
    apply_identity_own_addr(ctx);

    xSemaphoreGive(ctx->gap_mutex);
    ble_central_resume_admission();
    xSemaphoreGive(ctx->radio_mutex);
    LOG_I(TAG, "identity switched to '%s' (%08lx) on the running radio",
          ctx->identity_resolved, (unsigned long)pending_hash);
    return true;
}

bool ble_prepare_profile_start(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    ble_central_cancel_connect_any(true);
    // Name resolution keeps opening central connections to read peer names.
    ble_scan_abort(device);

    // A cancelled connect attempt clears asynchronously on the NimBLE host task, and an open
    // name-read link is terminated the same way. Runs on the caller's task, never on the host
    // task. The GATT switch and the bond swap both need no link at all.
    const int64_t deadline = esp_timer_get_time() + 500'000;
    uint16_t terminated_link = BLE_HS_CONN_HANDLE_NONE;
    while (ble_gap_conn_active() || ble_gap_disc_active() ||
           ctx->name_res_conn_handle.load() != BLE_HS_CONN_HANDLE_NONE) {
        uint16_t name_res_link = ctx->name_res_conn_handle.load();
        if (name_res_link != BLE_HS_CONN_HANDLE_NONE && name_res_link != terminated_link) {
            // The link may have completed after ble_scan_abort(), end it now.
            ble_gap_terminate(name_res_link, BLE_ERR_REM_USER_CONN_TERM);
            terminated_link = name_res_link;
        }
        if (esp_timer_get_time() > deadline) {
            LOG_W(TAG, "profile start: GAP still busy after 500 ms (disc=%d conn=%d name_res=%d)",
                  (int)ble_gap_disc_active(), (int)ble_gap_conn_active(),
                  (int)(ctx->name_res_conn_handle.load() != BLE_HS_CONN_HANDLE_NONE));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

static void on_sync() {
    LOG_I(TAG, "NimBLE synced (nus_tx=%u midi_io=%u hid_kb=%u hid_cs=%u hid_ms=%u hid_gp=%u)",
             nus_tx_handle, midi_io_handle,
             hid_kb_input_handle, hid_consumer_input_handle,
             hid_mouse_input_handle, hid_gamepad_input_handle);
    BleCtx* ctx = s_ctx;
    if (ctx == nullptr) return;

    // Must happen before ble_hs_util_ensure_addr()/ble_hs_id_infer_auto() below: they cache
    // which address type the host uses, and advertising additionally reads own_addr_type.
    apply_identity_own_addr(ctx);

    ctx->pending_reset_count.store(0);

    uint8_t own_addr_type;
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) LOG_E(TAG, "ensure_addr failed (rc=%d)", rc);
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) LOG_E(TAG, "infer addr type failed (rc=%d)", rc);

    // Sync GATT handle values — pass the child device so the GATT callbacks
    // can retrieve child driver data (BleSppCtx / BleMidiCtx) without globals.
    ble_spp_init_gatt_handles(ctx->serial_child);
    ble_midi_init_gatt_handles(ctx->midi_child);

    // A connection starts the worker when this fails
    ble_central_start_worker();
    ctx->radio_state.store(BT_RADIO_STATE_ON);
    ble_central_open_admission();
    struct BtEvent e = {};
    e.type = BT_EVENT_RADIO_STATE_CHANGED;
    e.radio_state = BT_RADIO_STATE_ON;
    ble_publish_event(ctx->device, e);

    // Deferred, not synchronous: an app reacting to the event just published above (e.g.
    // starting HID) races this to set hid/spp/midi_active. Starting advertising here and
    // tearing it down again a few ms later for a profile switch was observed to corrupt the
    // NimBLE host's HCI event pool (crash in os_memblock_get, called from
    // lld_adv_end_ind_handler_hack). The delay gives that app time to react first.
    // The callback only restarts advertising for profiles that are already active (it does
    // nothing when none is), so this also recovers advertising after a controller reset.
    ble_schedule_adv_restart(ctx->device, ADV_ON_SYNC_DELAY_US);
}

void ble_radio_disable_timer_callback(void* arg) {
    BleCtx* ctx = (BleCtx*)arg;
    // Matches api_set_radio_enabled()'s locking so the give-up teardown can't run
    // concurrently with a user-initiated ble_radio_enable()/ble_radio_disable() on
    // the same ctx (both would otherwise race nimble_port_stop()/deinit()).
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    ble_radio_disable(ctx);
    xSemaphoreGive(ctx->radio_mutex);
}

// Runs on the NimBLE host task, but only once the event loop is idle again —
// i.e. strictly after the ble_hs_reset()/ble_hs_sync() call that triggered the
// giveup has fully returned (this event was queued behind it on g_eventq_dflt).
// Safe to kick disable_timer here: no in-flight NimBLE call is touching
// ble_hs_timer on this task anymore. See giveup_event's comment in BleCtx.
static void giveup_event_cb(struct ble_npl_event* ev) {
    BleCtx* ctx = (BleCtx*)ble_npl_event_get_arg(ev);
    if (ctx != nullptr && ctx->disable_timer != nullptr) {
        esp_timer_start_once(ctx->disable_timer, 0);
    }
}

static void on_reset(int reason) {
    LOG_W(TAG, "NimBLE host reset (reason=%d)", reason);
    BleCtx* ctx = s_ctx;
    if (ctx == nullptr) return;

    if (ctx->radio_state.load() == BT_RADIO_STATE_ON_PENDING) {
        int count = ctx->pending_reset_count.fetch_add(1) + 1;
        if (count == 3) {
            LOG_E(TAG, "BT controller unresponsive after 3 resets — giving up");
            // Do NOT fire disable_timer directly from here: ble_hs_reset() (our
            // caller) unconditionally falls through to ble_hs_sync() right after
            // reset_cb returns, which touches the unlocked global ble_hs_timer.
            // Queue the giveup behind that on NimBLE's own event queue instead —
            // see giveup_event_cb().
            ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &ctx->giveup_event);
        }
    }
}

static void host_task(void* param) {
    LOG_I(TAG, "BLE host task started");
    nimble_port_run();
    // Signal that this task will not process any further NimBLE events (g_eventq_dflt
    // is fully drained past the stop sentinel) before ble_radio_disable() is allowed to
    // proceed to nimble_port_deinit(). nimble_port_stop()'s own semaphore only confirms
    // the stop event was serviced, not that the host task has stopped dequeuing events —
    // a fresh HCI-ack-wait timeout can still queue and run ble_hs_ev_reset in that gap,
    // racing against deinit freeing ble_hs_timer's callout (crash: ble_hs_timer_sched ->
    // ble_npl_callout_is_active on a freed/zeroed callout).
    if (s_ctx != nullptr && s_ctx->host_task_done_sem != nullptr) {
        xSemaphoreGive(s_ctx->host_task_done_sem);
    }
    // nimble_port_deinit() is called by ble_radio_disable() after nimble_port_stop() returns.
    // Delete this task directly instead of calling nimble_port_freertos_deinit(): that helper
    // goes through esp_nimble_disable(), which does vTaskDelete(host_task_h) on the port's
    // global handle. If a re-enable already ran, host_task_h points at the NEW host task and
    // this old task would delete it (intermittent crash when toggling the radio off/on fast).
    vTaskDelete(nullptr);
}

// ---- Dispatch helpers ----

static void free_scan_buffers(BleCtx* ctx) {
    xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
    memory_free(ctx->scan_results);
    memory_free(ctx->scan_addrs);
    ctx->scan_results = nullptr;
    ctx->scan_addrs   = nullptr;
    ctx->scan_count   = 0;
    xSemaphoreGive(ctx->scan_mutex);
}

void ble_radio_enable(BleCtx* ctx) {
    if (ctx->radio_state.load() != BT_RADIO_STATE_OFF) {
        LOG_W(TAG, "Cannot enable from current state");
        return;
    }

    ctx->radio_state.store(BT_RADIO_STATE_ON_PENDING);
    {
        struct BtEvent e = {};
        e.type = BT_EVENT_RADIO_STATE_CHANGED;
        e.radio_state = BT_RADIO_STATE_ON_PENDING;
        ble_publish_event(ctx->device, e);
    }

#if defined(CONFIG_ESP_HOSTED_ENABLED)
    if (esp_hosted_connect_to_slave() != ESP_OK) {
        LOG_W(TAG, "esp_hosted_connect_to_slave failed");
    }
    if (esp_hosted_bt_controller_init() != ESP_OK) {
        LOG_W(TAG, "esp_hosted_bt_controller_init failed");
    }
    if (esp_hosted_bt_controller_enable() != ESP_OK) {
        LOG_W(TAG, "esp_hosted_bt_controller_enable failed");
    }
#endif

    constexpr MemoryPolicy scan_policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
    ctx->scan_results = static_cast<BtPeerRecord*>(memory_calloc_with_policy(BLE_SCAN_RESULTS_MAX, sizeof(BtPeerRecord), &scan_policy));
    ctx->scan_addrs   = static_cast<ble_addr_t*>(memory_calloc_with_policy(BLE_SCAN_RESULTS_MAX, sizeof(ble_addr_t), &scan_policy));
    ctx->scan_count   = 0;
    bool scan_alloc_failed = ctx->scan_results == nullptr || ctx->scan_addrs == nullptr;
    xSemaphoreGive(ctx->scan_mutex);

    // Resolve the identity and make its bond set the active one before the NimBLE host comes
    // up: ble_store_config_init() below loads the bond records from NVS, so the swap has to be
    // committed while the host is still down (and before it can advertise).
    const char* identity = (ctx->identity[0] != '\0') ? ctx->identity : ctx->device_name;
    const uint32_t identity_hash = ble_identity_hash(identity);
    ctx->conn_count.store(0);
    ctx->name_res_abort.store(false);
    ctx->name_res_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    if (!scan_alloc_failed) {
        if (ble_identity_bond_slot_activate(identity_hash)) {
            ctx->identity_hash = identity_hash;
            strncpy(ctx->identity_resolved, identity, BLE_IDENTITY_MAX);
            ctx->identity_resolved[BLE_IDENTITY_MAX] = '\0';
        } else {
            // Keep the identity whose bonds are actually active. A profile start retries the swap.
            LOG_W(TAG, "identity: '%s' not activated, staying on '%s'", identity,
                  ctx->identity_resolved[0] != '\0' ? ctx->identity_resolved : "public address");
        }
    }

    int rc = scan_alloc_failed ? -1 : 0;
    if (!scan_alloc_failed) {
#if CONFIG_IDF_TARGET_ESP32S31
        // IDF 6.1 preview: esp_bt_controller_deinit() asserts in
        // btdm_osal_elem_mempool_deinit() even after a clean host deinit + controller disable,
        // so the controller is kept initialized and only disabled between sessions.
        if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
            esp_bt_controller_config_t config_opts = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
            rc = esp_bt_controller_init(&config_opts);
        }
        if (rc == 0 && esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
            rc = esp_bt_controller_enable(ESP_BT_MODE_BLE);
        }
        // esp_nimble_init() resets the NimBLE port's internal deinit flag itself.
        if (rc == 0) {
            rc = esp_nimble_init();
        }
#else
        rc = nimble_port_init();
#endif
    }
    if (rc != 0) {
        if (scan_alloc_failed) {
            LOG_E(TAG, "Scan buffer allocation failed");
        } else {
            LOG_E(TAG, "nimble_port_init failed (rc=%d)", rc);
        }

        enum BtRadioState failure_state = BT_RADIO_STATE_OFF;
#if CONFIG_IDF_TARGET_ESP32S31
        // If the controller was enabled before esp_nimble_init() failed, roll it back so the
        // reported radio state matches the hardware and a later enable starts from a known state.
        if (!scan_alloc_failed && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) {
            esp_err_t disable_result = esp_bt_controller_disable();
            if (disable_result != ESP_OK) {
                LOG_E(TAG, "controller rollback failed: %s", esp_err_to_name(disable_result));
                failure_state = BT_RADIO_STATE_ON;
            }
        }
#endif

        free_scan_buffers(ctx);
        ctx->radio_state.store(failure_state);
        struct BtEvent e = {};
        e.type = BT_EVENT_RADIO_STATE_CHANGED;
        e.radio_state = failure_state;
        ble_publish_event(ctx->device, e);
        return;
    }

    // Re-init the giveup event every enable cycle, npl_funcs only exists after
    // nimble_port_init(). nimble_port_deinit() frees the event pool that giveup_event's block
    // came from, so any state left in giveup_event is stale. Zero the whole event object before
    // ble_npl_event_init(): on targets where ble_npl_event embeds btdm_osal_event (e.g. S31),
    // init populates the embedded struct in place, while pointer-based ports reuse a stale pool
    // pointer otherwise.
    std::memset(&ctx->giveup_event, 0, sizeof(ctx->giveup_event));
    ble_npl_event_init(&ctx->giveup_event, giveup_event_cb, ctx);

    ble_hs_cfg.sync_cb         = on_sync;
    ble_hs_cfg.reset_cb        = on_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ble_pairing_apply_io_capabilities(ctx->device);
    ble_hs_cfg.sm_bonding        = 1;
    ble_hs_cfg.sm_mitm           = 1;
    ble_hs_cfg.sm_sc             = 1;
    ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_store_config_init();
    ble_hs_cfg.store_read_cb   = ble_store_config_read;
    ble_hs_cfg.store_write_cb  = ble_store_config_write;
    ble_hs_cfg.store_delete_cb = ble_store_config_delete;

    // Clear any stale "value_changed" flags left in NVS CCCD records.
    // Old firmware called ble_svc_gatt_changed(0, 0xFFFF) from switchGattProfile(),
    // which sets value_changed=1 in NVS for all bonded-but-disconnected peers.
    // On reconnect NimBLE sends a Service Changed indication; Windows disconnects
    // without ACKing (it re-discovers instead), so NimBLE never clears the flag,
    // causing an infinite reconnect loop. Purge all value_changed flags on every
    // enable so the first reconnect after re-enable always succeeds.
    {
        // Zero-initialize: peer_addr={0} matches any peer (== BLE_ADDR_ANY),
        // chr_val_handle=0 matches any handle — both are wildcards per the
        // ble_store_config_find_cccd() implementation.
        struct ble_store_key_cccd cccd_key = {};
        struct ble_store_value_cccd cccd_val = {};
        int n_cleared = 0;
        while (ble_store_read_cccd(&cccd_key, &cccd_val) == 0) {
            if (cccd_val.value_changed) {
                cccd_val.value_changed = 0;
                ble_store_write_cccd(&cccd_val);
                n_cleared++;
            }
            cccd_key.idx++;
        }
        if (n_cleared > 0) {
            LOG_I(TAG, "Cleared %d stale CCCD value_changed flag(s) from NVS", n_cleared);
        }
    }

    ble_svc_gap_init();
    ble_svc_gatt_init();

    // Register base GATT services (NUS + MIDI; HID added by switch_profile when started)
    ble_hid_init_gatt();

    ble_svc_gap_device_name_set(ctx->device_name);
    ble_att_set_preferred_mtu(BLE_ATT_MTU_MAX);

#if defined(CONFIG_ESP_HOSTED_ENABLED)
    ble_hci_gate_set_active(true);  // Open gate: NimBLE transport pool is ready
#endif
    // Drain any stale "done" signal left over from a previous cycle (e.g. if the
    // last ble_radio_disable() timed out waiting on it — see xSemaphoreTake below
    // with pdMS_TO_TICKS(2000)) so ble_radio_disable() only ever consumes the
    // completion signal for THIS host task instance.
    if (ctx->host_task_done_sem != nullptr) {
        xSemaphoreTake(ctx->host_task_done_sem, 0);
    }
    // Start NimBLE host task (on_sync will fire when ready)
    nimble_port_freertos_init(host_task);
}

void ble_radio_disable(BleCtx* ctx) {
    if (ctx->radio_state.load() == BT_RADIO_STATE_OFF) {
        LOG_W(TAG, "Already off");
        return;
    }

    ctx->radio_state.store(BT_RADIO_STATE_OFF_PENDING);
    // Connections that are being started finish before the host stops
    ble_central_close_admission();
    {
        struct BtEvent e = {};
        e.type = BT_EVENT_RADIO_STATE_CHANGED;
        e.radio_state = BT_RADIO_STATE_OFF_PENDING;
        ble_publish_event(ctx->device, e);
    }

    // Blocking: waits for nimble_port_run() to exit.
    // Do NOT call ble_gap_adv_stop()/disc_cancel() before — if controller is
    // unresponsive they generate more HCI timeouts before the stop takes effect.
    // The HCI gate must stay OPEN here: nimble_port_stop() → ble_hs_stop() sends
    // HCI commands and needs to receive the command-complete events back from the
    // controller. Closing the gate before this point starves NimBLE of those events,
    // causing HCI timeouts and a cascade of resets that crash in ble_hs_timer_sched.
    nimble_port_stop();
    // nimble_port_stop()'s internal semaphore only confirms the stop sentinel event was
    // serviced — not that host_task()'s call to nimble_port_run() has returned. A reset
    // event (e.g. from an independent HCI-ack-wait timeout) can still be running on the
    // host task in that gap. Wait for host_task() to explicitly signal completion before
    // freeing anything NimBLE still references (ble_hs_timer et al in nimble_port_deinit()),
    // otherwise ble_hs_timer_sched() on the host task can dereference a freed callout —
    // see host_task() for the crash this fixes.
    if (ctx->host_task_done_sem != nullptr) {
        if (xSemaphoreTake(ctx->host_task_done_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
            LOG_W(TAG, "host task did not signal completion in time");
        }
    }
    // No NimBLE callback can dispatch to the worker anymore
    ble_central_stop_worker();

#if CONFIG_IDF_TARGET_ESP32S31
    // The giveup event is allocated from the controller's OSAL mempool by ble_npl_event_init()
    // (on S31 struct ble_npl_event wraps btdm_osal_event), so it has to be returned before the
    // controller deinit, which asserts that every mempool element was freed.
    ble_npl_eventq_remove(nimble_port_get_dflt_eventq(), &ctx->giveup_event);
    ble_npl_event_deinit(&ctx->giveup_event);
#endif
#if defined(CONFIG_ESP_HOSTED_ENABLED)
    // Close the gate NOW — after nimble_port_stop() returns the NimBLE host task has
    // exited and nimble_port_deinit() is about to zero npl_funcs. Any HCI packet
    // arriving after this point must not reach ble_transport_alloc_evt().
    ble_hci_gate_set_active(false);
    if (!ble_hci_gate_wait_idle(20)) {
        LOG_W(TAG, "HCI gate drain timed out");
    }
#endif
    enum BtRadioState final_state = BT_RADIO_STATE_OFF;
#if CONFIG_IDF_TARGET_ESP32S31
    esp_err_t host_deinit_result = esp_nimble_deinit();
    if (host_deinit_result != ESP_OK) {
        LOG_E(TAG, "host deinit failed: %s", esp_err_to_name(host_deinit_result));
    }

    // Attempt the controller disable independently: a failed host deinit must not leave the
    // radio enabled while callers believe it is off.
    esp_err_t disable_result = esp_bt_controller_disable();
    if (disable_result != ESP_OK) {
        LOG_E(TAG, "controller disable failed: %s", esp_err_to_name(disable_result));
        // Report the radio as still on so a later off request can retry the disable.
        final_state = BT_RADIO_STATE_ON;
    }
#else
    nimble_port_deinit();
#endif
    free_scan_buffers(ctx);

#if defined(CONFIG_ESP_HOSTED_ENABLED)
    // Symmetric with the enable-side esp_hosted_bt_controller_init/enable() calls.
    if (esp_hosted_bt_controller_disable() != ESP_OK) {
        LOG_W(TAG, "esp_hosted_bt_controller_disable failed");
    }
    if (esp_hosted_bt_controller_deinit(true) != ESP_OK) {
        LOG_W(TAG, "esp_hosted_bt_controller_deinit failed");
    }
#endif

    ctx->spp_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    ctx->spp_active.store(false);
    ctx->midi_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    ctx->midi_active.store(false);
    ctx->hid_active.store(false);
    // No link survives a host restart, so linked state has to be cleared here too.
    ctx->central_active.store(false);
    ctx->conn_count.store(0);
    ctx->name_res_abort.store(false);
    ctx->name_res_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    ctx->link_encrypted.store(false);
    ctx->pending_reset_count.store(0);
    mutex_lock(&ctx->pairing_mutex);
    for (auto& pending : ctx->pending_pairings) {
        pending.conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    mutex_unlock(&ctx->pairing_mutex);
    current_hid_profile    = BleHidProfile::None;
    active_hid_rpt_map     = nullptr;
    active_hid_rpt_map_len = 0;

    // Clear hid_conn_handle in the child device driver data if still alive.
    ble_hid_set_conn_handle(ctx->hid_device_child, BLE_HS_CONN_HANDLE_NONE);

    if (ctx->midi_keepalive_timer != nullptr) {
        esp_timer_stop(ctx->midi_keepalive_timer);
        esp_timer_delete(ctx->midi_keepalive_timer);
        ctx->midi_keepalive_timer = nullptr;
    }
    if (ctx->adv_restart_timer != nullptr) {
        esp_timer_stop(ctx->adv_restart_timer);
        esp_timer_delete(ctx->adv_restart_timer);
        ctx->adv_restart_timer = nullptr;
    }

    ctx->radio_state.store(final_state);
    {
        struct BtEvent e = {};
        e.type = BT_EVENT_RADIO_STATE_CHANGED;
        e.radio_state = final_state;
        ble_publish_event(ctx->device, e);
    }
}

#endif // CONFIG_BT_NIMBLE_ENABLED
