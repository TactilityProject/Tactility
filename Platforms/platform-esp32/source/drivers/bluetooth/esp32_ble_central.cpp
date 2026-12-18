#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <bluetooth/esp32_ble_internal.h>
#include <bluetooth/esp32_ble_central.h>
#include <bluetooth/ble_gatt_client.h>

#include <tactility/Memory.hpp>
#include <tactility/concurrent/dispatcher.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/log.h>

#include <host/ble_att.h>
#include <host/ble_store.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

constexpr auto* TAG = "esp32_ble_central";

constexpr auto WORKER_STACK_SIZE = 4096;
constexpr size_t MAX_PEERS = CONFIG_BT_NIMBLE_MAX_CONNECTIONS;
constexpr int32_t CONNECT_TIMEOUT_MS = 5000;
constexpr TickType_t DISCOVERY_TIMEOUT = pdMS_TO_TICKS(10000);
constexpr TickType_t CANCEL_TIMEOUT = pdMS_TO_TICKS(1000);
constexpr uint16_t ATT_WRITE_HEADER_SIZE = 3;
constexpr size_t DEVICE_NAME_SIZE = 16;

// region Types

struct CentralPeer {
    GattClient client;
    BtAddr addr = {};
    // False while a connection to any of several peers is pending
    bool addressKnown = true;
    uint8_t slot = 0;
    // Owned by the worker
    bool deviceAdded = false;
    // Set while the device is started, guarded by CentralState::mutex so the NimBLE host task
    // doesn't pass a notification while the worker stops the device
    bool active = false;
    char name[BT_NAME_MAX + 1] = {};
    char deviceName[DEVICE_NAME_SIZE] = {};
    BlePeerConfig config = {};
    Device device = {};
    // Only used by the NimBLE host task
    uint8_t notifyBuffer[GATT_MAX_ATTRIBUTE_SIZE] = {};
};

struct CentralState {
    Device* bleDevice = nullptr;
    DispatcherHandle_t dispatcher = nullptr;
    Thread* worker = nullptr;
    std::atomic<bool> workerRunning {false};
    // Guards peers and CentralPeer::active
    Mutex mutex = {};
    CentralPeer* peers[MAX_PEERS] = {};
    // NimBLE makes one connection at a time
    std::atomic<bool> connecting {false};
    // The connection being made is one to any of several peers
    std::atomic<bool> connectingAny {false};
};

static CentralState* s_state = nullptr;
// Set while the device stops. NimBLE still delivers callbacks then, such as the disconnects from stopping the host.
static std::atomic<bool> s_stopping {false};

static bool hostRunning() {
    return s_state != nullptr && !s_stopping.load();
}

// endregion

// region Peers

static bool isPeerListed(const CentralPeer* peer) {
    return std::find(std::begin(s_state->peers), std::end(s_state->peers), peer) != std::end(s_state->peers);
}

/** Must be called with the mutex held */
static void updateCentralActive() {
    const bool active = std::any_of(std::begin(s_state->peers), std::end(s_state->peers), [](const CentralPeer* peer) { return peer != nullptr; });
    ble_get_ctx(s_state->bleDevice)->central_active.store(active);
}

/** Must be called with the mutex held */
static CentralPeer* findPeerByAddress(const BtAddr addr) {
    for (auto* peer : s_state->peers) {
        if (peer != nullptr && peer->addressKnown && memcmp(peer->addr, addr, BT_ADDR_LEN) == 0) {
            return peer;
        }
    }
    return nullptr;
}

static void fireProfileState(const BtAddr addr, BtProfileState state) {
    BtEvent event = {};
    event.type = BT_EVENT_PROFILE_STATE_CHANGED;
    memcpy(event.profile_state.addr, addr, BT_ADDR_LEN);
    event.profile_state.state = state;
    event.profile_state.profile = BT_PROFILE_CENTRAL;
    ble_publish_event(s_state->bleDevice, event);
}

static void firePairResult(const BtAddr addr, BtPairResult result) {
    BtEvent event = {};
    event.type = BT_EVENT_PAIR_RESULT;
    memcpy(event.pair_result.addr, addr, BT_ADDR_LEN);
    event.pair_result.result = result;
    event.pair_result.profile = BT_PROFILE_CENTRAL;
    ble_publish_event(s_state->bleDevice, event);
}

// endregion

// region GATT client of NimBLE

