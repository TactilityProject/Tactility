#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>
#include <bluetooth/esp32_ble_central.h>

#include <tactility/device.h>
#include <tactility/driver.h>

#include <host/ble_att.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <host/ble_hs_id.h>
#include <host/ble_sm.h>
#include <host/ble_store.h>
#include <host/ble_uuid.h>
#include <host/util/util.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>
#include <store/config/ble_store_config.h>

#include <atomic>
#include <cstring>

constexpr auto* TAG = "esp32_ble";
#include <tactility/Memory.hpp>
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

// ---- Context accessor ----
// Returns the BleCtx for any BLE device (root or child).
// If device is the root BLE device (BLUETOOTH_TYPE) its driver_data IS the BleCtx.
// If device is a child BLE device its parent is the root BLE device.
// We must NOT use device_get_parent blindly: the DTS root node is the parent of ble0,
// so device_get_parent(ble0) returns a non-null node whose driver_data is not BleCtx.

BleCtx* ble_get_ctx(struct Device* device) {
    if (device_get_type(device) == &BLUETOOTH_TYPE) {
        return (BleCtx*)device_get_driver_data(device);
    }
    struct Device* parent = device_get_parent(device);
    return parent ? (BleCtx*)device_get_driver_data(parent) : nullptr;
}

// ---- General field accessor implementations ----

BtRadioState ble_get_radio_state(struct Device* device) {
    return ble_get_ctx(device)->radio_state.load();
}

bool ble_central_is_active(struct Device* device) {
    return ble_get_ctx(device)->central_active.load();
}
bool ble_get_scan_active(struct Device* device) {
    return ble_get_ctx(device)->scan_active.load();
}
void ble_set_scan_active(struct Device* device, bool v) {
    ble_get_ctx(device)->scan_active.store(v);
}

// ---- Event publishing ----

void ble_publish_event(struct Device* device, struct BtEvent event) {
    BleCtx* ctx = ble_get_ctx(device);
    if (!ctx) return;
    mutex_lock(&ctx->subscriptionsMutex);
    for (BtEventSubscription* sub = ctx->subscriptions; sub != nullptr; sub = sub->internal.next) {
        bluetooth_event_queue(sub, &event);
    }
    mutex_unlock(&ctx->subscriptionsMutex);
}

// ---- GAP connection event handler ----

