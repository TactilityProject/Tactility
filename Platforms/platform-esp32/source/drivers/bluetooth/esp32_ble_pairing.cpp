// SPDX-License-Identifier: Apache-2.0
#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>

#include <host/ble_sm.h>

#include <esp_random.h>

#include <cstring>

constexpr auto* TAG = "esp32_ble_pairing";

constexpr uint32_t PASSKEY_LIMIT = 1000000;

void ble_pairing_apply_io_capabilities(struct Device* device) {
    // Read when a pairing starts. Without an agent nobody can show or enter a passkey.
    ble_hs_cfg.sm_io_cap = ble_get_ctx(device)->pair_agents.load() > 0 ? BLE_SM_IO_CAP_KEYBOARD_DISP : BLE_SM_IO_CAP_NO_IO;
}

static void publishRequest(struct Device* device, const BtAddr addr, BtPairAction action, uint32_t passkey) {
    BtEvent event = {};
    event.type = BT_EVENT_PAIR_REQUEST;
    memcpy(event.pair_request.addr, addr, BT_ADDR_LEN);
    event.pair_request.action = action;
    event.pair_request.passkey = passkey;
    ble_publish_event(device, event);
}

/** Call with pairing_mutex held */
static BlePendingPairing* findPending(BleCtx* ctx, uint16_t conn_handle) {
    for (auto& pending : ctx->pending_pairings) {
        if (pending.conn_handle == conn_handle) {
            return &pending;
        }
    }
    return nullptr;
}

void ble_pairing_on_passkey_action(struct Device* device, const struct ble_gap_event* event) {
    BleCtx* ctx = ble_get_ctx(device);
    const uint16_t conn_handle = event->passkey.conn_handle;
    const uint8_t action = event->passkey.params.action;
    LOG_I(TAG, "Passkey action %u (conn=%u)", action, conn_handle);

    ble_sm_io io = {};
    io.action = action;
    if (action == BLE_SM_IOACT_NONE) {
        ble_sm_inject_io(conn_handle, &io);
        return;
    }

    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) != 0) {
        return;
    }
    BtAddr addr;
    memcpy(addr, desc.peer_id_addr.val, BT_ADDR_LEN);

    switch (action) {
        case BLE_SM_IOACT_DISP:
            io.passkey = esp_random() % PASSKEY_LIMIT;
            if (ble_sm_inject_io(conn_handle, &io) == 0) {
                publishRequest(device, addr, BT_PAIR_ACTION_DISPLAY_PASSKEY, io.passkey);
            }
            break;

        case BLE_SM_IOACT_NUMCMP:
        case BLE_SM_IOACT_INPUT: {
            mutex_lock(&ctx->pairing_mutex);
            BlePendingPairing* pending = findPending(ctx, conn_handle);
            if (pending == nullptr) {
                pending = findPending(ctx, BLE_HS_CONN_HANDLE_NONE);
            }
            if (pending != nullptr) {
                pending->conn_handle = conn_handle;
                memcpy(pending->addr, addr, BT_ADDR_LEN);
                pending->action = action;
            }
            mutex_unlock(&ctx->pairing_mutex);
            if (pending == nullptr) {
                LOG_W(TAG, "Too many pairings at once");
                return;
            }
            if (action == BLE_SM_IOACT_NUMCMP) {
                publishRequest(device, addr, BT_PAIR_ACTION_CONFIRM_PASSKEY, event->passkey.params.numcmp);
            } else {
                publishRequest(device, addr, BT_PAIR_ACTION_ENTER_PASSKEY, 0);
            }
            break;
        }

        default:
            LOG_W(TAG, "Passkey action %u not supported", action);
            break;
    }
}

void ble_pairing_forget(struct Device* device, uint16_t conn_handle) {
    BleCtx* ctx = ble_get_ctx(device);
    mutex_lock(&ctx->pairing_mutex);
    if (BlePendingPairing* pending = findPending(ctx, conn_handle)) {
        pending->conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    mutex_unlock(&ctx->pairing_mutex);
}

error_t ble_pairing_respond(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey) {
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx->radio_state.load() != BT_RADIO_STATE_ON) {
        return ERROR_INVALID_STATE;
    }
    mutex_lock(&ctx->pairing_mutex);
    BlePendingPairing* pending = nullptr;
    for (auto& candidate : ctx->pending_pairings) {
        if (candidate.conn_handle != BLE_HS_CONN_HANDLE_NONE && memcmp(candidate.addr, addr, BT_ADDR_LEN) == 0) {
            pending = &candidate;
            break;
        }
    }
    if (pending == nullptr) {
        mutex_unlock(&ctx->pairing_mutex);
        return ERROR_NOT_FOUND;
    }
    // The request stays pending, so a wrong passkey can be entered again
    if (pending->action == BLE_SM_IOACT_INPUT && accept && passkey >= PASSKEY_LIMIT) {
        mutex_unlock(&ctx->pairing_mutex);
        return ERROR_INVALID_ARGUMENT;
    }
    const BlePendingPairing found = *pending;

    if (found.action == BLE_SM_IOACT_INPUT && !accept) {
        // A passkey entry can't be declined, so the pairing ends with the link
        const int rc = ble_gap_terminate(found.conn_handle, BLE_ERR_AUTH_FAIL);
        if (rc != 0 && rc != BLE_HS_ENOTCONN) {
            mutex_unlock(&ctx->pairing_mutex);
            return ERROR_RESOURCE;
        }
        pending->conn_handle = BLE_HS_CONN_HANDLE_NONE;
        mutex_unlock(&ctx->pairing_mutex);
        return ERROR_NONE;
    }
    pending->conn_handle = BLE_HS_CONN_HANDLE_NONE;
    mutex_unlock(&ctx->pairing_mutex);

    ble_sm_io io = {};
    io.action = found.action;
    if (found.action == BLE_SM_IOACT_NUMCMP) {
        io.numcmp_accept = accept ? 1 : 0;
    } else {
        io.passkey = passkey;
    }
    return ble_sm_inject_io(found.conn_handle, &io) == 0 ? ERROR_NONE : ERROR_INVALID_STATE;
}

error_t ble_pairing_set_agent(struct Device* device, bool registered) {
    BleCtx* ctx = ble_get_ctx(device);
    if (registered) {
        ctx->pair_agents.fetch_add(1);
    } else if (ctx->pair_agents.fetch_sub(1) <= 0) {
        ctx->pair_agents.store(0);
        return ERROR_INVALID_STATE;
    }
    ble_pairing_apply_io_capabilities(device);
    return ERROR_NONE;
}

#endif // CONFIG_BT_NIMBLE_ENABLED
