#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>

#include <algorithm>
#include <cstring>
#include <host/ble_att.h>
#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_hs_mbuf.h>

constexpr auto* TAG = "esp32_ble_midi";
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_midi_packet.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/midi_port.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

// ---- MIDI device context (stored as driver data of the MIDI child device) ----

struct BleMidiCtx {
    Device* device = nullptr; // midi child device
    MidiPort* port = nullptr;
    Mutex send_mutex {};
    /** Only used on the NimBLE host task */
    MidiParser parser {};

    BleMidiCtx() { mutex_construct(&send_mutex); }
    ~BleMidiCtx() { mutex_destruct(&send_mutex); }
};

/** The context for callbacks of the NimBLE host, which keeps running while the midi child device stops */
struct CallbackState {
    /** Held while a callback uses the context */
    Mutex mutex {};
    BleMidiCtx* ctx = nullptr;

    CallbackState() { mutex_construct(&mutex); }
};

static CallbackState& callback_state() {
    static CallbackState state;
    return state;
}

static void set_callback_ctx(BleMidiCtx* mctx) {
    auto& state = callback_state();
    mutex_lock(&state.mutex);
    state.ctx = mctx;
    mutex_unlock(&state.mutex);
}

constexpr TickType_t SEND_TIMEOUT = pdMS_TO_TICKS(500);
constexpr size_t NOTIFICATION_HEADER_SIZE = 3;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

// ---- BLE MIDI UUIDs ----

// 03B80E5A-EDE8-4B33-A751-6CE34EC4C700
const ble_uuid128_t MIDI_SVC_UUID = BLE_UUID128_INIT(
    0x00, 0xC7, 0xC4, 0x4E, 0xE3, 0x6C, 0x51, 0xA7,
    0x33, 0x4B, 0xE8, 0xED, 0x5A, 0x0E, 0xB8, 0x03
);

// 7772E5DB-3868-4112-A1A9-F2669D106BF3
static const ble_uuid128_t MIDI_IO_UUID = BLE_UUID128_INIT(
    0xF3, 0x6B, 0x10, 0x9D, 0x66, 0xF2, 0xA9, 0xA1,
    0x12, 0x41, 0x68, 0x38, 0xDB, 0xE5, 0x72, 0x77
);

uint16_t midi_io_handle;

// ---- MIDI field accessor implementations ----

static BleCtx* midi_root_ctx(struct Device* device) {
    return ble_get_ctx(device);
}

bool ble_midi_get_active(struct Device* device) {
    return midi_root_ctx(device)->midi_active.load();
}
void ble_midi_set_active(struct Device* device, bool v) {
    midi_root_ctx(device)->midi_active.store(v);
}
uint16_t ble_midi_get_conn_handle(struct Device* device) {
    return midi_root_ctx(device)->midi_conn_handle.load();
}
void ble_midi_set_conn_handle(struct Device* device, uint16_t h) {
    midi_root_ctx(device)->midi_conn_handle.store(h);
}
bool ble_midi_get_use_indicate(struct Device* device) {
    return midi_root_ctx(device)->midi_use_indicate.load();
}
void ble_midi_set_use_indicate(struct Device* device, bool v) {
    midi_root_ctx(device)->midi_use_indicate.store(v);
}

void ble_midi_connection_changed() {
    auto& state = callback_state();
    mutex_lock(&state.mutex);
    BleMidiCtx* mctx = state.ctx;
    if (mctx != nullptr) {
        const bool connected = ble_midi_get_conn_handle(mctx->device) != BLE_HS_CONN_HANDLE_NONE;
        if (connected) {
            mctx->parser = {};
        }
        midi_port_set_connected(mctx->port, connected);
    }
    mutex_unlock(&state.mutex);
}

error_t ble_midi_ensure_keepalive(struct Device* device, esp_timer_cb_t cb, uint64_t period_us) {
    BleCtx* ctx = midi_root_ctx(device);
    if (ctx->midi_keepalive_timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback        = cb;
        args.arg             = device;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name            = "ble_midi_as";
        int rc = esp_timer_create(&args, &ctx->midi_keepalive_timer);
        if (rc != ESP_OK) {
            LOG_E(TAG, "midi keepalive timer create failed (rc=%d)", rc);
            return ERROR_INVALID_STATE;
        }
    }
    // Stop first in case timer is already running
    esp_timer_stop(ctx->midi_keepalive_timer);
    int rc = esp_timer_start_periodic(ctx->midi_keepalive_timer, period_us);
    if (rc != ESP_OK) {
        LOG_E(TAG, "midi keepalive timer start failed (rc=%d)", rc);
        return ERROR_INVALID_STATE;
    }
    return ERROR_NONE;
}

void ble_midi_stop_keepalive(struct Device* device) {
    BleCtx* ctx = midi_root_ctx(device);
    if (ctx->midi_keepalive_timer != nullptr) {
        esp_timer_stop(ctx->midi_keepalive_timer);
    }
}