int ble_gap_event_handler(struct ble_gap_event* event, void* arg) {
    struct Device* device = (struct Device*)arg;
    BleCtx* ctx = ble_get_ctx(device);

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                ctx->conn_count.fetch_add(1);
                // Claim inbound links for HID immediately, so a stop can also terminate a
                // discovery-only link that has no subscription yet. Only an inbound link can be
                // HID here, and never while SPP or MIDI own the advertisement.
                if (ctx->hid_active.load() && !ctx->spp_active.load() && !ctx->midi_active.load() &&
                    ble_hid_get_conn_handle(ctx->hid_device_child) == BLE_HS_CONN_HANDLE_NONE) {
                    struct ble_gap_conn_desc desc = {};
                    if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0 &&
                        desc.role == BLE_GAP_ROLE_SLAVE) {
                        ble_hid_set_conn_handle(ctx->hid_device_child, event->connect.conn_handle);
                    }
                }
                LOG_I(TAG, "Connected (handle=%u hid_active=%d hid_conn=%u)",
                         event->connect.conn_handle,
                         (int)ctx->hid_active.load(),
                         (unsigned)ble_hid_get_conn_handle(ctx->hid_device_child));
                // Do NOT call ble_gap_security_initiate() here.
                // Windows BLE MIDI initiates encryption itself; calling here creates a race
                // with REPEAT_PAIRING+RETRY → two concurrent SM procedures → disconnect.
                // On esp_hosted, ENC_CHANGE can arrive BEFORE CONNECT, so re-initiating
                // on an already-encrypted link triggers unwanted re-pairing.
            } else {
                LOG_W(TAG, "Connection failed (status=%d)", event->connect.status);
                // Delay restart so NimBLE can clean up SMP/connection state before peer retries.
                ble_schedule_adv_restart(device, 500'000);
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT: {
            LOG_I(TAG, "Disconnected (reason=%d)", event->disconnect.reason);
            if (ctx->conn_count.load() > 0) ctx->conn_count.fetch_sub(1);
            uint16_t hdl = event->disconnect.conn.conn_handle;
            ble_pairing_forget(device, hdl);
            bool was_spp  = (ctx->spp_conn_handle.load()  == hdl);
            bool was_midi = (ctx->midi_conn_handle.load() == hdl);
            bool was_hid  = (ble_hid_get_conn_handle(ctx->hid_device_child) == hdl);
            if (was_spp)  ctx->spp_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
            if (was_midi) { ctx->midi_conn_handle.store(BLE_HS_CONN_HANDLE_NONE); ctx->midi_use_indicate.store(false); }
            if (was_hid)  ble_hid_set_conn_handle(ctx->hid_device_child, BLE_HS_CONN_HANDLE_NONE);
            ctx->link_encrypted.store(false);
            // If HID was stopped while connected, switch profile to None now that the
            // connection is gone. ble_gatts_mutable() is true here (no active connection,
            // advertising stopped by hid_device_stop), so switch_profile is safe.
            // Skip during shutdown — ble_gatts_reset() is unsafe while nimble_port_stop() runs.
            if (was_hid && !ctx->hid_active.load() && current_hid_profile != BleHidProfile::None &&
                ctx->radio_state.load() != BT_RADIO_STATE_OFF_PENDING) {
                // With a peripheral connected the GATT can't change, and the HID services stay until the next start
                if (!ble_central_is_active(device) && !ble_hid_switch_profile(ctx->hid_device_child, BleHidProfile::None)) {
                    LOG_E(TAG, "disconnect: switch to None failed — GATT state inconsistent");
                }
            }
            // Restart advertising whenever a service is active without a live connection.
            // Covers both normal disconnect and Windows discovery-only connections.
            // Skip if the radio is going OFF_PENDING — nimble_port_stop() is in progress
            // and calling ble_gap_adv_start() from within the NimBLE host task while the
            // controller is shutting down would block the host task and hang nimble_port_stop().
            if (ctx->radio_state.load() != BT_RADIO_STATE_OFF_PENDING) {
                uint16_t hid_conn_now = ble_hid_get_conn_handle(ctx->hid_device_child);
                if (ctx->midi_active.load() && ctx->midi_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE) {
                    ble_start_advertising(device, &MIDI_SVC_UUID);
                } else if (ctx->spp_active.load() && ctx->spp_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE) {
                    ble_start_advertising(device, &NUS_SVC_UUID);
                } else if (ctx->hid_active.load() && hid_conn_now == BLE_HS_CONN_HANDLE_NONE) {
                    ble_start_advertising_hid(device, hid_appearance);
                }
            }
            break;
        }

        case BLE_GAP_EVENT_SUBSCRIBE:
            LOG_I(TAG, "Subscribe attr=%u cur_notify=%u cur_indicate=%u (nus_tx=%u midi_io=%u)",
                     event->subscribe.attr_handle,
                     (unsigned)event->subscribe.cur_notify,
                     (unsigned)event->subscribe.cur_indicate,
                     nus_tx_handle, midi_io_handle);
            if (event->subscribe.attr_handle != nus_tx_handle &&
                event->subscribe.attr_handle != midi_io_handle &&
                event->subscribe.cur_indicate) {
                // Service Changed subscription — ignore (Windows discovers on its own)
                LOG_I(TAG, "Service Changed subscription (attr=%u) — ignoring",
                         event->subscribe.attr_handle);
            } else if (event->subscribe.attr_handle == nus_tx_handle) {
                if (!ctx->spp_active.load()) {
                    LOG_I(TAG, "SPP CCCD subscribed but spp_active=false — ignoring");
                    break;
                }
                ctx->spp_conn_handle.store(event->subscribe.conn_handle);
                LOG_I(TAG, "SPP client subscribed (nus_tx=%u)", nus_tx_handle);
                // Fire PROFILE_STATE_CHANGED so Tactility bridge can persist the profile
                // off the NimBLE host task (file I/O → stack overflow on nimble_host).
                {
                    struct ble_gap_conn_desc sub_desc = {};
                    if (ble_gap_conn_find(event->subscribe.conn_handle, &sub_desc) == 0) {
                        struct BtEvent e = {};
                        e.type = BT_EVENT_PROFILE_STATE_CHANGED;
                        memcpy(e.profile_state.addr, sub_desc.peer_id_addr.val, 6);
                        e.profile_state.profile = BT_PROFILE_SPP;
                        e.profile_state.state   = BT_PROFILE_STATE_CONNECTED;
                        ble_publish_event(device, e);
                    }
                }
            } else if (event->subscribe.attr_handle == midi_io_handle) {
                if ((event->subscribe.cur_notify || event->subscribe.cur_indicate) && !ctx->midi_active.load()) {
                    LOG_I(TAG, "MIDI CCCD subscribed but midi_active=false — ignoring");
                    break;
                }
                if (event->subscribe.cur_notify || event->subscribe.cur_indicate) {
                    ctx->midi_conn_handle.store(event->subscribe.conn_handle);
                    ctx->midi_use_indicate.store(event->subscribe.cur_indicate != 0);
                    LOG_I(TAG, "MIDI client subscribed (midi_io=%u indicate=%d)",
                             midi_io_handle, (int)ctx->midi_use_indicate.load());
                    // Fire PROFILE_STATE_CHANGED so Tactility bridge persists the profile.
                    {
                        struct ble_gap_conn_desc sub_desc = {};
                        if (ble_gap_conn_find(event->subscribe.conn_handle, &sub_desc) == 0) {
                            struct BtEvent e = {};
                            e.type = BT_EVENT_PROFILE_STATE_CHANGED;
                            memcpy(e.profile_state.addr, sub_desc.peer_id_addr.val, 6);
                            e.profile_state.profile = BT_PROFILE_MIDI;
                            e.profile_state.state   = BT_PROFILE_STATE_CONNECTED;
                            ble_publish_event(device, e);
                        }
                    }
                    // Send MIDI Active Sensing immediately after subscription.
                    static const uint8_t active_sensing_pkt[3] = { 0x80, 0x80, 0xFE };
                    struct os_mbuf* as_om = ble_hs_mbuf_from_flat(active_sensing_pkt, 3);
                    if (as_om != nullptr) {
                        int as_rc = ctx->midi_use_indicate.load()
                            ? ble_gatts_indicate_custom(ctx->midi_conn_handle.load(), midi_io_handle, as_om)
                            : ble_gatts_notify_custom(ctx->midi_conn_handle.load(), midi_io_handle, as_om);
                        LOG_I(TAG, "Active Sensing (subscribe) rc=%d", as_rc);
                    }
                } else {
                    ctx->midi_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
                    ctx->midi_use_indicate.store(false);
                    LOG_I(TAG, "MIDI client unsubscribed");
                }
            } else if (event->subscribe.cur_notify &&
                       (event->subscribe.attr_handle == hid_kb_input_handle ||
                        event->subscribe.attr_handle == hid_consumer_input_handle ||
                        event->subscribe.attr_handle == hid_mouse_input_handle ||
                        event->subscribe.attr_handle == hid_gamepad_input_handle)) {
                const char* rpt_name =
                    (event->subscribe.attr_handle == hid_kb_input_handle)       ? "keyboard" :
                    (event->subscribe.attr_handle == hid_consumer_input_handle)  ? "consumer" :
                    (event->subscribe.attr_handle == hid_mouse_input_handle)     ? "mouse"    :
                    (event->subscribe.attr_handle == hid_gamepad_input_handle)   ? "gamepad"  : "unknown";
                if (!ctx->hid_active.load()) {
                    LOG_I(TAG, "HID CCCD subscribed (%s) but hid_active=false — ignoring", rpt_name);
                    break;
                }
                LOG_I(TAG, "HID CCCD subscribed: %s (attr=%u conn=%u)",
                         rpt_name, event->subscribe.attr_handle, event->subscribe.conn_handle);
                if (ble_hid_get_conn_handle(ctx->hid_device_child) == BLE_HS_CONN_HANDLE_NONE) {
                    ble_hid_set_conn_handle(ctx->hid_device_child, event->subscribe.conn_handle);
                }
            }
            break;

        case BLE_GAP_EVENT_MTU:
            LOG_I(TAG, "MTU updated (conn=%u mtu=%u)",
                     event->mtu.conn_handle, event->mtu.value);
            break;

        case BLE_GAP_EVENT_CONN_UPDATE: {
            struct ble_gap_conn_desc desc = {};
            if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
                LOG_I(TAG, "Conn params updated (status=%d itvl=%u latency=%u timeout=%u)",
                         event->conn_update.status, desc.conn_itvl,
                         desc.conn_latency, desc.supervision_timeout);
            }
            break;
        }

        case BLE_GAP_EVENT_CONN_UPDATE_REQ:
            *event->conn_update_req.self_params = *event->conn_update_req.peer_params;
            return 0;

        case BLE_GAP_EVENT_ENC_CHANGE:
            LOG_I(TAG, "Encryption changed (conn=%u status=%d)",
                     event->enc_change.conn_handle, event->enc_change.status);
            ble_pairing_forget(device, event->enc_change.conn_handle);
            if (event->enc_change.status == 0) {
                ctx->link_encrypted.store(true);
                // For HID device: set hid_conn_handle at encryption time so Phase 2 bonded
                // reconnects are tracked even when BLE_GAP_EVENT_SUBSCRIBE doesn't fire.
                // Windows only writes HID CCCDs in Phase 2; NimBLE may restore them from NVS
                // silently (no SUBSCRIBE event). Without this, hid_conn_handle stays NONE
                // and hid_device_is_connected() returns false for the entire Phase 2 session.
                if (ctx->hid_active.load() &&
                    ble_hid_get_conn_handle(ctx->hid_device_child) == BLE_HS_CONN_HANDLE_NONE) {
                    ble_hid_set_conn_handle(ctx->hid_device_child, event->enc_change.conn_handle);
                    LOG_I(TAG, "HID conn handle set on ENC_CHANGE (conn=%u)",
                             event->enc_change.conn_handle);
                }
                // Fire PAIR_RESULT so Tactility bridge can persist the paired device
                // off the NimBLE host task (file I/O → stack overflow on nimble_host).
                struct ble_gap_conn_desc desc = {};
                if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
                    struct BtEvent e = {};
                    e.type = BT_EVENT_PAIR_RESULT;
                    memcpy(e.pair_result.addr, desc.peer_id_addr.val, 6);
                    e.pair_result.result  = BT_PAIR_RESULT_SUCCESS;
                    e.pair_result.profile = ctx->midi_active.load() ? BT_PROFILE_MIDI
                                          : ctx->spp_active.load()  ? BT_PROFILE_SPP
                                          : ctx->hid_active.load()  ? BT_PROFILE_HID_DEVICE
                                                                     : BT_PROFILE_CENTRAL;
                    ble_publish_event(device, e);
                }
            }
            // Re-send Active Sensing now that the link is encrypted.
            if (event->enc_change.status == 0 &&
                ctx->midi_conn_handle.load() == event->enc_change.conn_handle) {
                static const uint8_t as_pkt[3] = { 0x80, 0x80, 0xFE };
                struct os_mbuf* om = ble_hs_mbuf_from_flat(as_pkt, 3);
                if (om != nullptr) {
                    int rc = ctx->midi_use_indicate.load()
                        ? ble_gatts_indicate_custom(ctx->midi_conn_handle.load(), midi_io_handle, om)
                        : ble_gatts_notify_custom(ctx->midi_conn_handle.load(), midi_io_handle, om);
                    LOG_I(TAG, "Active Sensing (post-enc) rc=%d", rc);
                }
            }
            break;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            ble_pairing_on_passkey_action(device, event);
            break;

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            LOG_I(TAG, "Repeat pairing (conn=%u encrypted=%d)",
                     event->repeat_pairing.conn_handle, (int)ctx->link_encrypted.load());
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
                if (!ctx->link_encrypted.load()) {
                    // Fire BOND_LOST so Tactility bridge removes the stored device record.
                    struct BtEvent e = {};
                    e.type = BT_EVENT_PAIR_RESULT;
                    memcpy(e.pair_result.addr, desc.peer_id_addr.val, 6);
                    e.pair_result.result = BT_PAIR_RESULT_BOND_LOST;
                    ble_publish_event(device, e);
                }
            }
            // If already encrypted, IGNORE so the current session continues.
            // RETRY would start a 30-second SMP timer that always expires (peer won't
            // respond to a new Pair Request on an encrypted link) → forced disconnect.
            if (ctx->link_encrypted.load()) {
                LOG_I(TAG, "Repeat pairing: link encrypted — ignoring");
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        default:
            break;
    }
    return 0;
}

