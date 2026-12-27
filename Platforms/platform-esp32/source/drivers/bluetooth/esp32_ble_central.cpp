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
#include <tactility/driver.h>
#include <tactility/driver_event.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <host/ble_att.h>
#include <host/ble_store.h>

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

constexpr auto* TAG = "esp32_ble_central";

constexpr uint16_t UUID_HID_SERVICE = 0x1812;
constexpr auto WORKER_STACK_SIZE = 4096;
constexpr size_t MAX_PEERS = CONFIG_BT_NIMBLE_MAX_CONNECTIONS;
constexpr int32_t CONNECT_TIMEOUT_MS = 5000;
constexpr TickType_t DISCOVERY_TIMEOUT = pdMS_TO_TICKS(10000);
constexpr TickType_t CANCEL_TIMEOUT = pdMS_TO_TICKS(1000);
// A device whose driver can't stop when its peer disconnects is torn down again until then
constexpr TickType_t TEARDOWN_TIMEOUT = pdMS_TO_TICKS(5000);
constexpr TickType_t TEARDOWN_RETRY_INTERVAL = pdMS_TO_TICKS(50);
// Keeps a peer that connects but can't be used from being reconnected in a loop
constexpr TickType_t DRIVER_START_BACKOFF = pdMS_TO_TICKS(60000);
// A peer without a driver stays connected this long, for a driver that is loaded later
constexpr TickType_t UNBOUND_GRACE_PERIOD = pdMS_TO_TICKS(30000);
// Waiting for saved peers listens all the time at first, then about 2% of the time
constexpr int32_t CONNECT_ANY_FAST_MS = 30000;
constexpr uint16_t CONNECT_ANY_SLOW_SCAN_INTERVAL = BLE_GAP_SCAN_ITVL_MS(1280);
constexpr uint16_t CONNECT_ANY_SLOW_SCAN_WINDOW = BLE_GAP_SCAN_WIN_MS(30);
constexpr uint16_t ATT_WRITE_HEADER_SIZE = 3;
constexpr size_t DEVICE_NAME_SIZE = 16;
// The cached databases of bonded peers, under the data path
constexpr auto* DATABASE_CACHE_PARENT = "bluetooth";
constexpr auto* DATABASE_CACHE_DIRECTORY = "gatt";
constexpr long DATABASE_CACHE_MAX_SIZE = 16384;

// region Types

struct CentralPeer {
    GattClient client;
    BtAddr addr = {};
    // False while a connection to any of several peers is pending
    bool addressKnown = true;
    uint8_t slot = 0;
    // From device_create(), owned by the worker. Its release frees deviceHold.
    Device* device = nullptr;
    struct PeerDeviceHold* deviceHold = nullptr;
    // The central while the peer is listed, and each device until it is released. The last one frees the peer.
    std::atomic<int> owners {1};
    // Set while the device is started, guarded by CentralState::mutex so the NimBLE host task
    // doesn't pass a notification while the worker stops the device
    bool active = false;
    // Set while ble_gap_connect() for this peer runs
    std::atomic<bool> initiating {false};
    // The link is gone but the device can't be torn down yet. Guarded by CentralState::mutex.
    bool retiring = false;
    // Set before the bond is removed, so the link that is ending isn't used to pair again
    std::atomic<bool> bondLost {false};
    // No driver supports the peer, which stays connected until graceUntil. Owned by the worker.
    bool unbound = false;
    TickType_t graceUntil = 0;
    // The value handle of Service Changed, 0 when unknown
    std::atomic<uint16_t> serviceChangedHandle {0};
    char name[BT_NAME_MAX + 1] = {};
    char deviceName[DEVICE_NAME_SIZE] = {};
    BlePeerConfig config = {};
    // Only used by the NimBLE host task
    uint8_t notifyBuffer[GATT_MAX_ATTRIBUTE_SIZE] = {};
};

// The GATT database that the config of a device points to, moved here when the peer changed its services
struct RetiredDatabase {
    tt::std::vector<BleGattService> services;
    tt::std::vector<BleGattCharacteristic> characteristics;
    tt::std::vector<BleGattDescriptor> descriptors;
};

// The release context of a peer device
struct PeerDeviceHold {
    CentralPeer* peer = nullptr;
    RetiredDatabase* database = nullptr;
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
    // Set when the wait for any of several peers is cancelled, so it isn't continued
    std::atomic<bool> connectAnyCancelled {false};
    // The peers whose bond is known to be in the central bonds. Guarded by mutex.
    ble_addr_t savedBonds[CONFIG_BT_NIMBLE_MAX_BONDS] = {};
    size_t savedBondCount = 0;
    // Peers whose driver failed to start are left out of waits until then. Guarded by mutex.
    struct Backoff {
        BtAddr addr;
        TickType_t until;
    } backoffs[MAX_PEERS] = {};
};

static CentralState* s_state = nullptr;
// Set while the device stops. NimBLE still delivers callbacks then, such as the disconnects from stopping the host.
static std::atomic<bool> s_stopping {false};

static bool hostRunning() {
    return s_state != nullptr && !s_stopping.load();
}

// Connections only start while admission is open and not paused, see ble_central_close_admission()
static std::atomic<bool> s_admissionOpen {false};
static std::atomic<int> s_admissionPauses {0};
static std::atomic<int> s_admitted {0};

/** Counts a call that may start a connection for as long as it runs */
class Admission {
public:
    Admission() {
        s_admitted.fetch_add(1);
        admitted = s_admissionOpen.load() && s_admissionPauses.load() == 0;
    }
    ~Admission() {
        s_admitted.fetch_sub(1);
    }
    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;

    bool admitted = false;
};

// endregion

