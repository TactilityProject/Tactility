// SPDX-License-Identifier: Apache-2.0
#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>

#include <host/ble_gap.h>
#include <services/gap/ble_svc_gap.h>

#include <cstring>

constexpr auto* TAG = "esp32_ble_adv";
#include <tactility/log.h>

// ---- Advertising restart helper ----

static void adv_restart_callback(void* arg) {
    struct Device* device = (struct Device*)arg;
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx->radio_state.load() != BT_RADIO_STATE_ON) return;

    // gap_mutex (not radio_mutex - this can run on the host task and must never wait on a mutex
    // disable can hold across nimble_port_stop()) serializes this against hid/spp/midi_device_
    // start()/_stop(), which touch the same GAP/GATT state from another task.
    xSemaphoreTake(ctx->gap_mutex, portMAX_DELAY);
    uint16_t hid_conn = ble_hid_get_conn_handle(ctx->hid_device_child);
    if (ctx->midi_active.load() && ctx->midi_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE) {
        ble_start_advertising(device, &MIDI_SVC_UUID);
    } else if (ctx->spp_active.load() && ctx->spp_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE) {
        ble_start_advertising(device, &NUS_SVC_UUID);
    } else if (ctx->hid_active.load() && hid_conn == BLE_HS_CONN_HANDLE_NONE) {
        ble_start_advertising_hid(device, hid_appearance);
    }
    // No active profile: stay silent. A profile-less advertisement would carry the last
    // identity, so a bonded host would reconnect to a device with no app behind it.
    xSemaphoreGive(ctx->gap_mutex);
}

void ble_schedule_adv_restart(struct Device* device, uint64_t delay_us) {
    BleCtx* ctx = ble_get_ctx(device);
    if (delay_us == 0) {
        adv_restart_callback(device);
        return;
    }
    if (ctx->adv_restart_timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback        = adv_restart_callback;
        args.arg             = device;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name            = "ble_adv_restart";
        int rc = esp_timer_create(&args, &ctx->adv_restart_timer);
        if (rc != ESP_OK) {
            LOG_E(TAG, "adv_restart timer create failed (rc=%d)", rc);
            return;
        }
    }
    esp_timer_stop(ctx->adv_restart_timer);
    int rc = esp_timer_start_once(ctx->adv_restart_timer, delay_us);
    if (rc != ESP_OK) {
        LOG_E(TAG, "adv_restart timer start failed (rc=%d)", rc);
    }
}

// ---- Advertising helpers ----

// Address type advertising runs with: the identity's static random address once on_sync()
// installed it, else the controller's public address.
static uint8_t advertising_addr_type(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    return (ctx != nullptr) ? ctx->own_addr_type.load() : BLE_OWN_ADDR_PUBLIC;
}

// One scan response holds a single name field: 31-byte payload minus the length and type bytes.
constexpr uint8_t SCAN_RSP_NAME_MAX = 29;

/** Longest prefix of @a name that fits in @a max_len bytes without splitting a UTF-8 character. */
static uint8_t utf8_prefix_length(const char* name, uint8_t max_len) {
    size_t len = strlen(name);
    if (len <= max_len) return (uint8_t)len;
    len = max_len;
    // The first excluded byte must not be a continuation byte.
    while (len > 0 && (static_cast<uint8_t>(name[len]) & 0xC0) == 0x80) {
        --len;
    }
    return (uint8_t)len;
}

/**
 * Put the complete device name in the scan response. A name too long for one response is
 * truncated and marked as a shortened name, otherwise the device would advertise without one.
 */
static void set_scan_response_name(const char* name) {
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name             = (const uint8_t*)name;
    rsp.name_len         = (uint8_t)strlen(name);
    rsp.name_is_complete = 1;
    int rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc == 0) return;

    rsp.name_len         = utf8_prefix_length(name, SCAN_RSP_NAME_MAX);
    rsp.name_is_complete = 0;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        LOG_W(TAG, "scan response name failed rc=%d", rc);
    }
}

void ble_start_advertising(struct Device* device, const ble_uuid128_t* svc_uuid) {
    ble_gap_adv_stop();

    // Sync the GAP name from ctx so bluetooth_set_device_name() is honoured regardless of when
    // it was called.
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx) ble_svc_gap_device_name_set(ctx->device_name);

    const char* name = ble_svc_gap_device_name();
    uint8_t name_len = (uint8_t)strlen(name);

    ble_uuid128_t uuid_copy = *svc_uuid;
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags                = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128             = &uuid_copy;
    fields.num_uuids128         = 1;
    fields.uuids128_is_complete = 1;
    // Complete name only. A shortened name is identical for every identity sharing a prefix,
    // the scan response below covers names that do not fit.
    fields.name                 = (const uint8_t*)name;
    fields.name_len             = name_len;
    fields.name_is_complete     = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        LOG_I(TAG, "startAdvertising: name doesn't fit the adv packet (rc=%d), using scan response", rc);
        fields.name     = nullptr;
        fields.name_len = 0;
        rc = ble_gap_adv_set_fields(&fields);
        if (rc != 0) {
            LOG_E(TAG, "startAdvertising: set_fields failed rc=%d", rc);
            return;
        }
    }

    set_scan_response_name(name);
    LOG_I(TAG, "startAdvertising: UUID mode (uuid[0..3]=%02x%02x%02x%02x)",
             svc_uuid->value[0], svc_uuid->value[1],
             svc_uuid->value[2], svc_uuid->value[3]);

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min  = 160; // 100 ms
    adv_params.itvl_max  = 240; // 150 ms

    rc = ble_gap_adv_start(advertising_addr_type(device), nullptr, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event_handler, device);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_E(TAG, "startAdvertising: adv_start failed rc=%d", rc);
    } else {
        LOG_I(TAG, "startAdvertising: OK");
    }
}

void ble_start_advertising_hid(struct Device* device, uint16_t appearance) {
    ble_gap_adv_stop();

    // Always sync the GAP name from ctx right before building the advertising packet.
    BleCtx* ctx = ble_get_ctx(device);
    if (ctx) ble_svc_gap_device_name_set(ctx->device_name);

    const char* name  = ble_svc_gap_device_name();
    uint8_t name_len  = (uint8_t)strlen(name);

    static const ble_uuid16_t hid_uuid16 = BLE_UUID16_INIT(0x1812);

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags                = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.appearance           = appearance;
    fields.appearance_is_present = 1;
    fields.uuids16              = &hid_uuid16;
    fields.num_uuids16          = 1;
    fields.uuids16_is_complete  = 1;
    // Complete name only, the scan response below covers names that do not fit.
    fields.name                 = (const uint8_t*)name;
    fields.name_len             = name_len;
    fields.name_is_complete     = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        LOG_I(TAG, "startAdvertisingHid: name doesn't fit the adv packet (rc=%d), using scan response", rc);
        fields.name     = nullptr;
        fields.name_len = 0;
        rc = ble_gap_adv_set_fields(&fields);
        if (rc != 0) {
            LOG_E(TAG, "startAdvertisingHid: set_fields failed rc=%d", rc);
            return;
        }
    }

    set_scan_response_name(name);

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min  = 160;
    adv_params.itvl_max  = 240;

    rc = ble_gap_adv_start(advertising_addr_type(device), nullptr, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event_handler, device);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_E(TAG, "startAdvertisingHid: adv_start failed rc=%d", rc);
    } else {
        LOG_I(TAG, "startAdvertisingHid: OK");
    }
}

#endif // CONFIG_BT_NIMBLE_ENABLED