// ---- BluetoothApi implementations ----

static error_t api_get_radio_state(struct Device* device, enum BtRadioState* state) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx || !state) return ERROR_INVALID_ARGUMENT;
    *state = ctx->radio_state.load();
    return ERROR_NONE;
}

static error_t api_set_radio_enabled(struct Device* device, bool enabled) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx) return ERROR_INVALID_STATE;
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    if (enabled) {
        ble_radio_enable(ctx);
    } else {
        ble_radio_disable(ctx);
    }
    xSemaphoreGive(ctx->radio_mutex);
    return ERROR_NONE;
}

static error_t api_scan_start(struct Device* device) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx) return ERROR_INVALID_STATE;

    if (ctx->radio_state.load() != BT_RADIO_STATE_ON) {
        LOG_W(TAG, "scan_start: radio not on");
        return ERROR_INVALID_STATE;
    }
    if (ctx->scan_active.load()) {
        LOG_W(TAG, "scan_start: already scanning");
        return ERROR_INVALID_STATE;
    }

    // Discovery can't run while a connection is being made
    ble_central_cancel_connect_any(false);
    ble_scan_clear_results(device);

    struct ble_gap_disc_params disc_params = {};
    disc_params.passive         = 0;
    disc_params.filter_duplicates = 1;

    // Central role always scans from the public address. The identity address is the peripheral
    // identity, using it here would invalidate bonds with peers we act as a host for.
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, 5000, &disc_params, ble_gap_disc_event_handler, device);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_E(TAG, "ble_gap_disc failed (rc=%d)", rc);
        return ERROR_UNDEFINED;
    }

    ctx->scan_active.store(true);
    {
        struct BtEvent e = {};
        e.type = BT_EVENT_SCAN_STARTED;
        ble_publish_event(device, e);
    }
    return ERROR_NONE;
}