static GattStatus toStatus(int rc) {
    switch (rc) {
        case 0:
        case BLE_HS_EDONE:
            return GattStatus::Ok;
        case BLE_HS_ETIMEOUT:
            return GattStatus::Timeout;
        case BLE_HS_ENOTCONN:
            return GattStatus::NotConnected;
        case BLE_HS_ENOMEM:
            return GattStatus::NoMemory;
        case BLE_HS_EALREADY:
        case BLE_HS_EBUSY:
            return GattStatus::Busy;
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHEN):
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_ENC):
            return GattStatus::InsufficientSecurity;
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHOR):
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_READ_NOT_PERMITTED):
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_WRITE_NOT_PERMITTED):
            return GattStatus::NotPermitted;
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_INVALID_HANDLE):
        case BLE_HS_ATT_ERR(BLE_ATT_ERR_ATTR_NOT_FOUND):
            return GattStatus::NotFound;
        default:
            return GattStatus::Failed;
    }
}

static void toBleUuid(const ble_uuid_any_t& uuid, BleUuid* out) {
    switch (uuid.u.type) {
        case BLE_UUID_TYPE_16:
            ble_uuid_from_16(uuid.u16.value, out);
            break;
        case BLE_UUID_TYPE_32:
            ble_uuid_from_16(0, out);
            out->bytes[12] = static_cast<uint8_t>(uuid.u32.value);
            out->bytes[13] = static_cast<uint8_t>(uuid.u32.value >> 8);
            out->bytes[14] = static_cast<uint8_t>(uuid.u32.value >> 16);
            out->bytes[15] = static_cast<uint8_t>(uuid.u32.value >> 24);
            break;
        default:
            memcpy(out->bytes, uuid.u128.value, sizeof(out->bytes));
            break;
    }
}

static int onService(uint16_t, const ble_gatt_error* error, const ble_gatt_svc* service, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    if (error->status == 0 && service != nullptr) {
        GattFoundService found = {};
        toBleUuid(service->uuid, &found.uuid);
        found.start = service->start_handle;
        found.end = service->end_handle;
        op->services.push_back(found);
        return 0;
    }
    gatt_op_finish(op, toStatus(error->status));
    return 0;
}

static int onCharacteristic(uint16_t, const ble_gatt_error* error, const ble_gatt_chr* characteristic, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    if (error->status == 0 && characteristic != nullptr) {
        GattFoundCharacteristic found = {};
        toBleUuid(characteristic->uuid, &found.uuid);
        found.definition = characteristic->def_handle;
        found.value = characteristic->val_handle;
        found.properties = characteristic->properties;
        op->characteristics.push_back(found);
        return 0;
    }
    gatt_op_finish(op, toStatus(error->status));
    return 0;
}

static int onDescriptor(uint16_t, const ble_gatt_error* error, uint16_t, const ble_gatt_dsc* descriptor, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    if (error->status == 0 && descriptor != nullptr) {
        BleGattDescriptor found = {};
        toBleUuid(descriptor->uuid, &found.uuid);
        found.handle = descriptor->handle;
        op->descriptors.push_back(found);
        return 0;
    }
    gatt_op_finish(op, toStatus(error->status));
    return 0;
}

static int onRead(uint16_t, const ble_gatt_error* error, ble_gatt_attr* attr, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    if (error->status == 0 && attr != nullptr) {
        const uint16_t length = OS_MBUF_PKTLEN(attr->om);
        const size_t offset = op->value.size();
        if (offset + length <= GATT_MAX_ATTRIBUTE_SIZE) {
            op->value.resize(offset + length);
            os_mbuf_copydata(attr->om, 0, length, op->value.data() + offset);
        }
        return 0;
    }
    gatt_op_finish(op, toStatus(error->status));
    return 0;
}

static int onWrite(uint16_t, const ble_gatt_error* error, ble_gatt_attr*, void* arg) {
    gatt_op_finish(static_cast<GattOp*>(arg), toStatus(error->status));
    return 0;
}

static int onMtu(uint16_t, const ble_gatt_error* error, uint16_t mtu, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    op->mtu = mtu;
    gatt_op_finish(op, toStatus(error->status));
    return 0;
}

static GattStatus nimbleExchangeMtu(uint16_t conn, GattOp* op) {
    return toStatus(ble_gattc_exchange_mtu(conn, onMtu, op));
}

