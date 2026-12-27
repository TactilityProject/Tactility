#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>

#include <tactility/drivers/ble_peer.h>

#include <host/ble_gap.h>

#include <algorithm>
#include <cstring>

constexpr auto* TAG = "esp32_ble_scan";
#include <tactility/log.h>

// ---- Scan data helpers ----

/** Clears the scan-active flag and notifies subscribers, once. */
static void finish_scan_events(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    // Serialized with the peer results, so the finish event cannot overtake one
    xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
    if (!ble_get_scan_active(device)) {
        xSemaphoreGive(ctx->scan_mutex);
        return;
    }
    ble_set_scan_active(device, false);
    struct BtEvent e = {};
    e.type = BT_EVENT_SCAN_FINISHED;
    ble_publish_event(device, e);
    xSemaphoreGive(ctx->scan_mutex);
}

void ble_scan_abort(struct Device* device) {
    if (ble_gap_disc_active()) {
        ble_gap_disc_cancel();
    }
    if (ble_gap_conn_active()) {
        // The cancel completes on the host task, ble_prepare_profile_start() waits for it.
        ble_gap_conn_cancel();
    }
    finish_scan_events(device);
}

void ble_scan_clear_results(struct Device* device) {
    BleCtx* ctx = ble_get_ctx(device);
    xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
    ctx->scan_count = 0;
    if (ctx->scan_results != nullptr) {
        memset(ctx->scan_results, 0, BLE_SCAN_RESULTS_MAX * sizeof(BtPeerRecord));
    }
    xSemaphoreGive(ctx->scan_mutex);
}

// ---- GAP scan callback ----

static void add_service_uuid(BtPeerRecord& record, const BleUuid& uuid) {
    for (uint8_t i = 0; i < record.service_uuid_count; ++i) {
        if (ble_uuid_equals(&record.service_uuids[i], &uuid)) return;
    }
    if (record.service_uuid_count < BT_PEER_SERVICE_UUIDS_MAX) {
        record.service_uuids[record.service_uuid_count++] = uuid;
    }
}

static void parse_advertisement(const struct ble_hs_adv_fields& fields, BtPeerRecord& record) {
    BleUuid uuid;
    for (uint8_t i = 0; i < fields.num_uuids16; ++i) {
        ble_uuid_from_16(fields.uuids16[i].value, &uuid);
        add_service_uuid(record, uuid);
    }
    for (uint8_t i = 0; i < fields.num_uuids32; ++i) {
        ble_uuid_from_16(0, &uuid);
        const uint32_t value = fields.uuids32[i].value;
        uuid.bytes[12] = static_cast<uint8_t>(value);
        uuid.bytes[13] = static_cast<uint8_t>(value >> 8);
        uuid.bytes[14] = static_cast<uint8_t>(value >> 16);
        uuid.bytes[15] = static_cast<uint8_t>(value >> 24);
        add_service_uuid(record, uuid);
    }
    for (uint8_t i = 0; i < fields.num_uuids128; ++i) {
        memcpy(uuid.bytes, fields.uuids128[i].value, sizeof(uuid.bytes));
        add_service_uuid(record, uuid);
    }
    if (fields.appearance_is_present) {
        record.appearance = fields.appearance;
    }
    if (fields.mfg_data != nullptr && fields.mfg_data_len >= 2) {
        record.has_manufacturer_data = true;
        record.manufacturer_id = static_cast<uint16_t>(fields.mfg_data[0] | (fields.mfg_data[1] << 8));
    }
}

/**
 * Adds what a scan response or a later advertisement adds to a known peer.
 * @param appearance_present whether the packet has an appearance, which can be 0
 */
static void merge_advertisement(BtPeerRecord& existing, const BtPeerRecord& record, bool appearance_present) {
    if (record.name[0] != '\0') {
        memcpy(existing.name, record.name, BT_NAME_MAX + 1);
    }
    existing.rssi = record.rssi;
    for (uint8_t i = 0; i < record.service_uuid_count; ++i) {
        add_service_uuid(existing, record.service_uuids[i]);
    }
    if (appearance_present) {
        existing.appearance = record.appearance;
    }
    if (record.has_manufacturer_data) {
        existing.has_manufacturer_data = true;
        existing.manufacturer_id = record.manufacturer_id;
    }
}

int ble_gap_disc_event_handler(struct ble_gap_event* event, void* arg) {
    struct Device* device = (struct Device*)arg;
    BleCtx* ctx = ble_get_ctx(device);

    switch (event->type) {
        case BLE_GAP_EVENT_DISC: {
            const auto& disc = event->disc;

            BtPeerRecord record = {};
            memcpy(record.addr, disc.addr.val, BT_ADDR_LEN);
            record.addr_type = disc.addr.type;
            record.rssi      = disc.rssi;
            record.paired    = false;
            record.connected = false;

            struct ble_hs_adv_fields fields;
            bool appearance_present = false;
            if (ble_hs_adv_parse_fields(&fields, disc.data, disc.length_data) == 0) {
                appearance_present = fields.appearance_is_present;
                if (fields.name != nullptr && fields.name_len > 0) {
                    size_t copy_len = std::min<size_t>(fields.name_len, BT_NAME_MAX);
                    memcpy(record.name, fields.name, copy_len);
                    record.name[copy_len] = '\0';
                    std::replace_if(record.name, record.name + copy_len, [](char c) { return static_cast<uint8_t>(c) < ' ' || c == 0x7F; }, ' ');
                }
                parse_advertisement(fields, record);
            }

            {
                xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
                bool found = false;
                for (size_t i = 0; i < ctx->scan_count; ++i) {
                    if (ctx->scan_results[i].addr_type == record.addr_type &&
                        memcmp(ctx->scan_results[i].addr, record.addr, BT_ADDR_LEN) == 0) {
                        merge_advertisement(ctx->scan_results[i], record, appearance_present);
                        // Subscribers get the whole record, not only this packet
                        record = ctx->scan_results[i];
                        found = true;
                        break;
                    }
                }
                if (!found && ctx->scan_count < BLE_SCAN_RESULTS_MAX) {
                    ctx->scan_results[ctx->scan_count] = record;
                    ctx->scan_addrs[ctx->scan_count]   = disc.addr; // full addr (type+val)
                    ctx->scan_count++;
                }
                xSemaphoreGive(ctx->scan_mutex);
            }

            struct BtEvent e = {};
            e.type = BT_EVENT_PEER_FOUND;
            e.peer  = record;
            ble_publish_event(device, e);
            break;
        }

        case BLE_GAP_EVENT_DISC_COMPLETE:
            LOG_I(TAG, "Scan complete (reason=%d)", event->disc_complete.reason);
            // Names come from the advertisements and scan responses
            finish_scan_events(device);
            break;

        default:
            break;
    }
    return 0;
}

#endif // CONFIG_BT_NIMBLE_ENABLED