static error_t api_scan_stop(struct Device* device) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx) return ERROR_INVALID_STATE;
    ble_gap_disc_cancel();
    ctx->scan_active.store(false);
    struct BtEvent e = {};
    e.type = BT_EVENT_SCAN_FINISHED;
    ble_publish_event(device, e);
    return ERROR_NONE;
}

static bool api_is_scanning(struct Device* device) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    return ctx != nullptr && ctx->scan_active.load();
}

static bool api_is_peripheral_active(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    return ctx != nullptr &&
           (ctx->hid_active.load() || ctx->spp_active.load() || ctx->midi_active.load());
}

static error_t api_pair(struct Device* /*device*/, const BtAddr /*addr*/) {
    // Pairing handled automatically by NimBLE SM during connection.
    // ENC_CHANGE fires when encryption is established (PAIR_RESULT event).
    return ERROR_NONE;
}

static error_t api_unpair(struct Device* device, const BtAddr addr) {
    // Remove from NimBLE bond store. Settings file removal is handled by
    // the Tactility bluetooth::unpair() wrapper which calls settings::remove().
    ble_addr_t ble_addr = {};
    ble_addr.type = BLE_ADDR_PUBLIC;
    memcpy(ble_addr.val, addr, BT_ADDR_LEN);
    struct Job {
        ble_addr_t addr;
        bool removed;
    } job = { ble_addr, false };
    // Deleting a bond persists the store to NVS
    if (!ble_run_file_operation([](void* context) {
        auto* unpair = static_cast<Job*>(context);
        ble_store_util_delete_peer(&unpair->addr);
        unpair->removed = ble_central_bonds_remove(unpair->addr.val);
    }, &job)) {
        return ERROR_RESOURCE;
    }
    // A central bond that stays would be installed again when the radio turns on
    return job.removed ? ERROR_NONE : ERROR_RESOURCE;
}