static GattStatus nimbleDiscoverServices(uint16_t conn, GattOp* op) {
    return toStatus(ble_gattc_disc_all_svcs(conn, onService, op));
}

static GattStatus nimbleDiscoverCharacteristics(uint16_t conn, uint16_t start, uint16_t end, GattOp* op) {
    return toStatus(ble_gattc_disc_all_chrs(conn, start, end, onCharacteristic, op));
}

static GattStatus nimbleDiscoverDescriptors(uint16_t conn, uint16_t value_handle, uint16_t end, GattOp* op) {
    return toStatus(ble_gattc_disc_all_dscs(conn, value_handle, end, onDescriptor, op));
}

static GattStatus nimbleRead(uint16_t conn, uint16_t handle, GattOp* op) {
    return toStatus(ble_gattc_read_long(conn, handle, 0, onRead, op));
}

static GattStatus nimbleWrite(uint16_t conn, uint16_t handle, const uint8_t* data, size_t length, GattOp* op) {
    if (op == nullptr) {
        return toStatus(ble_gattc_write_flat(conn, handle, data, length, nullptr, nullptr));
    }
    if (length <= static_cast<size_t>(ble_att_mtu(conn) - ATT_WRITE_HEADER_SIZE)) {
        return toStatus(ble_gattc_write_flat(conn, handle, data, length, onWrite, op));
    }
    os_mbuf* om = ble_hs_mbuf_from_flat(data, length);
    if (om == nullptr) {
        return GattStatus::NoMemory;
    }
    return toStatus(ble_gattc_write_long(conn, handle, 0, om, onWrite, op));
}

static GattStatus nimbleWriteNoResponse(uint16_t conn, uint16_t handle, const uint8_t* data, size_t length) {
    return toStatus(ble_gattc_write_no_rsp_flat(conn, handle, data, length));
}

static GattStatus nimbleInitiateSecurity(uint16_t conn) {
    return toStatus(ble_gap_security_initiate(conn));
}

static uint16_t nimbleGetMtu(uint16_t conn) {
    return ble_att_mtu(conn);
}

static GattStatus nimbleTerminate(uint16_t conn) {
    return toStatus(ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM));
}

static GattStatus nimbleGetRssi(uint16_t conn, int8_t* out_rssi) {
    return toStatus(ble_gap_conn_rssi(conn, out_rssi));
}

static GattStatus nimbleSetConnectionParams(uint16_t conn, const BleConnectionParams* params) {
    ble_gap_upd_params update = {};
    update.itvl_min = params->interval_min;
    update.itvl_max = params->interval_max;
    update.latency = params->latency;
    update.supervision_timeout = params->supervision_timeout;
    return toStatus(ble_gap_update_params(conn, &update));
}

static GattStatus nimbleSetPhy(uint16_t conn, uint8_t phy_mask) {
    return toStatus(ble_gap_set_prefered_le_phy(conn, phy_mask, phy_mask, BLE_GAP_LE_PHY_CODED_ANY));
}

static GattStatus nimbleSetDataLength(uint16_t conn, uint16_t tx_octets) {
    // The time it takes on the 1M PHY, with the packet overhead
    const uint16_t tx_time = static_cast<uint16_t>((tx_octets + 14) * 8);
    return toStatus(ble_gap_set_data_len(conn, tx_octets, tx_time));
}

static const GattClientApi NIMBLE_GATT_CLIENT = {
    .exchange_mtu = nimbleExchangeMtu,
    .discover_services = nimbleDiscoverServices,
    .discover_characteristics = nimbleDiscoverCharacteristics,
    .discover_descriptors = nimbleDiscoverDescriptors,
    .read = nimbleRead,
    .write = nimbleWrite,
    .write_no_response = nimbleWriteNoResponse,
    .initiate_security = nimbleInitiateSecurity,
    .get_mtu = nimbleGetMtu,
    .terminate = nimbleTerminate,
    .get_rssi = nimbleGetRssi,
    .set_connection_params = nimbleSetConnectionParams,
    .set_phy = nimbleSetPhy,
    .set_data_length = nimbleSetDataLength,
};

// endregion

// region Worker
// Discovery and adding and removing the devices happen on the worker. The GATT procedures wait
// for the NimBLE host task, and starting a device notifies listeners that must not run on it.