static int midi_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt* ctxt, void* arg) {
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        auto& state = callback_state();
        struct Device* root = nullptr;
        mutex_lock(&state.mutex);
        BleMidiCtx* mctx = state.ctx;
        // Only the subscribed central owns the port
        if (mctx != nullptr && len > 0 && conn_handle == ble_midi_get_conn_handle(mctx->device)) {
            root = device_get_parent(mctx->device);
            uint8_t packet[BLE_ATT_ATTR_MAX_LEN];
            const uint16_t packet_length = std::min<uint16_t>(len, sizeof(packet));
            os_mbuf_copydata(ctxt->om, 0, packet_length, packet);
            struct Device* port = midi_port_get_device(mctx->port);
            if (port != nullptr) {
                ble_midi_receive(&mctx->parser, port, packet, packet_length);
                device_put(port);
            }
        }
        mutex_unlock(&state.mutex);
        // Without the lock, as subscribers can stop MIDI
        if (root != nullptr) {
            struct BtEvent e = {};
            e.type = BT_EVENT_MIDI_DATA_RECEIVED;
            ble_publish_event(root, e);
        }
    }
    return 0;
}

struct ble_gatt_chr_def midi_chars[] = {
    {
        .uuid       = &MIDI_IO_UUID.u,
        .access_cb  = midi_chr_access,
        .arg        = nullptr,
        .flags      = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_INDICATE,
        .val_handle = &midi_io_handle,
    },
    { 0 }
};

// ---- MIDI Active Sensing keepalive ----
// Callback arg is the midi child Device*.

static void midi_keepalive_cb(void* arg) {
    struct Device* device = (struct Device*)arg; // midi child device
    uint16_t conn = ble_midi_get_conn_handle(device);
    if (conn == BLE_HS_CONN_HANDLE_NONE) return;
    static const uint8_t as_pkt[3] = { 0x80, 0x80, 0xFE };
    struct os_mbuf* om = ble_hs_mbuf_from_flat(as_pkt, 3);
    if (om == nullptr) return;
    if (ble_midi_get_use_indicate(device)) {
        ble_gatts_indicate_custom(conn, midi_io_handle, om);
    } else {
        ble_gatts_notify_custom(conn, midi_io_handle, om);
    }
}

// ---- MIDI sub-API implementations ----
// All functions receive the midi child Device*.

static error_t midi_start(struct Device* device) {
    // The radio may already be on under another app's identity (system Bluetooth on).
    if (!ble_prepare_profile_start(device)) {
        return ERROR_INVALID_STATE;
    }
    ble_identity_apply_pending(device);
    // gap_mutex (not radio_mutex - see BleCtx::gap_mutex's comment) serializes this GAP sequence
    // against on_sync()'s own advertising decision and hid/spp's start/stop.
    BleCtx* root_ctx = ble_get_ctx(device);
    xSemaphoreTake(root_ctx->gap_mutex, portMAX_DELAY);
    ble_midi_set_active(device, true);
    // Create 2-second periodic Active Sensing timer to prevent Windows BLE MIDI
    // driver from declaring the connection idle and disconnecting (~8-10 s timeout).
    error_t rc = ble_midi_ensure_keepalive(device, midi_keepalive_cb, 2'000'000);
    if (rc == ERROR_NONE) {
        ble_start_advertising(device, &MIDI_SVC_UUID);
    }
    xSemaphoreGive(root_ctx->gap_mutex);
    return rc;
}

error_t ble_midi_start_internal(struct Device* midi_child) {
    return midi_start(midi_child);
}

static error_t midi_stop(struct Device* device) {
    BleCtx* root_ctx = ble_get_ctx(device);
    // Makes messages that are being sent end, and new subscriptions are ignored
    ble_midi_set_active(device, false);
    midi_port_disconnect(static_cast<BleMidiCtx*>(device_get_driver_data(device))->port);
    xSemaphoreTake(root_ctx->gap_mutex, portMAX_DELAY);
    // A start that held the mutex can have set it again
    ble_midi_set_active(device, false);
    ble_midi_stop_keepalive(device);
    uint16_t conn = ble_midi_get_conn_handle(device);
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        ble_midi_set_conn_handle(device, BLE_HS_CONN_HANDLE_NONE);
    }
    ble_midi_connection_changed();
    if (!ble_spp_get_active(device) && !ble_hid_get_active(device)) {
        ble_gap_adv_stop();
    }
    xSemaphoreGive(root_ctx->gap_mutex);
    return ERROR_NONE;
}

struct Sender {
    struct Device* device; // midi child device
    uint16_t conn;
    TickType_t timeout;
};