static error_t api_get_paired_peers(struct Device* /*device*/, struct BtPeerRecord* /*out*/, size_t* /*count*/) {
    // Paired peer enumeration reads filesystem — handled in Tactility layer.
    return ERROR_NOT_SUPPORTED;
}

static error_t api_host_connect(struct Device* device, const BtAddr addr) {
    return ble_central_connect(device, addr);
}

static error_t api_host_disconnect(struct Device* /*device*/, const BtAddr addr) {
    return ble_central_disconnect(addr);
}

static error_t api_get_connected_peers(struct Device* /*device*/, BtAddr* out, size_t* count) {
    return ble_central_get_connected_peers(out, count);
}

static error_t api_host_connect_any(struct Device* device, const BtAddr* addrs, size_t count) {
    return ble_central_connect_any(device, addrs, count);
}

static error_t api_pair_respond(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey) {
    return ble_pairing_respond(device, addr, accept, passkey);
}

static error_t api_set_pair_agent(struct Device* device, bool registered) {
    return ble_pairing_set_agent(device, registered);
}

static error_t api_event_subscribe(struct Device* device, BtEventSubscription* sub, TaskEventGroup* event_group) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx || !sub || !event_group) return ERROR_INVALID_ARGUMENT;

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

static error_t api_event_unsubscribe(struct Device* device, BtEventSubscription* sub) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx || !sub) return ERROR_INVALID_ARGUMENT;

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