static void terminate(CentralPeer* peer) {
    const uint16_t conn = peer->client.connHandle.load();
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static void setupPeerTask(void* context) {
    auto* peer = static_cast<CentralPeer*>(context);
    mutex_lock(&s_state->mutex);
    const bool listed = isPeerListed(peer);
    mutex_unlock(&s_state->mutex);
    if (!listed || !peer->client.connected.load()) {
        return;
    }

    gatt_client_exchange_mtu(&peer->client, DISCOVERY_TIMEOUT);
    if (gatt_client_discover(&peer->client, DISCOVERY_TIMEOUT) != GattStatus::Ok) {
        terminate(peer);
        return;
    }
    LOG_I(TAG, "%s has %u services", peer->deviceName, (unsigned)peer->client.services.size());

    peer->config.name = peer->name;
    memcpy(peer->config.addr, peer->addr, BT_ADDR_LEN);
    peer->config.services = peer->client.services.data();
    peer->config.service_count = peer->client.services.size();
    peer->config.transport = &GATT_CLIENT_TRANSPORT;
    peer->config.transport_context = &peer->client;
    peer->device = {};
    peer->device.name = peer->deviceName;
    peer->device.config = &peer->config;

    const error_t error = ble_peer_add_start(&peer->device, s_state->bleDevice);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "%s not added: %s, disconnecting", peer->deviceName, error_to_string(error));
        terminate(peer);
        return;
    }
    peer->deviceAdded = true;
    mutex_lock(&s_state->mutex);
    peer->active = true;
    mutex_unlock(&s_state->mutex);
    fireProfileState(peer->addr, BT_PROFILE_STATE_CONNECTED);
}

static void releasePeer(CentralPeer* peer) {
    mutex_lock(&s_state->mutex);
    peer->active = false;
    mutex_unlock(&s_state->mutex);
    if (peer->deviceAdded) {
        ble_peer_stop_remove(&peer->device);
        peer->deviceAdded = false;
    }
    mutex_lock(&s_state->mutex);
    s_state->peers[peer->slot] = nullptr;
    updateCentralActive();
    mutex_unlock(&s_state->mutex);
    if (peer->addressKnown) {
        fireProfileState(peer->addr, BT_PROFILE_STATE_IDLE);
    }
    tt::deleteObject(peer);
}

static void releasePeerTask(void* context) {
    auto* peer = static_cast<CentralPeer*>(context);
    mutex_lock(&s_state->mutex);
    const bool listed = isPeerListed(peer);
    mutex_unlock(&s_state->mutex);
    if (listed) {
        releasePeer(peer);
    }
}

static void releaseAllPeersTask(void*) {
    for (size_t i = 0; i < MAX_PEERS; i++) {
        mutex_lock(&s_state->mutex);
        CentralPeer* peer = s_state->peers[i];
        mutex_unlock(&s_state->mutex);
        if (peer != nullptr) {
            peer->client.connected.store(false);
            releasePeer(peer);
        }
    }
}

static int32_t workerMain(void*) {
    while (s_state->workerRunning.load()) {
        dispatcher_consume(s_state->dispatcher);
    }
    return 0;
}

static void stopWorkerTask(void*) {
    s_state->workerRunning.store(false);
}

/** Without a worker the work is dropped, as nothing would run it */
static bool dispatchToWorker(void (*work)(void*), void* context) {
    if (s_state->worker == nullptr) {
        return false;
    }
    return dispatcher_dispatch(s_state->dispatcher, context, work) == ERROR_NONE;
}

// endregion

// region GAP

static void lookupScannedPeer(const BtAddr addr, ble_addr_t* out_addr, char* out_name) {
    BleCtx* ctx = ble_get_ctx(s_state->bleDevice);
    xSemaphoreTake(ctx->scan_mutex, portMAX_DELAY);
    for (size_t i = 0; i < ctx->scan_count; i++) {
        if (memcmp(ctx->scan_results[i].addr, addr, BT_ADDR_LEN) == 0) {
            if (out_addr != nullptr) {
                out_addr->type = ctx->scan_addrs[i].type;
            }
            strcpy(out_name, ctx->scan_results[i].name);
            break;
        }
    }
    xSemaphoreGive(ctx->scan_mutex);
}