// region Peers

static bool isPeerListed(const CentralPeer* peer) {
    return std::find(std::begin(s_state->peers), std::end(s_state->peers), peer) != std::end(s_state->peers);
}

/** Must be called with the mutex held */
static void updateCentralActive() {
    const bool active = std::any_of(std::begin(s_state->peers), std::end(s_state->peers), [](const CentralPeer* peer) { return peer != nullptr && !peer->retiring; });
    ble_get_ctx(s_state->bleDevice)->central_active.store(active);
}

/** Must be called with the mutex held */
static CentralPeer* findPeerByAddress(const BtAddr addr) {
    for (auto* peer : s_state->peers) {
        if (peer != nullptr && peer->addressKnown && !peer->retiring && memcmp(peer->addr, addr, BT_ADDR_LEN) == 0) {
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

/** Takes the first value. Ends the procedure, so it doesn't complete a second time. */
static int onReadByUuid(uint16_t, const ble_gatt_error* error, ble_gatt_attr* attr, void* arg) {
    auto* op = static_cast<GattOp*>(arg);
    if (error->status == 0 && attr != nullptr) {
        const uint16_t length = OS_MBUF_PKTLEN(attr->om);
        if (length <= GATT_MAX_ATTRIBUTE_SIZE) {
            op->value.resize(length);
            os_mbuf_copydata(attr->om, 0, length, op->value.data());
        }
    }
    gatt_op_finish(op, toStatus(error->status));
    return BLE_HS_EDONE;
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

static GattStatus nimbleReadByUuid16(uint16_t conn, uint16_t uuid, GattOp* op) {
    const ble_uuid16_t value = BLE_UUID16_INIT(uuid);
    return toStatus(ble_gattc_read_by_uuid(conn, 1, 0xFFFF, &value.u, onReadByUuid, op));
}

static GattStatus nimbleWrite(uint16_t conn, uint16_t handle, const uint8_t* data, size_t length, GattOp* op) {
    ble_gatt_attr_fn* callback = op != nullptr ? onWrite : nullptr;
    if (length <= static_cast<size_t>(ble_att_mtu(conn) - ATT_WRITE_HEADER_SIZE)) {
        return toStatus(ble_gattc_write_flat(conn, handle, data, length, callback, op));
    }
    os_mbuf* om = ble_hs_mbuf_from_flat(data, length);
    if (om == nullptr) {
        return GattStatus::NoMemory;
    }
    return toStatus(ble_gattc_write_long(conn, handle, 0, om, callback, op));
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
    .read_by_uuid16 = nimbleReadByUuid16,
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

static void releaseRetiringPeers();

/** Must be called with the mutex held */
static void startBackoff(const BtAddr addr) {
    auto* oldest = &s_state->backoffs[0];
    for (auto& backoff : s_state->backoffs) {
        if (memcmp(backoff.addr, addr, BT_ADDR_LEN) == 0) {
            oldest = &backoff;
            break;
        }
        if (backoff.until < oldest->until) {
            oldest = &backoff;
        }
    }
    memcpy(oldest->addr, addr, BT_ADDR_LEN);
    oldest->until = xTaskGetTickCount() + DRIVER_START_BACKOFF;
}

/** Must be called with the mutex held */
static bool isBackingOff(const BtAddr addr) {
    const TickType_t now = xTaskGetTickCount();
    return std::any_of(std::begin(s_state->backoffs), std::end(s_state->backoffs), [&](const CentralState::Backoff& backoff) {
        return memcmp(backoff.addr, addr, BT_ADDR_LEN) == 0 && static_cast<int32_t>(backoff.until - now) > 0;
    });
}

/** Must be called with the mutex held */
static void endBackoff(const BtAddr addr) {
    for (auto& backoff : s_state->backoffs) {
        if (memcmp(backoff.addr, addr, BT_ADDR_LEN) == 0) {
            backoff = {};
        }
    }
}

// region Database cache
// The files are only accessed on the file operations task

struct CacheJob {
    BtAddr addr = {};
    tt::std::vector<uint8_t> data;
    bool result = false;
};

static bool getCachePath(const BtAddr addr, char* out_path, size_t size) {
    char data_path[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(data_path, sizeof(data_path)) != ERROR_NONE) {
        return false;
    }
    const int written = snprintf(out_path, size, "%s/%s/%s/%02x%02x%02x%02x%02x%02x.bin", data_path,
        DATABASE_CACHE_PARENT, DATABASE_CACHE_DIRECTORY, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    return written > 0 && static_cast<size_t>(written) < size;
}

static bool makeDirectory(const char* path) {
    return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static bool ensureCacheDirectory() {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(path, sizeof(path)) != ERROR_NONE) {
        return false;
    }
    const size_t length = strlen(path);
    int written = snprintf(path + length, sizeof(path) - length, "/%s", DATABASE_CACHE_PARENT);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(path) - length || !makeDirectory(path)) {
        return false;
    }
    const size_t parent_length = strlen(path);
    written = snprintf(path + parent_length, sizeof(path) - parent_length, "/%s", DATABASE_CACHE_DIRECTORY);
    return written > 0 && static_cast<size_t>(written) < sizeof(path) - parent_length && makeDirectory(path);
}

static void loadCacheWork(void* context) {
    auto* job = static_cast<CacheJob*>(context);
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (!getCachePath(job->addr, path, sizeof(path))) {
        return;
    }
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return;
    }
    long size = -1;
    if (fseek(file, 0, SEEK_END) == 0) {
        size = ftell(file);
    }
    if (size > 0 && size <= DATABASE_CACHE_MAX_SIZE && fseek(file, 0, SEEK_SET) == 0) {
        job->data.resize(static_cast<size_t>(size));
        job->result = fread(job->data.data(), 1, job->data.size(), file) == job->data.size();
    }
    fclose(file);
}

static void saveCacheWork(void* context) {
    auto* job = static_cast<CacheJob*>(context);
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (!ensureCacheDirectory() || !getCachePath(job->addr, path, sizeof(path))) {
        return;
    }
    FILE* file = fopen(path, "wb");
    if (file == nullptr) {
        return;
    }
    const bool written = fwrite(job->data.data(), 1, job->data.size(), file) == job->data.size();
    job->result = fclose(file) == 0 && written;
    if (!job->result) {
        remove(path);
    }
}

/** Frees the job, as nothing waits for it */
static void saveCacheInBackground(void* context) {
    auto* job = static_cast<CacheJob*>(context);
    saveCacheWork(job);
    if (!job->result) {
        LOG_W(TAG, "database not cached");
    }
    tt::deleteObject(job);
}

static void removeCacheWork(void* context) {
    auto* job = static_cast<CacheJob*>(context);
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (getCachePath(job->addr, path, sizeof(path))) {
        remove(path);
    }
    tt::deleteObject(job);
}

/** Removes the cached database of a peer. Doesn't wait, so it can be called on the NimBLE host task. */
static void forgetDatabase(const BtAddr addr) {
    auto* job = tt::newObject<CacheJob>();
    if (job == nullptr) {
        return;
    }
    memcpy(job->addr, addr, BT_ADDR_LEN);
    if (file_ops_queue(removeCacheWork, job, nullptr) != ERROR_NONE) {
        tt::deleteObject(job);
    }
}

/** The identity address of the peer, which keys its cached database */
static bool getIdentity(const CentralPeer* peer, ble_addr_t* out_addr) {
    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(peer->client.connHandle.load(), &desc) != 0) {
        return false;
    }
    *out_addr = desc.peer_id_addr;
    return true;
}

static bool isBonded(const ble_addr_t& addr) {
    ble_addr_t bonded[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(bonded, &count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0) {
        return false;
    }
    return std::any_of(bonded, bonded + count, [&addr](const ble_addr_t& candidate) {
        return ble_addr_cmp(&candidate, &addr) == 0;
    });
}

/**
 * Takes the database of the peer from its cache when that's still valid, or discovers it.
 * @param[out] out_from_cache whether the cached database is used
 */
static bool setUpDatabase(CentralPeer* peer, bool use_cache, bool* out_from_cache) {
    *out_from_cache = false;
    ble_addr_t identity;
    if (!getIdentity(peer, &identity)) {
        return false;
    }
    const bool bonded = isBonded(identity);
    CacheJob job;
    memcpy(job.addr, identity.val, BT_ADDR_LEN);
    if (!bonded) {
        // Left by a bond that was removed
        forgetDatabase(identity.val);
    } else if (use_cache && !ble_run_file_operation(loadCacheWork, &job)) {
        job.result = false;
    }
    const tt::std::vector<uint8_t>* cache = job.result ? &job.data : nullptr;
    if (gatt_client_restore_or_discover(&peer->client, cache, bonded, DISCOVERY_TIMEOUT, out_from_cache) != GattStatus::Ok) {
        return false;
    }
    LOG_I(TAG, "%s has %u services%s", peer->deviceName, (unsigned)peer->client.services.size(), *out_from_cache ? " (cached)" : "");
    // Known before the subscription, as a bonded peer can indicate a change right away
    peer->serviceChangedHandle.store(gatt_client_find_characteristic(&peer->client, GATT_UUID_SERVICE_CHANGED));
    gatt_client_subscribe_service_changed(&peer->client, DISCOVERY_TIMEOUT);
    return true;
}

/**
 * Caches the discovered database when the peer is bonded, which it may have become after the discovery.
 * Doesn't wait for the file to be written.
 */
static void saveDatabase(CentralPeer* peer) {
    ble_addr_t identity;
    if (!getIdentity(peer, &identity) || !isBonded(identity)) {
        return;
    }
    auto* job = tt::newObject<CacheJob>();
    if (job == nullptr) {
        return;
    }
    memcpy(job->addr, identity.val, BT_ADDR_LEN);
    job->data = gatt_client_save_database(&peer->client);
    if (file_ops_queue(saveCacheInBackground, job, nullptr) != ERROR_NONE) {
        LOG_W(TAG, "%s: database not cached", peer->deviceName);
        tt::deleteObject(job);
    }
}

// endregion

static bool hasDriver(const CentralPeer* peer) {
    std::vector<BleUuid> services;
    services.reserve(peer->client.services.size());
    for (const auto& service : peer->client.services) {
        services.push_back(service.uuid);
    }
    return ble_peer_is_supported(services.data(), services.size());
}

static void putPeer(CentralPeer* peer) {
    if (peer->owners.fetch_sub(1) == 1) {
        tt::deleteObject(peer);
    }
}

static void releaseDevice(void* context) {
    auto* hold = static_cast<PeerDeviceHold*>(context);
    CentralPeer* peer = hold->peer;
    if (hold->database != nullptr) {
        tt::deleteObject(hold->database);
    }
    tt::deleteObject(hold);
    putPeer(peer);
}

/** Creates the device of the peer, which owns the peer until it is released */
static error_t createDevice(CentralPeer* peer) {
    auto* hold = tt::newObject<PeerDeviceHold>();
    if (hold == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    hold->peer = peer;
    const error_t error = device_create(s_state->bleDevice, peer->deviceName, &peer->config, sizeof(peer->config), &peer->device);
    if (error != ERROR_NONE) {
        tt::deleteObject(hold);
        return error;
    }
    peer->owners.fetch_add(1);
    peer->deviceHold = hold;
    device_set_release(peer->device, releaseDevice, hold);
    return ERROR_NONE;
}

/** Disconnects a peer that isn't connected automatically for a while */
static void disconnectWithBackoff(CentralPeer* peer) {
    mutex_lock(&s_state->mutex);
    startBackoff(peer->addr);
    mutex_unlock(&s_state->mutex);
    terminate(peer);
}

static bool hasHidService(const CentralPeer* peer) {
    BleUuid uuid;
    ble_uuid_from_16(UUID_HID_SERVICE, &uuid);
    return std::any_of(peer->client.services.begin(), peer->client.services.end(), [&uuid](const BleGattService& service) {
        return ble_uuid_equals(&service.uuid, &uuid);
    });
}

/** Binds the peer to a driver. A peer without one stays connected for a grace period. */
static void addDevice(CentralPeer* peer) {
    if (!hasDriver(peer)) {
        if (!peer->unbound) {
            peer->unbound = true;
            peer->graceUntil = xTaskGetTickCount() + UNBOUND_GRACE_PERIOD;
            LOG_I(TAG, "%s has no driver, waiting for one", peer->deviceName);
        }
        return;
    }
    peer->unbound = false;

    // HID over GATT requires encryption, also when the peer doesn't ask for it
    if (hasHidService(peer) && !peer->client.encrypted.load() && !gatt_client_secure(&peer->client)) {
        LOG_W(TAG, "%s has HID without encryption, disconnecting", peer->deviceName);
        disconnectWithBackoff(peer);
        return;
    }

    peer->config.name = peer->name;
    memcpy(peer->config.addr, peer->addr, BT_ADDR_LEN);
    peer->config.services = peer->client.services.data();
    peer->config.service_count = peer->client.services.size();
    peer->config.transport = &GATT_CLIENT_TRANSPORT;
    peer->config.transport_context = &peer->client;

    error_t error = createDevice(peer);
    if (error == ERROR_NONE) {
        error = ble_peer_add_start(peer->device);
        // A rollback that didn't finish leaves the device for the release to tear down
        if (error != ERROR_NONE && device_destroy(peer->device) == ERROR_NONE) {
            peer->device = nullptr;
            peer->deviceHold = nullptr;
        }
    }
    if (error != ERROR_NONE) {
        LOG_W(TAG, "%s not added: %s, disconnecting", peer->deviceName, error_to_string(error));
        disconnectWithBackoff(peer);
        return;
    }
    // The disconnect clears connected with the mutex held, and its release runs after this task
    mutex_lock(&s_state->mutex);
    const bool connected = peer->client.connected.load();
    peer->active = connected;
    endBackoff(peer->addr);
    mutex_unlock(&s_state->mutex);
    if (connected) {
        fireProfileState(peer->addr, BT_PROFILE_STATE_CONNECTED);
    }
}

static bool isListedAndConnected(CentralPeer* peer) {
    mutex_lock(&s_state->mutex);
    const bool listed = isPeerListed(peer) && !peer->retiring;
    mutex_unlock(&s_state->mutex);
    return listed && peer->client.connected.load();
}

static void setupPeerTask(void* context) {
    releaseRetiringPeers();
    auto* peer = static_cast<CentralPeer*>(context);
    if (!isListedAndConnected(peer)) {
        return;
    }
    // Only the bonded peer has the keys, so this proves that it isn't another one with its address
    ble_addr_t identity;
    const bool bonded = getIdentity(peer, &identity) && isBonded(identity);
    if (peer->bondLost.load() || (bonded && !gatt_client_secure(&peer->client))) {
        LOG_W(TAG, "%s is bonded but not encrypted, disconnecting", peer->deviceName);
        disconnectWithBackoff(peer);
        return;
    }
    gatt_client_exchange_mtu(&peer->client, DISCOVERY_TIMEOUT);
    bool from_cache = false;
    if (!setUpDatabase(peer, true, &from_cache)) {
        terminate(peer);
        return;
    }
    addDevice(peer);
    if (!from_cache) {
        saveDatabase(peer);
    }
}

/** Stops and removes the device, resuming after the steps that succeeded before. The peer keeps its reference. */
static error_t tearDownDevice(Device* device) {
    return device_stop_remove(device);
}

/** Releases the reference to the removed device */
static void putDevice(CentralPeer* peer) {
    Device* device = peer->device;
    peer->device = nullptr;
    peer->deviceHold = nullptr;
    device_put(device);
}

/** Tears the device down, and tries again while its driver can't stop */
static error_t tearDownDeviceWithRetry(Device* device) {
    const TickType_t start = xTaskGetTickCount();
    error_t error = tearDownDevice(device);
    while (error != ERROR_NONE && xTaskGetTickCount() - start < TEARDOWN_TIMEOUT) {
        vTaskDelay(TEARDOWN_RETRY_INTERVAL);
        error = tearDownDevice(device);
    }
    return error;
}

/**
 * Tears the device of the peer down and frees the peer. A peer whose device can't be torn down
 * keeps its slot as retiring, and a later release tries again.
 */
static void releasePeer(CentralPeer* peer) {
    mutex_lock(&s_state->mutex);
    peer->active = false;
    const bool wasRetiring = peer->retiring;
    mutex_unlock(&s_state->mutex);
    if (peer->device != nullptr) {
        const error_t error = wasRetiring ? tearDownDevice(peer->device) : tearDownDeviceWithRetry(peer->device);
        if (error != ERROR_NONE) {
            if (!wasRetiring) {
                LOG_E(TAG, "%s can't be removed yet: %s", peer->deviceName, error_to_string(error));
                mutex_lock(&s_state->mutex);
                peer->retiring = true;
                updateCentralActive();
                mutex_unlock(&s_state->mutex);
                if (peer->addressKnown) {
                    fireProfileState(peer->addr, BT_PROFILE_STATE_IDLE);
                }
            }
            return;
        }
    }
    mutex_lock(&s_state->mutex);
    s_state->peers[peer->slot] = nullptr;
    updateCentralActive();
    mutex_unlock(&s_state->mutex);
    if (peer->addressKnown && !wasRetiring) {
        fireProfileState(peer->addr, BT_PROFILE_STATE_IDLE);
    }
    if (peer->device != nullptr) {
        putDevice(peer);
    }
    putPeer(peer);
}

/** Tries again to free the peers that are retiring */
static void releaseRetiringPeers() {
    for (size_t i = 0; i < MAX_PEERS; i++) {
        mutex_lock(&s_state->mutex);
        CentralPeer* peer = s_state->peers[i];
        const bool retiring = peer != nullptr && peer->retiring;
        mutex_unlock(&s_state->mutex);
        if (retiring) {
            releasePeer(peer);
        }
    }
}

static void releasePeerTask(void* context) {
    releaseRetiringPeers();
    auto* peer = static_cast<CentralPeer*>(context);
    mutex_lock(&s_state->mutex);
    const bool listed = isPeerListed(peer);
    mutex_unlock(&s_state->mutex);
    if (listed) {
        releasePeer(peer);
    }
}

/** The peer changed its database: removes the device, and adds it again after a discovery */
static void serviceChangedTask(void* context) {
    auto* peer = static_cast<CentralPeer*>(context);
    if (!isListedAndConnected(peer)) {
        return;
    }
    LOG_I(TAG, "%s changed its services", peer->deviceName);
    peer->serviceChangedHandle.store(0);
    if (peer->device != nullptr) {
        mutex_lock(&s_state->mutex);
        peer->active = false;
        mutex_unlock(&s_state->mutex);
        const error_t error = tearDownDeviceWithRetry(peer->device);
        if (error != ERROR_NONE) {
            // The release after the disconnect tears it down
            LOG_W(TAG, "%s can't be removed: %s, disconnecting", peer->deviceName, error_to_string(error));
            terminate(peer);
            return;
        }
        // Holders of the removed device keep the database that its config points to
        auto* database = tt::newObject<RetiredDatabase>();
        if (database == nullptr) {
            // The database stays in the client, and the release after the disconnect frees the peer
            putDevice(peer);
            terminate(peer);
            return;
        }
        database->services = std::move(peer->client.services);
        database->characteristics = std::move(peer->client.characteristics);
        database->descriptors = std::move(peer->client.descriptors);
        peer->deviceHold->database = database;
        peer->client.services = {};
        peer->client.characteristics = {};
        peer->client.descriptors = {};
        putDevice(peer);
    }
    bool from_cache = false;
    if (!setUpDatabase(peer, false, &from_cache)) {
        terminate(peer);
        return;
    }
    addDevice(peer);
    saveDatabase(peer);
}

/** Binds the peers without a driver again, after a driver was added */
static void bindUnboundPeersTask(void*) {
    for (size_t i = 0; i < MAX_PEERS; i++) {
        mutex_lock(&s_state->mutex);
        CentralPeer* peer = s_state->peers[i];
        const bool unbound = peer != nullptr && peer->unbound;
        mutex_unlock(&s_state->mutex);
        // A peer whose grace period ended is left for endGracePeriods()
        if (unbound && peer->client.connected.load() && static_cast<int32_t>(peer->graceUntil - xTaskGetTickCount()) > 0) {
            addDevice(peer);
        }
    }
}

/**
 * Disconnects the peers that got no driver within their grace period.
 * @return the time until the next grace period ends
 */
static TickType_t endGracePeriods() {
    TickType_t next = portMAX_DELAY;
    const TickType_t now = xTaskGetTickCount();
    for (size_t i = 0; i < MAX_PEERS; i++) {
        // Only the worker frees a peer that is unbound
        mutex_lock(&s_state->mutex);
        CentralPeer* peer = s_state->peers[i];
        const bool unbound = peer != nullptr && peer->unbound;
        mutex_unlock(&s_state->mutex);
        if (!unbound) {
            continue;
        }
        const auto remaining = static_cast<int32_t>(peer->graceUntil - now);
        if (remaining > 0) {
            next = std::min(next, static_cast<TickType_t>(remaining));
            continue;
        }
        peer->unbound = false;
        LOG_I(TAG, "%s got no driver, disconnecting", peer->deviceName);
        disconnectWithBackoff(peer);
    }
    return next;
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
        dispatcher_consume_timed(s_state->dispatcher, endGracePeriods());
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
    const uint16_t service_changed = peer->serviceChangedHandle.load();
    if (service_changed != 0 && event->notify_rx.attr_handle == service_changed && event->notify_rx.indication) {
        // Here, as the peer can disconnect before the worker runs
        ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->notify_rx.conn_handle, &desc) == 0) {
            forgetDatabase(desc.peer_id_addr.val);
        }
        dispatchToWorker(serviceChangedTask, peer);
        return;
    }
    const uint16_t length = OS_MBUF_PKTLEN(event->notify_rx.om);
    if (length > sizeof(peer->notifyBuffer)) {
        return;
    }
    os_mbuf_copydata(event->notify_rx.om, 0, length, peer->notifyBuffer);
    mutex_lock(&s_state->mutex);
    if (peer->active) {
        ble_peer_notify(peer->device, event->notify_rx.attr_handle, peer->notifyBuffer, length);
    }
    mutex_unlock(&s_state->mutex);
}

static int centralGapCb(ble_gap_event* event, void* arg);

/**
 * The peripheral doesn't have the keys of the bond anymore, e.g. after pairing with another host, or it isn't
 * the bonded one. Forgets it, so that it only pairs again when the user connects it.
 */
static void dropLostBond(CentralPeer* peer, uint16_t conn_handle) {
    ble_gap_conn_desc desc;
    ble_addr_t bonded;
    if (ble_gap_conn_find(conn_handle, &desc) == 0 && ble_bonds_find(desc.peer_id_addr.val, &bonded)) {
        LOG_W(TAG, "%s lost its bond", peer->deviceName);
        peer->bondLost.store(true);
        // It may have changed its database while it had no bond
        forgetDatabase(desc.peer_id_addr.val);
        if (ble_bonds_remove(desc.peer_id_addr.val, false)) {
            firePairResult(peer->addr, BT_PAIR_RESULT_BOND_LOST);
        } else {
            // The device stays saved, so this is tried again at the next connection
            LOG_E(TAG, "%s: could not remove the bond", peer->deviceName);
        }
    }
    terminate(peer);
}

/** Connects to the first peer of the filter accept list that advertises */
static int connectToAcceptList(CentralPeer* peer, bool fast) {
    ble_gap_conn_params params = {};
    params.scan_itvl = fast ? BLE_GAP_SCAN_FAST_INTERVAL_MIN : CONNECT_ANY_SLOW_SCAN_INTERVAL;
    params.scan_window = fast ? BLE_GAP_SCAN_FAST_WINDOW : CONNECT_ANY_SLOW_SCAN_WINDOW;
    params.itvl_min = BLE_GAP_INITIAL_CONN_ITVL_MIN;
    params.itvl_max = BLE_GAP_INITIAL_CONN_ITVL_MAX;
    params.latency = BLE_GAP_INITIAL_CONN_LATENCY;
    params.supervision_timeout = BLE_GAP_INITIAL_SUPERVISION_TIMEOUT;
    params.min_ce_len = BLE_GAP_INITIAL_CONN_MIN_CE_LEN;
    params.max_ce_len = BLE_GAP_INITIAL_CONN_MAX_CE_LEN;
    const int32_t duration = fast ? CONNECT_ANY_FAST_MS : BLE_HS_FOREVER;
    return ble_gap_connect(BLE_OWN_ADDR_PUBLIC, nullptr, duration, &params, centralGapCb, peer);
}

static int centralGapCb(ble_gap_event* event, void* arg) {
    if (!hostRunning()) {
        return 0;
    }
    auto* peer = static_cast<CentralPeer*>(arg);

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            peer->initiating.store(false);
            // The fast period of a wait for saved peers ended
            if (event->connect.status == BLE_HS_ETIMEOUT && !peer->addressKnown &&
                !s_state->connectAnyCancelled.load() && s_admissionOpen.load() && s_admissionPauses.load() == 0) {
                peer->initiating.store(true);
                const int rc = connectToAcceptList(peer, false);
                if (rc == 0) {
                    break;
                }
                peer->initiating.store(false);
                LOG_W(TAG, "connect any slow failed rc=%d", rc);
            }
            // The link is known before the connection attempt ends, for ble_central_disconnect_all()
            if (event->connect.status == 0) {
                peer->client.connHandle.store(event->connect.conn_handle);
                peer->client.connected.store(true);
            }
            s_state->connecting.store(false);
            s_state->connectingAny.store(false);
            if (event->connect.status == 0) {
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
            mutex_lock(&s_state->mutex);
            peer->client.connected.store(false);
            mutex_unlock(&s_state->mutex);
            dispatchToWorker(releasePeerTask, peer);
            break;

        case BLE_GAP_EVENT_ENC_CHANGE:
            ble_pairing_forget(s_state->bleDevice, event->enc_change.conn_handle);
            if (event->enc_change.status == 0) {
                peer->client.encrypted.store(true);
                // The bond is used under every identity
                ble_gap_conn_desc desc;
                if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 && desc.sec_state.bonded) {
                    ble_central_bonds_save(&desc.peer_id_addr);
                }
                firePairResult(peer->addr, BT_PAIR_RESULT_SUCCESS);
            } else {
                LOG_W(TAG, "%s encryption failed status=%d", peer->deviceName, event->enc_change.status);
                firePairResult(peer->addr, BT_PAIR_RESULT_FAILED);
                if (event->enc_change.status == BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING)) {
                    dropLostBond(peer, event->enc_change.conn_handle);
                }
                peer->client.securityFailed.store(true);
            }
            break;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            ble_pairing_on_passkey_action(s_state->bleDevice, event);
            break;

        case BLE_GAP_EVENT_NOTIFY_RX:
            onNotification(peer, event);
            break;

        case BLE_GAP_EVENT_REPEAT_PAIRING:
            // Only the user removes a bond to pair again
            return BLE_GAP_REPEAT_PAIRING_IGNORE;

        default:
            break;
    }
    return 0;
}

// endregion

// region Driver events

// Set while the central state exists
static EventSubscription* s_driverSubscription = nullptr;

static bool isPeerDriver(const Driver* driver) {
    constexpr size_t prefix_length = sizeof(BLE_PEER_COMPATIBLE_SERVICE_PREFIX) - 1;
    for (const char** compatible = driver->compatible; compatible != nullptr && *compatible != nullptr; compatible++) {
        if (strncmp(*compatible, BLE_PEER_COMPATIBLE_SERVICE_PREFIX, prefix_length) == 0) {
            return true;
        }
    }
    return false;
}

static void onDriverEvent(const void*, const void* data, size_t, void*) {
    const auto& [driver, event] = *static_cast<const DriverEventInfo*>(data);
    if (event == DRIVER_EVENT_ADDED && isPeerDriver(driver)) {
        dispatchToWorker(bindUnboundPeersTask, nullptr);
    }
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
    const error_t error = event_subscribe_callback(driver_event_channel(), nullptr, onDriverEvent, nullptr, &s_driverSubscription);
    if (error != ERROR_NONE) {
        s_state = nullptr;
        mutex_destruct(&state->mutex);
        dispatcher_free(state->dispatcher);
        tt::deleteObject(state);
    }
    return error;
}

bool ble_central_start_worker() {
    if (s_state == nullptr) {
        return false;
    }
    // The host task and a connect can start it at the same time
    mutex_lock(&s_state->mutex);
    bool running = s_state->worker != nullptr;
    if (!running) {
        s_state->workerRunning.store(true);
        Thread* worker = thread_alloc_full("ble_central", WORKER_STACK_SIZE, workerMain, nullptr, tskNO_AFFINITY);
        if (worker != nullptr) {
            thread_set_stack_external(worker, true);
        }
        if (worker != nullptr && thread_start(worker) == ERROR_NONE) {
            s_state->worker = worker;
            running = true;
        } else {
            LOG_E(TAG, "failed to start worker");
            if (worker != nullptr) thread_free(worker);
            s_state->workerRunning.store(false);
        }
    }
    mutex_unlock(&s_state->mutex);
    return running;
}

void ble_central_open_admission() {
    s_admissionOpen.store(true);
}

static bool waitForAdmitted() {
    const TickType_t start = xTaskGetTickCount();
    while (s_admitted.load() > 0) {
        if (xTaskGetTickCount() - start >= 2 * CANCEL_TIMEOUT) {
            LOG_W(TAG, "A connection is still being started");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

bool ble_central_close_admission() {
    s_admissionOpen.store(false);
    return waitForAdmitted();
}

bool ble_central_pause_admission() {
    s_admissionPauses.fetch_add(1);
    return waitForAdmitted();
}

void ble_central_resume_admission() {
    s_admissionPauses.fetch_sub(1);
}

bool ble_central_disconnect_all() {
    if (!hostRunning()) {
        return true;
    }
    ble_central_cancel_connect_any(true);
    const auto is_linked = [] {
        const bool linked_before = s_state->connecting.load();
        if (linked_before) {
            ble_gap_conn_cancel();
        }
        bool linked = linked_before;
        mutex_lock(&s_state->mutex);
        for (CentralPeer* peer : s_state->peers) {
            if (peer != nullptr && peer->client.connected.load()) {
                terminate(peer);
                linked = true;
            }
        }
        mutex_unlock(&s_state->mutex);
        return linked;
    };
    const TickType_t start = xTaskGetTickCount();
    while (is_linked()) {
        if (xTaskGetTickCount() - start >= 2 * CANCEL_TIMEOUT) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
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
    // The NimBLE host passes the central state to its callbacks until it stopped
    if (ble_get_ctx(s_state->bleDevice)->radio_state.load() != BT_RADIO_STATE_OFF) {
        LOG_E(TAG, "deinit while the radio isn't off");
    }
    event_unsubscribe(s_driverSubscription);
    s_driverSubscription = nullptr;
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

void ble_central_cancel_connect_any(bool notify) {
    if (!hostRunning() || !s_state->connectingAny.load()) {
        return;
    }
    // Before the cancel, so a fast period that ends at the same time isn't continued slowly
    s_state->connectAnyCancelled.store(true);
    ble_gap_conn_cancel();
    // The cancel completes with a connect event on the host task, and the worker releases the peer
    const TickType_t start = xTaskGetTickCount();
    while ((s_state->connecting.load() || isWaitingForAnyPeer()) && xTaskGetTickCount() - start < CANCEL_TIMEOUT) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (notify) {
        // A central IDLE without an address tells that no peer is waited for anymore
        const BtAddr none = {};
        fireProfileState(none, BT_PROFILE_STATE_IDLE);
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
    if (s_state->connecting.exchange(true)) {
        LOG_W(TAG, "connect: another connection is being made");
        return ERROR_RESOURCE_BUSY;
    }
    // Starting it when the radio came up may have failed
    if (!ble_central_start_worker()) {
        LOG_W(TAG, "connect: no worker");
        s_state->connecting.store(false);
        return ERROR_RESOURCE;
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

    // An active peripheral profile keeps one connection for its host
    const BleCtx* ctx = ble_get_ctx(s_state->bleDevice);
    const size_t reserved = (ctx->hid_active.load() || ctx->spp_active.load() || ctx->midi_active.load()) ? 1 : 0;

    mutex_lock(&s_state->mutex);
    error_t error = ERROR_NONE;
    auto* free_slot = std::find(std::begin(s_state->peers), std::end(s_state->peers), nullptr);
    const size_t used = MAX_PEERS - static_cast<size_t>(std::count(std::begin(s_state->peers), std::end(s_state->peers), nullptr));
    if (addr != nullptr && findPeerByAddress(addr) != nullptr) {
        error = ERROR_INVALID_STATE;
    } else if (free_slot == std::end(s_state->peers) || used + reserved >= MAX_PEERS) {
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
    putPeer(peer);
}

error_t ble_central_connect(Device* device, const BtAddr addr) {
    const Admission admission;
    if (!admission.admitted) {
        return ERROR_INVALID_STATE;
    }
    ble_central_cancel_connect_any(false);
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
    // A device that advertises the address of a bonded peer with another type would pair as a new one
    ble_bonds_find(addr, &ble_addr);

    // ble_gap_connect() is rejected while discovery is active
    if (ble_gap_disc_active()) {
        ble_gap_disc_cancel();
        ble_set_scan_active(device, false);
        BtEvent scan_finished = {};
        scan_finished.type = BT_EVENT_SCAN_FINISHED;
        ble_publish_event(device, scan_finished);
    }

    // The central role always uses the public address, so bonds with peripherals survive identity changes
    peer->initiating.store(true);
    const int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &ble_addr, CONNECT_TIMEOUT_MS, nullptr, centralGapCb, peer);
    if (rc != 0) {
        peer->initiating.store(false);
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

/**
 * Copies the bonds that aren't known to be in the central bonds. Bonds from before the central
 * bonds existed are only in the set of the active identity.
 */
static void saveBonds(const std::vector<ble_addr_t>& peers) {
    struct Job {
        std::vector<ble_addr_t> addrs;
        std::vector<bool> saved;
    } job;
    mutex_lock(&s_state->mutex);
    for (const ble_addr_t& addr : peers) {
        const ble_addr_t* begin = s_state->savedBonds;
        const bool known = std::any_of(begin, begin + s_state->savedBondCount, [&addr](const ble_addr_t& saved) {
            return ble_addr_cmp(&saved, &addr) == 0;
        });
        if (!known) {
            job.addrs.push_back(addr);
        }
    }
    mutex_unlock(&s_state->mutex);
    if (job.addrs.empty()) {
        return;
    }
    job.saved.assign(job.addrs.size(), false);
    const bool ran = ble_run_file_operation([](void* context) {
        auto* save = static_cast<Job*>(context);
        for (size_t i = 0; i < save->addrs.size(); i++) {
            save->saved[i] = ble_central_bonds_save(&save->addrs[i]);
        }
    }, &job);
    if (!ran) {
        return;
    }
    mutex_lock(&s_state->mutex);
    for (size_t i = 0; i < job.addrs.size(); i++) {
        if (job.saved[i] && s_state->savedBondCount < CONFIG_BT_NIMBLE_MAX_BONDS) {
            s_state->savedBonds[s_state->savedBondCount++] = job.addrs[i];
        }
    }
    mutex_unlock(&s_state->mutex);
}

error_t ble_central_connect_any(Device* device, const BtAddr* addrs, size_t count) {
    const Admission admission;
    if (!hostRunning() || !admission.admitted) {
        return ERROR_INVALID_STATE;
    }
    // A running scan finds the peers itself
    if (ble_gap_disc_active()) {
        return ERROR_RESOURCE_BUSY;
    }
    // A new list replaces the one that is waited for
    ble_central_cancel_connect_any(false);

    // The filter accept list needs the address types. Only those of bonded peers are known.
    ble_addr_t bonded[CONFIG_BT_NIMBLE_MAX_BONDS];
    int bonded_count = 0;
    if (ble_store_util_bonded_peers(bonded, &bonded_count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0) {
        return ERROR_RESOURCE;
    }
    std::vector<ble_addr_t> accepted;
    std::vector<ble_addr_t> accepted_bonds;
    mutex_lock(&s_state->mutex);
    for (size_t i = 0; i < count; i++) {
        if (findPeerByAddress(addrs[i]) != nullptr || isBackingOff(addrs[i])) {
            continue;
        }
        const auto bond = std::find_if(bonded, bonded + bonded_count, [&](const ble_addr_t& candidate) {
            return memcmp(candidate.val, addrs[i], BT_ADDR_LEN) == 0;
        });
        if (bond != bonded + bonded_count) {
            accepted.push_back(*bond);
            accepted_bonds.push_back(*bond);
        } else {
            for (const uint8_t type : { BLE_ADDR_PUBLIC, BLE_ADDR_RANDOM }) {
                ble_addr_t candidate = {};
                candidate.type = type;
                memcpy(candidate.val, addrs[i], BT_ADDR_LEN);
                accepted.push_back(candidate);
            }
        }
    }
    mutex_unlock(&s_state->mutex);
    if (accepted.empty()) {
        return ERROR_NOT_FOUND;
    }
    if (accepted.size() > CONFIG_BT_NIMBLE_WHITELIST_SIZE) {
        LOG_W(TAG, "Too many peers to wait for");
        return ERROR_RESOURCE;
    }
    saveBonds(accepted_bonds);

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
        s_state->connectAnyCancelled.store(false);
        s_state->connectingAny.store(true);
        peer->initiating.store(true);
        rc = connectToAcceptList(peer, true);
    }
    if (rc != 0) {
        peer->initiating.store(false);
        LOG_W(TAG, "connect any failed rc=%d", rc);
        removePeer(peer);
        s_state->connectingAny.store(false);
        s_state->connecting.store(false);
        return ERROR_RESOURCE;
    }
    LOG_I(TAG, "Waiting for saved peers (%u addresses)", (unsigned)accepted.size());
    return ERROR_NONE;
}

error_t ble_central_get_connected_peers(BtAddr* out, size_t* count) {
    if (!hostRunning()) {
        *count = 0;
        return ERROR_NONE;
    }
    size_t written = 0;
    mutex_lock(&s_state->mutex);
    for (const auto* peer : s_state->peers) {
        if (written < *count && peer != nullptr && peer->active && peer->client.connected.load()) {
            memcpy(out[written], peer->addr, BT_ADDR_LEN);
            written++;
        }
    }
    mutex_unlock(&s_state->mutex);
    *count = written;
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
    } else if (peer->initiating.load()) {
        ble_gap_conn_cancel();
    }
    mutex_unlock(&s_state->mutex);
    return error;
}

// endregion

#endif // CONFIG_BT_NIMBLE_ENABLED