static error_t api_set_device_name(struct Device* device, const char* name) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx || !name) return ERROR_INVALID_ARGUMENT;
    if (strlen(name) > BLE_DEVICE_NAME_MAX) return ERROR_INVALID_ARGUMENT;
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    strncpy(ctx->device_name, name, BLE_DEVICE_NAME_MAX);
    ctx->device_name[BLE_DEVICE_NAME_MAX] = '\0';
    if (ctx->radio_state.load() == BT_RADIO_STATE_ON) {
        // A rename does not change the running session's address or bonds. Those follow at the
        // next profile start if the radio is idle, or at the next radio cycle.
        const char* pending_identity = (ctx->identity[0] != '\0') ? ctx->identity : ctx->device_name;
        if (ctx->identity_hash != ble_identity_hash(pending_identity)) {
            LOG_I(TAG, "Device name is now '%s'; identity '%s' applies from the next profile "
                "start or radio cycle", ctx->device_name, ctx->identity_resolved);
        }
        ble_svc_gap_device_name_set(ctx->device_name);
        // Restart advertising so the new name is broadcast immediately.
        // ble_schedule_adv_restart checks active profiles; no-op if nothing is advertising.
        ble_schedule_adv_restart(device, 0);
    }
    xSemaphoreGive(ctx->radio_mutex);
    return ERROR_NONE;
}

static error_t api_get_device_name(struct Device* device, char* buf, size_t buf_len) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx || !buf || buf_len == 0) return ERROR_INVALID_ARGUMENT;
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    strncpy(buf, ctx->device_name, buf_len - 1);
    buf[buf_len - 1] = '\0';
    xSemaphoreGive(ctx->radio_mutex);
    return ERROR_NONE;
}

static error_t api_set_identity(struct Device* device, const char* identity) {
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx == nullptr) return ERROR_INVALID_ARGUMENT;
    if (identity != nullptr && strlen(identity) > BLE_IDENTITY_MAX) {
        return ERROR_INVALID_ARGUMENT;
    }

    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    // Address and bond set can only change with nothing connected. A mid-session change is
    // pending until the next profile start or radio cycle.
    if (identity == nullptr || identity[0] == '\0') {
        ctx->identity[0] = '\0';
    } else {
        strncpy(ctx->identity, identity, BLE_IDENTITY_MAX);
        ctx->identity[BLE_IDENTITY_MAX] = '\0';
    }
    xSemaphoreGive(ctx->radio_mutex);
    return ERROR_NONE;
}

static error_t api_get_identity(struct Device* device, char* buf, size_t buf_len) {
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx == nullptr || buf == nullptr || buf_len == 0) return ERROR_INVALID_ARGUMENT;
    xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
    // While the radio is up, report the identity the running session resolved.
    const char* identity = (ctx->radio_state.load() != BT_RADIO_STATE_OFF &&
                            ctx->identity_resolved[0] != '\0')
        ? ctx->identity_resolved
        : ((ctx->identity[0] != '\0') ? ctx->identity : ctx->device_name);
    strncpy(buf, identity, buf_len - 1);
    buf[buf_len - 1] = '\0';
    xSemaphoreGive(ctx->radio_mutex);
    return ERROR_NONE;
}