/** The peer of a connection to any of several peers: takes the address of the connection */
static bool assignAddress(CentralPeer* peer, uint16_t conn_handle) {
    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) != 0) {
        return false;
    }
    mutex_lock(&s_state->mutex);
    const bool duplicate = findPeerByAddress(desc.peer_id_addr.val) != nullptr;
    if (!duplicate) {
        memcpy(peer->addr, desc.peer_id_addr.val, BT_ADDR_LEN);
        peer->addressKnown = true;
    }
    mutex_unlock(&s_state->mutex);
    if (duplicate) {
        return false;
    }
    lookupScannedPeer(peer->addr, nullptr, peer->name);
    fireProfileState(peer->addr, BT_PROFILE_STATE_CONNECTING);
    return true;
}

static void onNotification(CentralPeer* peer, const ble_gap_event* event) {
    const uint16_t length = OS_MBUF_PKTLEN(event->notify_rx.om);
    if (length > sizeof(peer->notifyBuffer)) {
        return;
    }
    os_mbuf_copydata(event->notify_rx.om, 0, length, peer->notifyBuffer);
    mutex_lock(&s_state->mutex);
    if (peer->active) {
        ble_peer_notify(&peer->device, event->notify_rx.attr_handle, peer->notifyBuffer, length);
    }
    mutex_unlock(&s_state->mutex);
}

static int centralGapCb(ble_gap_event* event, void* arg) {
    if (!hostRunning()) {
        return 0;
    }
    auto* peer = static_cast<CentralPeer*>(arg);

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            s_state->connecting.store(false);
            s_state->connectingAny.store(false);
            if (event->connect.status == 0) {
                peer->client.connHandle.store(event->connect.conn_handle);
                peer->client.connected.store(true);
                if (!peer->addressKnown && !assignAddress(peer, event->connect.conn_handle)) {
                    terminate(peer);
                    break;
                }
                LOG_I(TAG, "%s connected (handle=%d)", peer->deviceName, event->connect.conn_handle);
                if (!dispatchToWorker(setupPeerTask, peer)) {
                    terminate(peer);
                }
            } else {
                LOG_W(TAG, "%s connect failed status=%d", peer->deviceName, event->connect.status);
                dispatchToWorker(releasePeerTask, peer);
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            LOG_I(TAG, "%s disconnected reason=%d", peer->deviceName, event->disconnect.reason);
            ble_pairing_forget(s_state->bleDevice, event->disconnect.conn.conn_handle);
            peer->client.connected.store(false);
            dispatchToWorker(releasePeerTask, peer);
            break;

        case BLE_GAP_EVENT_ENC_CHANGE:
            ble_pairing_forget(s_state->bleDevice, event->enc_change.conn_handle);
            if (event->enc_change.status == 0) {
                peer->client.encrypted.store(true);
                firePairResult(peer->addr, BT_PAIR_RESULT_SUCCESS);
            } else {
                LOG_W(TAG, "%s encryption failed status=%d", peer->deviceName, event->enc_change.status);
                firePairResult(peer->addr, BT_PAIR_RESULT_FAILED);
            }
            break;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            ble_pairing_on_passkey_action(s_state->bleDevice, event);
            break;

        case BLE_GAP_EVENT_NOTIFY_RX:
            onNotification(peer, event);
            break;

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            // The peripheral lost the bond, e.g. after pairing with another host
            ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        default:
            break;
    }
    return 0;
}

// endregion

// region Public functions