static error_t write_packet(void* context, const uint8_t* packet, size_t length) {
    const auto* sender = static_cast<Sender*>(context);
    const TickType_t start = xTaskGetTickCount();
    while (true) {
        if (!ble_midi_get_active(sender->device) || ble_midi_get_conn_handle(sender->device) != sender->conn) {
            return ERROR_INVALID_STATE;
        }
        int rc = BLE_HS_ENOMEM;
        struct os_mbuf* om = ble_hs_mbuf_from_flat(packet, length);
        if (om != nullptr) {
            rc = ble_midi_get_use_indicate(sender->device)
                ? ble_gatts_indicate_custom(sender->conn, midi_io_handle, om)
                : ble_gatts_notify_custom(sender->conn, midi_io_handle, om);
        }
        if (rc == 0) {
            return ERROR_NONE;
        }
        // These errors pass when earlier packets were sent
        if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY && rc != BLE_HS_EALREADY && rc != BLE_HS_EAGAIN) {
            LOG_E(TAG, "midi_send failed rc=%d", rc);
            return ERROR_RESOURCE;
        }
        if (xTaskGetTickCount() - start >= sender->timeout) {
            return ERROR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

static error_t send(struct Device* device, const uint8_t* data, size_t length, TickType_t timeout) {
    const uint16_t conn = ble_midi_get_conn_handle(device);
    if (conn == BLE_HS_CONN_HANDLE_NONE) return ERROR_INVALID_STATE;
    const uint16_t mtu = ble_att_mtu(conn);
    if (mtu <= NOTIFICATION_HEADER_SIZE) return ERROR_INVALID_STATE;
    auto* mctx = static_cast<BleMidiCtx*>(device_get_driver_data(device));
    if (!mutex_try_lock(&mctx->send_mutex, timeout)) return ERROR_TIMEOUT;
    Sender sender { .device = device, .conn = conn, .timeout = timeout };
    const error_t error = ble_midi_encode(data, length, mtu - NOTIFICATION_HEADER_SIZE, get_millis(), write_packet, &sender);
    mutex_unlock(&mctx->send_mutex);
    return error;
}

static error_t midi_send(struct Device* device, const uint8_t* msg, size_t len) {
    return send(device, msg, len, 0);
}

static bool midi_is_connected(struct Device* device) {
    return ble_midi_get_conn_handle(device) != BLE_HS_CONN_HANDLE_NONE;
}

extern const BtMidiApi nimble_midi_api = {
    .start        = midi_start,
    .stop         = midi_stop,
    .send         = midi_send,
    .is_connected = midi_is_connected,
};

// ---- MIDI child driver lifecycle ----

static error_t port_get_info(struct Device* /*device*/, struct MidiInfo* out_info) {
    *out_info = {
        .capabilities = MIDI_CAPABILITY_INPUT | MIDI_CAPABILITY_OUTPUT,
        .input_cable_count = 1,
        .output_cable_count = 1,
    };
    return ERROR_NONE;
}

static error_t port_send(struct Device* device, uint8_t /*cable*/, const uint8_t* data, size_t length) {
    return send(device_get_parent(device), data, length, SEND_TIMEOUT);
}

static const MidiApi port_api = {
    .get_info = port_get_info,
    .send = port_send,
};

/** The MIDI port, which exists while a central is subscribed */
Driver esp32_ble_midi_port_driver = {
    .name         = "esp32_ble_midi_port",
    .compatible   = nullptr,
    .start_device = nullptr,
    .stop_device  = nullptr,
    .probe        = nullptr,
    .api          = &port_api,
    .device_type  = &MIDI_TYPE,
    .watch        = nullptr,
    .internal     = nullptr,
};

static error_t esp32_ble_midi_start_device(struct Device* device) {
    auto* mctx = tt::newObject<BleMidiCtx>();
    if (mctx == nullptr) return ERROR_OUT_OF_MEMORY;
    const error_t error = midi_port_create(device, "ble_midi_port", &esp32_ble_midi_port_driver, &mctx->port);
    if (error != ERROR_NONE) {
        tt::deleteObject(mctx);
        return error;
    }
    mctx->device = device;
    device_set_driver_data(device, mctx);
    set_callback_ctx(mctx);
    return ERROR_NONE;
}

static error_t esp32_ble_midi_stop_device(struct Device* device) {
    // Its callback uses this device
    ble_midi_stop_keepalive(device);
    // Makes messages that are being sent end, and new subscriptions are ignored
    ble_midi_set_active(device, false);
    auto* mctx = static_cast<BleMidiCtx*>(device_get_driver_data(device));
    set_callback_ctx(nullptr);
    const error_t error = midi_port_free(mctx->port);
    if (error != ERROR_NONE) {
        set_callback_ctx(mctx);
        return error;
    }
    device_set_driver_data(device, nullptr);
    tt::deleteObject(mctx);
    return ERROR_NONE;
}

Driver esp32_ble_midi_driver = {
    .name         = "esp32_ble_midi",
    .compatible   = nullptr,
    .start_device = esp32_ble_midi_start_device,
    .stop_device  = esp32_ble_midi_stop_device,
    .probe = nullptr,
    .api          = &nimble_midi_api,
    .device_type  = &BLUETOOTH_MIDI_TYPE,
    .internal     = nullptr,
};

#pragma GCC diagnostic pop

#endif // CONFIG_BT_NIMBLE_ENABLED