// ---- BluetoothApi struct ----

const BluetoothApi nimble_bluetooth_api = {
    .get_radio_state        = api_get_radio_state,
    .set_radio_enabled      = api_set_radio_enabled,
    .scan_start             = api_scan_start,
    .scan_stop              = api_scan_stop,
    .is_scanning            = api_is_scanning,
    .is_peripheral_active   = api_is_peripheral_active,
    .pair                   = api_pair,
    .unpair                 = api_unpair,
    .get_paired_peers       = api_get_paired_peers,
    .host_connect           = api_host_connect,
    .host_disconnect        = api_host_disconnect,
    .event_subscribe        = api_event_subscribe,
    .event_unsubscribe      = api_event_unsubscribe,
    .set_device_name        = api_set_device_name,
    .get_device_name        = api_get_device_name,
    .set_identity           = api_set_identity,
    .get_identity           = api_get_identity,
    .host_connect_any       = api_host_connect_any,
    .pair_respond           = api_pair_respond,
    .set_pair_agent         = api_set_pair_agent,
    .get_connected_peers    = api_get_connected_peers,
};

// ---- Driver definitions ----
// Child driver structs (esp32_ble_serial_driver, esp32_ble_midi_driver,
// esp32_ble_hid_device_driver) are defined in their respective sub-module files
// and declared extern in esp32_ble_internal.h.

// ---- Driver lifecycle ----

static void create_child_device(struct Device* parent, const char* name,
                                Driver* drv, struct Device*& out) {
    out = new Device { .address = 0, .name = name, .config = nullptr, .parent = nullptr, .flags = 0, .internal = nullptr };
    device_construct(out);
    device_set_parent(out, parent);
    device_set_driver(out, drv);
    device_add(out);
    device_start(out);
}

/** Continues from the step where a previous attempt failed */
static error_t destroy_child_device(struct Device*& child) {
    if (child == nullptr) return ERROR_NONE;
    const error_t error = device_stop_remove_destruct(child);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to destroy %s: %s", child->name, error_to_string(error));
        return error;
    }
    delete child;
    child = nullptr;
    return ERROR_NONE;
}

static error_t esp32_ble_stop_device(struct Device* device);