error_t ble_central_init(Device* device) {
    auto* state = tt::newObject<CentralState>();
    if (state == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    state->bleDevice = device;
    state->dispatcher = dispatcher_alloc();
    if (state->dispatcher == nullptr) {
        LOG_E(TAG, "failed to allocate dispatcher");
        tt::deleteObject(state);
        return ERROR_RESOURCE;
    }
    mutex_construct(&state->mutex);
    s_state = state;
    return ERROR_NONE;
}

void ble_central_start_worker() {
    if (s_state == nullptr || s_state->worker != nullptr) {
        return;
    }
    s_state->workerRunning.store(true);
    Thread* worker = thread_alloc_full("ble_central", WORKER_STACK_SIZE, workerMain, nullptr, tskNO_AFFINITY);
    if (worker == nullptr || thread_start(worker) != ERROR_NONE) {
        LOG_E(TAG, "failed to start worker");
        if (worker != nullptr) thread_free(worker);
        s_state->workerRunning.store(false);
        return;
    }
    s_state->worker = worker;
}

void ble_central_stop_worker() {
    if (s_state == nullptr || s_state->worker == nullptr) {
        return;
    }
    // After the work that is already queued, which can release peers too
    dispatcher_dispatch(s_state->dispatcher, nullptr, releaseAllPeersTask);
    dispatcher_dispatch(s_state->dispatcher, nullptr, stopWorkerTask);
    thread_join(s_state->worker, portMAX_DELAY, 10);
    thread_free(s_state->worker);
    s_state->worker = nullptr;
    s_state->connecting.store(false);
    s_state->connectingAny.store(false);
}

void ble_central_deinit() {
    if (s_state == nullptr) {
        return;
    }
    auto* state = s_state;
    s_stopping.store(true);
    mutex_lock(&state->mutex);
    for (auto* peer : state->peers) {
        if (peer != nullptr) {
            terminate(peer);
        }
    }
    mutex_unlock(&state->mutex);
    if (state->connecting.load()) {
        ble_gap_conn_cancel();
    }
    ble_central_stop_worker();
    dispatcher_free(state->dispatcher);
    mutex_destruct(&state->mutex);
    s_state = nullptr;
    s_stopping.store(false);
    tt::deleteObject(state);
}

static bool isWaitingForAnyPeer() {
    mutex_lock(&s_state->mutex);
    const bool waiting = std::any_of(std::begin(s_state->peers), std::end(s_state->peers), [](const CentralPeer* peer) {
        return peer != nullptr && !peer->addressKnown;
    });
    mutex_unlock(&s_state->mutex);
    return waiting;
}

void ble_central_cancel_connect_any() {
    if (!hostRunning() || !s_state->connectingAny.load()) {
        return;
    }
    ble_gap_conn_cancel();
    // The cancel completes with a connect event on the host task, and the worker releases the peer
    const TickType_t start = xTaskGetTickCount();
    while ((s_state->connecting.load() || isWaitingForAnyPeer()) && xTaskGetTickCount() - start < CANCEL_TIMEOUT) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/** Checks whether a connection can be made, and reserves it */
static error_t beginConnect(Device* device) {
    if (!hostRunning()) {
        return ERROR_INVALID_STATE;
    }
    if (ble_get_ctx(device)->radio_state.load() != BT_RADIO_STATE_ON) {
        LOG_W(TAG, "connect: radio not on");
        return ERROR_INVALID_STATE;
    }
    if (s_state->worker == nullptr) {
        LOG_W(TAG, "connect: no worker");
        return ERROR_RESOURCE;
    }
    if (s_state->connecting.exchange(true)) {
        LOG_W(TAG, "connect: another connection is being made");
        return ERROR_RESOURCE_BUSY;
    }
    return ERROR_NONE;
}

/**
 * Lists a new peer in a free slot.
 * @param[in] addr the address, or nullptr when it's one of several
 */
static error_t addPeer(const BtAddr addr, CentralPeer** out_peer) {
    auto* peer = tt::newObject<CentralPeer>();
    if (peer == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    peer->client.api = &NIMBLE_GATT_CLIENT;
    if (addr != nullptr) {
        memcpy(peer->addr, addr, BT_ADDR_LEN);
    } else {
        peer->addressKnown = false;
    }

    mutex_lock(&s_state->mutex);
    error_t error = ERROR_NONE;
    auto* free_slot = std::find(std::begin(s_state->peers), std::end(s_state->peers), nullptr);
    if (addr != nullptr && findPeerByAddress(addr) != nullptr) {
        error = ERROR_INVALID_STATE;
    } else if (free_slot == std::end(s_state->peers)) {
        error = ERROR_RESOURCE;
    } else {
        peer->slot = static_cast<uint8_t>(free_slot - std::begin(s_state->peers));
        snprintf(peer->deviceName, sizeof(peer->deviceName), "ble_peer%u", peer->slot);
        *free_slot = peer;
        updateCentralActive();
    }
    mutex_unlock(&s_state->mutex);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "connect: %s", error == ERROR_RESOURCE ? "too many connections" : "already connected");
        tt::deleteObject(peer);
        return error;
    }
    *out_peer = peer;
    return ERROR_NONE;
}

static void removePeer(CentralPeer* peer) {
    mutex_lock(&s_state->mutex);
    s_state->peers[peer->slot] = nullptr;
    updateCentralActive();
    mutex_unlock(&s_state->mutex);
    tt::deleteObject(peer);
}

error_t ble_central_connect(Device* device, const BtAddr addr) {
    ble_central_cancel_connect_any();
    error_t error = beginConnect(device);
    if (error != ERROR_NONE) {
        return error;
    }
    CentralPeer* peer = nullptr;
    error = addPeer(addr, &peer);
    if (error != ERROR_NONE) {
        s_state->connecting.store(false);
        return error;
    }
    ble_addr_t ble_addr = {};
    ble_addr.type = BLE_ADDR_PUBLIC;
    memcpy(ble_addr.val, addr, BT_ADDR_LEN);
    lookupScannedPeer(addr, &ble_addr, peer->name);

    // ble_gap_connect() is rejected while discovery is active
    if (ble_gap_disc_active()) {
        ble_gap_disc_cancel();
        ble_set_scan_active(device, false);
        BtEvent scan_finished = {};
        scan_finished.type = BT_EVENT_SCAN_FINISHED;
        ble_publish_event(device, scan_finished);
    }

    // The central role always uses the public address, so bonds with peripherals survive identity changes
    const int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &ble_addr, CONNECT_TIMEOUT_MS, nullptr, centralGapCb, peer);
    if (rc != 0) {
        LOG_W(TAG, "ble_gap_connect failed rc=%d", rc);
        removePeer(peer);
        s_state->connecting.store(false);
        // Fires IDLE so the service can start a new scan and retry
        fireProfileState(addr, BT_PROFILE_STATE_IDLE);
        return ERROR_RESOURCE;
    }
    LOG_I(TAG, "Connecting %s", peer->deviceName);
    fireProfileState(addr, BT_PROFILE_STATE_CONNECTING);
    return ERROR_NONE;
}