static error_t esp32_ble_start_device(struct Device* device) {
    BleCtx* ctx = tt::newObject<BleCtx>();
    if (ctx == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    ctx->radio_mutex = xSemaphoreCreateMutex();
    ctx->gap_mutex = xSemaphoreCreateMutex();
    mutex_construct(&ctx->subscriptionsMutex);
    ctx->subscriptions = nullptr;
    mutex_construct(&ctx->pairing_mutex);
    for (auto& pending : ctx->pending_pairings) {
        pending.conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    ctx->pair_agents.store(0);
    ctx->radio_state.store(BT_RADIO_STATE_OFF);
    ctx->scan_active.store(false);
    ctx->central_active.store(false);
    ctx->spp_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    ctx->spp_active.store(false);
    ctx->midi_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
    ctx->midi_active.store(false);
    ctx->midi_use_indicate.store(false);
    ctx->hid_active.store(false);
    ctx->link_encrypted.store(false);
    ctx->conn_count.store(0);
    ctx->pending_reset_count.store(0);
    ctx->midi_keepalive_timer = nullptr;
    ctx->adv_restart_timer    = nullptr;
    ctx->disable_timer        = nullptr;
    // Device name: prefer the Kconfig-supplied TT_DEVICE_NAME, fall back to "Tactility"
    const char* cfg_name = CONFIG_TT_DEVICE_NAME;
    if (cfg_name == nullptr || cfg_name[0] == '\0') cfg_name = "Tactility";
    strncpy(ctx->device_name, cfg_name, BLE_DEVICE_NAME_MAX);
    ctx->device_name[BLE_DEVICE_NAME_MAX] = '\0';
    // No explicit identity yet: ble_radio_enable() falls back to device_name.
    ctx->identity[0]          = '\0';
    ctx->identity_hash        = 0;
    ctx->own_addr_type.store(BLE_OWN_ADDR_PUBLIC);
    ctx->device               = device;
    ctx->serial_child         = nullptr;
    ctx->midi_child           = nullptr;
    ctx->hid_device_child     = nullptr;
    ctx->scan_mutex           = xSemaphoreCreateMutex();
    ctx->scan_results         = nullptr;
    ctx->scan_addrs           = nullptr;
    ctx->scan_count           = 0;
    ctx->host_task_done_sem   = xSemaphoreCreateBinary();
    if (ctx->host_task_done_sem == nullptr) {
        LOG_E(TAG, "start_device: host_task_done_sem create failed");
    }

    // Create the disable timer used to dispatch dispatchDisable off the NimBLE host task.
    esp_timer_create_args_t disable_args = {};
    disable_args.callback        = ble_radio_disable_timer_callback;
    disable_args.arg             = ctx;
    disable_args.dispatch_method = ESP_TIMER_TASK;
    disable_args.name            = "ble_disable";
    int rc = esp_timer_create(&disable_args, &ctx->disable_timer);
    if (rc != ESP_OK) {
        LOG_E(TAG, "start_device: disable timer create failed (rc=%d)", rc);
    }

    device_set_driver_data(device, ctx);
    ble_radio_attach(ctx);

    const error_t central_error = ble_central_init(device);
    if (central_error != ERROR_NONE) {
        esp32_ble_stop_device(device);
        return central_error;
    }

    // Create child devices for the serial, MIDI and HID device profiles.
    // device_start() on each child will invoke start_device (for serial/midi)
    // which initialises their driver data (BleSppCtx / BleMidiCtx).
    create_child_device(device, "ble_serial",     &esp32_ble_serial_driver,     ctx->serial_child);
    create_child_device(device, "ble_midi",       &esp32_ble_midi_driver,       ctx->midi_child);
    create_child_device(device, "ble_hid_device", &esp32_ble_hid_device_driver, ctx->hid_device_child);

    return ERROR_NONE;
}

static error_t esp32_ble_stop_device(struct Device* device) {
    BleCtx* ctx = (BleCtx*)device_get_driver_data(device);
    if (!ctx) return ERROR_NONE;

    // Destroy child devices before stopping the radio and freeing the context.
    // device_stop() on each child will invoke stop_device (for serial/midi/hid)
    // which frees their driver data.
    for (auto* child : { &ctx->hid_device_child, &ctx->midi_child, &ctx->serial_child }) {
        const error_t error = destroy_child_device(*child);
        if (error != ERROR_NONE) return error;
    }

    if (ctx->radio_state.load() != BT_RADIO_STATE_OFF) {
        xSemaphoreTake(ctx->radio_mutex, portMAX_DELAY);
        ble_radio_disable(ctx);
        xSemaphoreGive(ctx->radio_mutex);
    }
    // After the host stopped, as its callbacks use the central state
    ble_central_deinit();

    if (ctx->scan_mutex != nullptr) {
        vSemaphoreDelete(ctx->scan_mutex);
        ctx->scan_mutex = nullptr;
    }

    if (ctx->host_task_done_sem != nullptr) {
        vSemaphoreDelete(ctx->host_task_done_sem);
        ctx->host_task_done_sem = nullptr;
    }

    if (ctx->disable_timer != nullptr) {
        esp_timer_stop(ctx->disable_timer);
        esp_timer_delete(ctx->disable_timer);
        ctx->disable_timer = nullptr;
    }

    if (ctx->gap_mutex != nullptr) {
        vSemaphoreDelete(ctx->gap_mutex);
        ctx->gap_mutex = nullptr;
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
    mutex_destruct(&ctx->subscriptionsMutex);
    mutex_destruct(&ctx->pairing_mutex);

    ble_radio_attach(nullptr);
    device_set_driver_data(device, nullptr);
    tt::deleteObject(ctx);
    return ERROR_NONE;
}

// ---- Driver registration ----

Driver esp32_bluetooth_driver = {
    .name         = "esp32_bluetooth",
    .compatible   = (const char*[]) { "espressif,esp32-ble", nullptr },
    .start_device = esp32_ble_start_device,
    .stop_device  = esp32_ble_stop_device,
    .probe = nullptr,
    .api          = &nimble_bluetooth_api,
    .device_type  = &BLUETOOTH_TYPE,
    .internal     = nullptr,
};

#endif // CONFIG_BT_NIMBLE_ENABLED