error_t ble_central_connect_any(Device* device, const BtAddr* addrs, size_t count) {
    if (!hostRunning()) {
        return ERROR_INVALID_STATE;
    }
    // A running scan finds the peers itself
    if (ble_gap_disc_active()) {
        return ERROR_RESOURCE_BUSY;
    }

    // The filter accept list needs the address types, which the bonds have
    ble_addr_t bonded[CONFIG_BT_NIMBLE_MAX_BONDS];
    int bonded_count = 0;
    if (ble_store_util_bonded_peers(bonded, &bonded_count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0) {
        return ERROR_RESOURCE;
    }
    std::vector<ble_addr_t> accepted;
    mutex_lock(&s_state->mutex);
    for (size_t i = 0; i < count; i++) {
        if (findPeerByAddress(addrs[i]) != nullptr) {
            continue;
        }
        for (int b = 0; b < bonded_count; b++) {
            if (memcmp(bonded[b].val, addrs[i], BT_ADDR_LEN) == 0) {
                accepted.push_back(bonded[b]);
                break;
            }
        }
    }
    mutex_unlock(&s_state->mutex);
    if (accepted.empty()) {
        return ERROR_NOT_FOUND;
    }

    error_t error = beginConnect(device);
    if (error != ERROR_NONE) {
        return error;
    }
    CentralPeer* peer = nullptr;
    error = addPeer(nullptr, &peer);
    if (error != ERROR_NONE) {
        s_state->connecting.store(false);
        return error;
    }
    int rc = ble_gap_wl_set(accepted.data(), static_cast<uint8_t>(accepted.size()));
    if (rc == 0) {
        s_state->connectingAny.store(true);
        rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, nullptr, centralGapCb, peer);
    }
    if (rc != 0) {
        LOG_W(TAG, "connect any failed rc=%d", rc);
        removePeer(peer);
        s_state->connectingAny.store(false);
        s_state->connecting.store(false);
        return ERROR_RESOURCE;
    }
    LOG_I(TAG, "Waiting for %u bonded peers", (unsigned)accepted.size());
    return ERROR_NONE;
}

error_t ble_central_disconnect(const BtAddr addr) {
    if (!hostRunning()) {
        return ERROR_INVALID_STATE;
    }
    mutex_lock(&s_state->mutex);
    CentralPeer* peer = findPeerByAddress(addr);
    error_t error = ERROR_NONE;
    if (peer == nullptr) {
        error = ERROR_NOT_FOUND;
    } else if (peer->client.connected.load()) {
        terminate(peer);
    } else {
        ble_gap_conn_cancel();
    }
    mutex_unlock(&s_state->mutex);
    return error;
}

// endregion

#endif // CONFIG_BT_NIMBLE_ENABLED
