// SPDX-License-Identifier: GPL-3.0-only
#include <mesh_meshtastic/meshtastic_backend.h>
#include <mesh_meshtastic/meshtastic_protocol.h>

#include <mesh/backend.h>
#include <mesh/random.h>
#include <mesh/tx_queue.h>

#include <tactility/Memory.hpp>
#include <tactility/std/deque.hpp>
#include <tactility/std/map.hpp>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <tactility/filesystem/file.h>
#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/time.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <utility>

constexpr auto* TAG = "meshtastic";

namespace {

constexpr size_t MAX_CHANNELS = 8;
constexpr size_t SEEN_PACKETS_LIMIT = 64;
constexpr size_t TX_QUEUE_LIMIT = 16;
constexpr size_t MAX_KNOWN_NAMES = 128;
/** The names of the nodes that were heard most recently are kept across restarts */
constexpr size_t MAX_STORED_NAMES = 50;
/** The packets of other nodes that wait to be sent on */
constexpr size_t PENDING_REBROADCASTS_LIMIT = 8;
/** Meshtastic's contention window: 2^3 to 2^8 slots, from the weakest to the strongest signal */
constexpr int CONTENTION_WINDOW_MIN = 3;
constexpr int CONTENTION_WINDOW_MAX = 8;
constexpr float CONTENTION_SNR_MIN = -20.0f;
constexpr float CONTENTION_SNR_MAX = 10.0f;
constexpr size_t MAX_KNOWN_KEYS = 128;
constexpr uint64_t KEY_REQUEST_INTERVAL_MS = 60 * 1000;
constexpr uint64_t NODE_INFO_REPLY_INTERVAL_MS = 30 * 1000;
constexpr uint64_t NODE_INFO_INTERVAL_MS = 3ULL * 3600 * 1000;
/** How long a direct message waits for the public key of its recipient */
constexpr uint64_t KEY_TIMEOUT_MS = 2 * 60 * 1000;
/** How often a direct message is sent again, like Meshtastic firmware does */
constexpr uint8_t MAX_RETRIES = 2;
/** The time that nodes get to handle a packet, on top of the airtime and the delays before they send. The same as in Meshtastic firmware. */
constexpr uint32_t PROCESSING_TIME_MS = 4500;
constexpr size_t DIRECT_SENDS_LIMIT = 32;
/** The failed direct messages that a late acknowledgement can still mark as delivered */
constexpr size_t FAILED_SENDS_LIMIT = 16;
/** Seconds since the Unix epoch below which the clock wasn't set */
constexpr int64_t MIN_VALID_WALL_TIME = 1700000000;
/** A node is answered with this node's position at most this often, like Meshtastic firmware does */
constexpr uint64_t POSITION_REPLY_INTERVAL_MS = 3 * 60 * 1000;
/** The telemetry requests that wait for an answer. Older ones are given up. */
constexpr size_t PENDING_TELEMETRY_LIMIT = 8;
constexpr auto* DEFAULT_CHANNEL_NAME = "LongFast";
constexpr int32_t MAX_RADIO_POWER = 22;

/** Meshtastic's modem presets. Index 0 is the default. */
struct ModemPreset {
    const char* name;
    int32_t bandwidth;
    int32_t spreadingFactor;
    int32_t codingRate;
};

constexpr std::array MODEM_PRESETS = {
    ModemPreset { .name = "LongFast", .bandwidth = 250000, .spreadingFactor = 11, .codingRate = 5 },
    ModemPreset { .name = "LongModerate", .bandwidth = 125000, .spreadingFactor = 11, .codingRate = 8 },
    ModemPreset { .name = "LongSlow", .bandwidth = 125000, .spreadingFactor = 12, .codingRate = 8 },
    ModemPreset { .name = "MediumFast", .bandwidth = 250000, .spreadingFactor = 9, .codingRate = 5 },
    ModemPreset { .name = "MediumSlow", .bandwidth = 250000, .spreadingFactor = 10, .codingRate = 5 },
    ModemPreset { .name = "ShortFast", .bandwidth = 250000, .spreadingFactor = 7, .codingRate = 5 },
    ModemPreset { .name = "ShortSlow", .bandwidth = 250000, .spreadingFactor = 8, .codingRate = 5 },
    ModemPreset { .name = "ShortTurbo", .bandwidth = 500000, .spreadingFactor = 7, .codingRate = 5 },
};

/** The names of MODEM_PRESETS and a terminating nullptr */
constexpr auto PRESET_NAMES = [] {
    std::array<const char*, MODEM_PRESETS.size() + 1> names {};
    for (size_t i = 0; i < MODEM_PRESETS.size(); i++) {
        names[i] = MODEM_PRESETS[i].name;
    }
    return names;
}();

/** Meshtastic's region table, used to place the channel's frequency slot */
struct RegionInfo {
    RadioRegion region;
    int32_t frequencyStart;
    int32_t frequencyEnd;
    int32_t powerLimit;
};

constexpr RegionInfo REGIONS[] = {
    { RADIO_REGION_US_915, 902000000, 928000000, 30 },
    { RADIO_REGION_EU_433, 433000000, 434000000, 12 },
    { RADIO_REGION_EU_868, 869400000, 869650000, 27 },
    { RADIO_REGION_AU_915, 915000000, 928000000, 30 },
    { RADIO_REGION_NZ_865, 864000000, 868000000, 36 },
    { RADIO_REGION_IN_865, 865000000, 867000000, 30 },
    { RADIO_REGION_RU_868, 868700000, 869200000, 20 },
    { RADIO_REGION_CN_470, 470000000, 510000000, 19 },
    { RADIO_REGION_JP_920, 920800000, 927800000, 16 },
    { RADIO_REGION_UA_433, 433000000, 434700000, 10 },
};

struct Channel {
    uint8_t index;
    char name[MESH_NAME_MAX_LENGTH + 1];
    MeshtasticChannelKey key;
    uint8_t hash;
    /** The primary channel that was never customised is named after the selected preset, like other nodes name it */
    bool followsPreset;
};

/**
 * A channel message of this node. Channel messages aren't acknowledged, so hearing other nodes send it on is the sign that it
 * reached the mesh, which is what Meshtastic takes as an implicit acknowledgement.
 */
struct ChannelSend {
    uint32_t packetId;
    uint32_t seq;
    uint8_t repeats;
};

constexpr size_t CHANNEL_SENDS_LIMIT = 8;

/** A direct message of this node that isn't acknowledged yet */
struct DirectSend {
    uint32_t packetId;
    uint32_t seq;
    uint32_t to;
    /** Only while the message waits for the public key of the recipient, or for this node's own keys */
    tt::std::string text;
    /** The encrypted packet, as a retry has the same packet id and contents. Empty while the message waits for a key. */
    tt::std::vector<uint8_t> frame;
    uint8_t retries;
    /** Another node sent the packet on, so it is on its way */
    bool relayed;
    /** The frame is in the transmit queue, which can hold it for a long time. The deadline is set when it leaves the queue. */
    bool queued;
    uint64_t deadlineMs;
};

/** A direct message that failed, for an acknowledgement that arrives late */
struct FailedSend {
    uint32_t packetId;
    uint32_t seq;
    uint32_t to;
};

/** A packet to this node that was acknowledged */
struct AcknowledgedPacket {
    uint32_t from;
    uint32_t id;
    /** The channel that the acknowledgement was sent on */
    uint8_t channelIndex;
};

/** The sender of a packet repeats it when the acknowledgement was lost, so the most recent ones are enough */
constexpr size_t ACKNOWLEDGED_PACKETS_LIMIT = 16;

/** A packet of another node that this node sends on, unless another node does it first */
struct PendingRebroadcast {
    uint32_t from;
    uint32_t id;
    uint64_t dueMs;
    size_t length;
    uint8_t frame[MESHTASTIC_HEADER_SIZE + MESHTASTIC_MAX_PAYLOAD_SIZE];
};

struct Backend {
    MeshHost* host = nullptr;
    MeshTxQueue* txQueue = nullptr;
    uint32_t nodeNum = 0;
    tt::std::vector<Channel> channels;
    tt::std::deque<std::pair<uint32_t, uint32_t>> seenPackets;
    tt::std::map<uint32_t, tt::std::string> names;
    /** The names in memory differ from names.bin, which onTick() writes */
    bool namesDirty = false;
    /** The nodes of names, the one that was heard longest ago first */
    tt::std::vector<uint32_t> nameUse;
    tt::std::deque<PendingRebroadcast> rebroadcasts;
    tt::std::deque<ChannelSend> channelSends;
    tt::std::deque<AcknowledgedPacket> acknowledgedPackets;
    tt::std::vector<DirectSend> directSends;
    /** Packet id and sequence number of the direct messages that failed most recently */
    tt::std::deque<FailedSend> failedSends;
    uint64_t lastNodeInfoMs = 0;
    MeshtasticKeyPair keyPair {};
    /** False while the private key only exists in memory, because it couldn't be stored */
    bool keyPersisted = false;
    /** The public keys of nodes that announced one, which direct messages to them are encrypted with */
    tt::std::map<uint32_t, std::array<uint8_t, MESHTASTIC_PUBLIC_KEY_SIZE>> publicKeys;
    /** The keys in memory differ from keys.bin. onTick() writes them, and tries again when that fails, as a reset must not be undone by a restart. */
    bool keysDirty = false;
    /** The last write of the keys failed */
    bool keysSaveFailed = false;
    /** The nodes of publicKeys, the one that was used longest ago first */
    tt::std::vector<uint32_t> keyUse;
    /** When the key of a node was requested last, so a node that sends many messages isn't asked every time */
    tt::std::map<uint32_t, uint64_t> keyRequests;
    /** When a node was last answered with a NodeInfo, so a node that keeps asking doesn't get an answer every time */
    tt::std::map<uint32_t, uint64_t> nodeInfoReplies;
    /** Packet id of a sent position or telemetry request, to the node it was sent to */
    tt::std::deque<std::pair<uint32_t, uint32_t>> telemetryRequests;
    /** When a node was last answered with this node's position */
    tt::std::map<uint32_t, uint64_t> positionReplies;
};

uint64_t getMillis() {
    return get_micros_since_boot() / 1000;
}

uint32_t randomU32() {
    uint32_t value;
    mesh_random(&value, sizeof(value));
    return value;
}

uint32_t newPacketId() {
    uint32_t id;
    do {
        id = randomU32();
    } while (id == 0);
    return id;
}

MeshAddress toAddress(uint32_t nodeNum) {
    MeshAddress address {};
    address.length = 4;
    for (int i = 0; i < 4; i++) {
        address.bytes[i] = (uint8_t)(nodeNum >> (8 * i));
    }
    return address;
}

// region Persistence

/** Runs @a work on the file operations task, as the service thread can't access files */
template <typename Work>
bool runFileWork(Backend* backend, Work work) {
    return mesh_host_run_file_work(backend->host, [](void* context) { (*static_cast<Work*>(context))(); }, &work) == ERROR_NONE;
}

/**
 * Reads a whole file, and restores it first when its replacement was interrupted.
 * @retval ERROR_NOT_FOUND the file doesn't exist. Any other error means that it can't be read, so it must not be replaced.
 */
error_t readFile(const char* path, tt::std::vector<uint8_t>& data) {
    const error_t recovered = file_replace_recover(path);
    if (recovered != ERROR_NONE) {
        if (recovered != ERROR_NOT_FOUND) {
            LOG_E(TAG, "Failed to read %s", path);
        }
        return recovered;
    }
    struct stat info {};
    if (stat(path, &info) != 0) {
        return ERROR_RESOURCE;
    }
    data.resize(static_cast<size_t>(info.st_size));
    size_t size = data.size();
    const error_t error = file_read_binary(path, data.data(), &size);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to read %s", path);
        return ERROR_RESOURCE;
    }
    data.resize(size);
    return ERROR_NONE;
}

/** Keeps a file with invalid contents under another name, as it is about to be replaced */
void setAside(const char* path) {
    char badPath[FILE_MAX_PATH_STRING_LENGTH];
    if (snprintf(badPath, sizeof(badPath), "%s.bad", path) >= (int)sizeof(badPath)) {
        return;
    }
    LOG_E(TAG, "%s is invalid and is kept as %s", path, badPath);
    remove(badPath);
    rename(path, badPath);
}

bool writeFile(const char* path, const uint8_t* data, size_t length) {
    return file_write_binary(path, data, length) == ERROR_NONE;
}

/** @return false when the file can't be read. A new number would replace the one that contacts know. */
bool loadOrCreateNodeNum(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    const bool hasPath = mesh_host_get_data_path(backend->host, "node.bin", path, sizeof(path)) == ERROR_NONE;
    tt::std::vector<uint8_t> data;
    const error_t error = hasPath ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return false;
    }
    if (error == ERROR_NONE && data.size() == 4) {
        backend->nodeNum = data[0] | (data[1] << 8) | (data[2] << 16) | ((uint32_t)data[3] << 24);
        return true;
    }
    if (error == ERROR_NONE) {
        setAside(path);
    }
    // Low numbers are reserved and the broadcast address is not a node
    do {
        backend->nodeNum = randomU32();
    } while (backend->nodeNum < 4 || backend->nodeNum == MESHTASTIC_BROADCAST);
    const uint8_t encoded[4] = { (uint8_t)backend->nodeNum, (uint8_t)(backend->nodeNum >> 8), (uint8_t)(backend->nodeNum >> 16), (uint8_t)(backend->nodeNum >> 24) };
    if (hasPath) {
        writeFile(path, encoded, sizeof(encoded));
    }
    return true;
}

/** @return false when the file can't be read. A new key pair would replace the one that contacts pinned. */
bool loadOrCreateKeyPair(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    const bool hasPath = mesh_host_get_data_path(backend->host, "pki.bin", path, sizeof(path)) == ERROR_NONE;
    tt::std::vector<uint8_t> data;
    const error_t error = hasPath ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return false;
    }
    if (error == ERROR_NONE && data.size() == MESHTASTIC_PUBLIC_KEY_SIZE) {
        memcpy(backend->keyPair.privateKey, data.data(), MESHTASTIC_PUBLIC_KEY_SIZE);
        if (meshtastic_public_key_from_private(backend->keyPair.privateKey, backend->keyPair.publicKey)) {
            backend->keyPersisted = true;
            return true;
        }
    }
    if (error == ERROR_NONE) {
        setAside(path);
    }
    if (!meshtastic_generate_key_pair(&backend->keyPair)) {
        LOG_E(TAG, "Failed to generate a key pair, direct messages are not encrypted with a public key");
        backend->keyPair = {};
        return true;
    }
    backend->keyPersisted = hasPath && writeFile(path, backend->keyPair.privateKey, MESHTASTIC_PUBLIC_KEY_SIZE);
    if (!backend->keyPersisted) {
        LOG_W(TAG, "The key pair couldn't be stored, so it isn't announced or used until it is");
    }
    return true;
}

/** A key that isn't stored would change at the next start, which peers that kept it can't follow. It is tried again until it is. */
void retryPersistKeyPair(Backend* backend) {
    bool generated = false;
    for (const uint8_t byte : backend->keyPair.publicKey) {
        generated |= byte != 0;
    }
    if (generated && !backend->keyPersisted) {
        runFileWork(backend, [backend] {
            char path[FILE_MAX_PATH_STRING_LENGTH];
            if (mesh_host_get_data_path(backend->host, "pki.bin", path, sizeof(path)) == ERROR_NONE) {
                backend->keyPersisted = writeFile(path, backend->keyPair.privateKey, MESHTASTIC_PUBLIC_KEY_SIZE);
            }
        });
    }
}

bool hasKeyPair(const Backend* backend) {
    if (!backend->keyPersisted) {
        return false;
    }
    for (const uint8_t byte : backend->keyPair.publicKey) {
        if (byte != 0) {
            return true;
        }
    }
    return false;
}

// Record: node number (4) + public key (32)
constexpr size_t KEY_RECORD_SIZE = 4 + MESHTASTIC_PUBLIC_KEY_SIZE;

/** @return false when the file can't be read, as a save would then replace the pinned keys in it */
bool loadPublicKeys(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    const error_t error = (mesh_host_get_data_path(backend->host, "keys.bin", path, sizeof(path)) == ERROR_NONE) ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE) {
        return error == ERROR_NOT_FOUND;
    }
    for (size_t offset = 0; offset + KEY_RECORD_SIZE <= data.size() && backend->publicKeys.size() < 2 * MAX_KNOWN_KEYS; offset += KEY_RECORD_SIZE) {
        const uint32_t nodeNum = data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | ((uint32_t)data[offset + 3] << 24);
        std::array<uint8_t, MESHTASTIC_PUBLIC_KEY_SIZE> key {};
        memcpy(key.data(), data.data() + offset + 4, key.size());
        backend->publicKeys[nodeNum] = key;
        backend->keyUse.push_back(nodeNum);
    }
    return true;
}

/** Writes the keys. When that fails they stay marked as unsaved, and onTick() tries again. */
void savePublicKeys(Backend* backend) {
    tt::std::vector<uint8_t> data;
    for (const auto& [nodeNum, key] : backend->publicKeys) {
        for (int i = 0; i < 4; i++) {
            data.push_back((uint8_t)(nodeNum >> (8 * i)));
        }
        data.insert(data.end(), key.begin(), key.end());
    }
    bool saved = false;
    runFileWork(backend, [backend, &data, &saved] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        saved = mesh_host_get_data_path(backend->host, "keys.bin", path, sizeof(path)) == ERROR_NONE && writeFile(path, data.data(), data.size());
    });
    backend->keysDirty = !saved;
    if (!saved && !backend->keysSaveFailed) {
        LOG_W(TAG, "The public keys couldn't be stored, it is tried again");
    }
    backend->keysSaveFailed = !saved;
}

// names.bin: records of the node number (4 bytes, little-endian) and the name, zero-padded
constexpr size_t NAME_RECORD_SIZE = 4 + MESH_NAME_MAX_LENGTH + 1;

void loadNames(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    if (mesh_host_get_data_path(backend->host, "names.bin", path, sizeof(path)) != ERROR_NONE || readFile(path, data) != ERROR_NONE) {
        return;
    }
    for (size_t offset = 0; offset + NAME_RECORD_SIZE <= data.size() && backend->names.size() < MAX_KNOWN_NAMES; offset += NAME_RECORD_SIZE) {
        const uint32_t nodeNum = data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | ((uint32_t)data[offset + 3] << 24);
        const char* name = reinterpret_cast<const char*>(data.data() + offset + 4);
        if (!backend->names.contains(nodeNum)) {
            backend->nameUse.push_back(nodeNum);
        }
        backend->names[nodeNum] = tt::std::string(name, strnlen(name, MESH_NAME_MAX_LENGTH));
    }
}

/** Writes the names. When that fails they stay marked as unsaved, and onTick() tries again. */
void saveNames(Backend* backend) {
    tt::std::vector<uint8_t> data;
    // The most recently heard ones, oldest first, so a load keeps the order
    const size_t first = backend->nameUse.size() > MAX_STORED_NAMES ? backend->nameUse.size() - MAX_STORED_NAMES : 0;
    for (size_t i = first; i < backend->nameUse.size(); i++) {
        const uint32_t nodeNum = backend->nameUse[i];
        const tt::std::string& name = backend->names[nodeNum];
        uint8_t record[NAME_RECORD_SIZE] = {};
        for (int i = 0; i < 4; i++) {
            record[i] = (uint8_t)(nodeNum >> (8 * i));
        }
        memcpy(record + 4, name.c_str(), std::min(name.size(), static_cast<size_t>(MESH_NAME_MAX_LENGTH)));
        data.insert(data.end(), record, record + sizeof(record));
    }
    bool saved = false;
    runFileWork(backend, [backend, &data, &saved] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        saved = mesh_host_get_data_path(backend->host, "names.bin", path, sizeof(path)) == ERROR_NONE && writeFile(path, data.data(), data.size());
    });
    backend->namesDirty = !saved;
}

/** Marks the key of a node as the most recently used, which decides what is evicted when the cache is full */
void touchPublicKey(Backend* backend, uint32_t nodeNum) {
    const auto position = std::find(backend->keyUse.begin(), backend->keyUse.end(), nodeNum);
    if (position != backend->keyUse.end()) {
        backend->keyUse.erase(position);
    }
    backend->keyUse.push_back(nodeNum);
}

/** Forgets the key of a node, so the next one that it announces is accepted as the first */
void forgetPublicKey(Backend* backend, uint32_t nodeNum) {
    if (backend->publicKeys.erase(nodeNum) > 0) {
        std::erase(backend->keyUse, nodeNum);
        backend->keysDirty = true;
    }
}

/**
 * The first key that a node announces is pinned. A different one doesn't replace it, as anyone could announce a key for a
 * node number. The user resets it by removing the contact.
 */
void rememberPublicKey(Backend* backend, uint32_t nodeNum, const uint8_t* publicKey, size_t length) {
    if (length != MESHTASTIC_PUBLIC_KEY_SIZE) {
        return;
    }
    std::array<uint8_t, MESHTASTIC_PUBLIC_KEY_SIZE> key {};
    memcpy(key.data(), publicKey, key.size());
    const auto existing = backend->publicKeys.find(nodeNum);
    if (existing != backend->publicKeys.end()) {
        if (existing->second != key) {
            LOG_W(TAG, "Ignoring a different public key for node %08x, remove the contact to accept it", static_cast<unsigned>(nodeNum));
        }
        return;
    }
    // The limit is for the keys of nodes that were only heard. The pin of a saved contact stays until the user resets it,
    // so busy traffic can't make a contact's next key count as the first one.
    size_t heard = 0;
    auto oldest = backend->keyUse.end();
    for (auto iterator = backend->keyUse.begin(); iterator != backend->keyUse.end(); ++iterator) {
        const MeshAddress address = toAddress(*iterator);
        if (!mesh_host_is_contact(backend->host, &address)) {
            heard++;
            if (oldest == backend->keyUse.end()) {
                oldest = iterator;
            }
        }
    }
    if (heard >= MAX_KNOWN_KEYS && oldest != backend->keyUse.end()) {
        // The key of a heard node that was used longest ago goes
        backend->publicKeys.erase(*oldest);
        backend->keyUse.erase(oldest);
    }
    backend->publicKeys[nodeNum] = key;
    backend->keyUse.push_back(nodeNum);
    backend->keysDirty = true;
}

void addChannel(Backend* backend, uint8_t index, const char* name, const MeshtasticChannelKey& key, bool followsPreset = false) {
    Channel channel {};
    channel.index = index;
    strncpy(channel.name, name, MESH_NAME_MAX_LENGTH);
    channel.key = key;
    channel.hash = meshtastic_channel_hash(name, key);
    channel.followsPreset = followsPreset;
    std::erase_if(backend->channels, [index](const Channel& existing) { return existing.index == index; });
    backend->channels.push_back(channel);
    std::sort(backend->channels.begin(), backend->channels.end(), [](const Channel& a, const Channel& b) { return a.index < b.index; });
}

MeshtasticChannelKey getDefaultKey() {
    const uint8_t defaultPsk = 1;
    MeshtasticChannelKey key {};
    meshtastic_expand_psk(&defaultPsk, 1, &key);
    return key;
}

bool isDefaultKey(const MeshtasticChannelKey& key) {
    const MeshtasticChannelKey defaultKey = getDefaultKey();
    return key.length == defaultKey.length && memcmp(key.bytes, defaultKey.bytes, defaultKey.length) == 0;
}

// Record: index (1) + name (32) + key length (1) + key (32)
constexpr size_t CHANNEL_RECORD_SIZE = 1 + MESH_NAME_MAX_LENGTH + 1 + 1 + 32;

// The records keep the format of older versions, which can read the file back. A file next to it marks that the primary channel
// that was never customised is stored without a name. Earlier files stored it as "LongFast", which can't be told from one that was
// named that on purpose.
constexpr auto* CHANNELS_MARKER_FILE = "channels.preset";

/** @return false when the file can't be read, as a save would then replace the channels in it */
bool loadChannels(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    const error_t error = (mesh_host_get_data_path(backend->host, "channels.bin", path, sizeof(path)) == ERROR_NONE) ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return false;
    }
    if (error == ERROR_NONE) {
        char markerPath[FILE_MAX_PATH_STRING_LENGTH];
        const bool hasMarker = mesh_host_get_data_path(backend->host, CHANNELS_MARKER_FILE, markerPath, sizeof(markerPath)) == ERROR_NONE &&
            file_replace_recover(markerPath) == ERROR_NONE;
        for (size_t offset = 0; offset + CHANNEL_RECORD_SIZE <= data.size(); offset += CHANNEL_RECORD_SIZE) {
            char name[MESH_NAME_MAX_LENGTH + 1];
            memcpy(name, data.data() + offset + 1, sizeof(name));
            name[MESH_NAME_MAX_LENGTH] = '\0';
            MeshtasticChannelKey key {};
            key.length = data[offset + 1 + sizeof(name)];
            memcpy(key.bytes, data.data() + offset + 2 + sizeof(name), 32);
            if (key.length == 16 || key.length == 32) {
                // A primary channel without a name and with the default key is the one that follows the preset
                // An earlier file has "LongFast" for it, which is taken for the default because that is what nearly all of them are
                const bool legacyDefault = !hasMarker && strcmp(name, DEFAULT_CHANNEL_NAME) == 0;
                const bool followsPreset = data[offset] == 0 && (name[0] == '\0' || legacyDefault) && isDefaultKey(key);
                addChannel(backend, data[offset], followsPreset ? DEFAULT_CHANNEL_NAME : name, key, followsPreset);
            }
        }
    }
    if (backend->channels.empty()) {
        addChannel(backend, 0, DEFAULT_CHANNEL_NAME, getDefaultKey(), true);
    }
    return true;
}

void writeChannels(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (mesh_host_get_data_path(backend->host, "channels.bin", path, sizeof(path)) != ERROR_NONE) {
        return;
    }
    tt::std::vector<uint8_t> data;
    for (const auto& channel : backend->channels) {
        data.push_back(channel.index);
        const char emptyName[MESH_NAME_MAX_LENGTH + 1] = {};
        const char* name = channel.followsPreset ? emptyName : channel.name;
        data.insert(data.end(), name, name + MESH_NAME_MAX_LENGTH + 1);
        data.push_back(channel.key.length);
        data.insert(data.end(), channel.key.bytes, channel.key.bytes + 32);
    }
    if (!writeFile(path, data.data(), data.size())) {
        return;
    }
    char markerPath[FILE_MAX_PATH_STRING_LENGTH];
    if (mesh_host_get_data_path(backend->host, CHANNELS_MARKER_FILE, markerPath, sizeof(markerPath)) == ERROR_NONE) {
        const uint8_t marker = 1;
        writeFile(markerPath, &marker, sizeof(marker));
    }
}

void saveChannels(Backend* backend) {
    runFileWork(backend, [backend] { writeChannels(backend); });
}

// endregion

const Channel* findChannel(Backend* backend, uint8_t index) {
    for (const auto& channel : backend->channels) {
        if (channel.index == index) {
            return &channel;
        }
    }
    return nullptr;
}

bool transmit(Backend* backend, const Channel& channel, MeshtasticHeader header, const meshtastic_Data& data, uint32_t seq, uint64_t tag = 0) {
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    size_t plaintextLength;
    if (!meshtastic_encode(meshtastic_Data_fields, &data, plaintext, sizeof(plaintext), &plaintextLength)) {
        return false;
    }
    uint8_t frame[MESHTASTIC_HEADER_SIZE + MESHTASTIC_MAX_PAYLOAD_SIZE];
    header.from = backend->nodeNum;
    header.channelHash = channel.hash;
    header.relayNode = (uint8_t)backend->nodeNum;
    meshtastic_write_header(header, frame);
    if (!meshtastic_crypt(channel.key, header.id, header.from, plaintext, frame + MESHTASTIC_HEADER_SIZE, plaintextLength)) {
        return false;
    }
    backend->seenPackets.emplace_back(header.from, header.id);
    while (backend->seenPackets.size() > SEEN_PACKETS_LIMIT) {
        backend->seenPackets.pop_front();
    }
    return mesh_tx_queue_add_tagged(backend->txQueue, frame, MESHTASTIC_HEADER_SIZE + plaintextLength, seq, tag) == ERROR_NONE;
}

/** Encrypts a packet with the public key of the recipient. The channel hash is 0 for these. */
bool encodePki(Backend* backend, const std::array<uint8_t, MESHTASTIC_PUBLIC_KEY_SIZE>& peerKey, MeshtasticHeader header, const meshtastic_Data& data, tt::std::vector<uint8_t>& frame) {
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE - MESHTASTIC_PKI_OVERHEAD];
    size_t plaintextLength;
    if (!meshtastic_encode(meshtastic_Data_fields, &data, plaintext, sizeof(plaintext), &plaintextLength)) {
        return false;
    }
    frame.resize(MESHTASTIC_HEADER_SIZE + plaintextLength + MESHTASTIC_PKI_OVERHEAD);
    header.from = backend->nodeNum;
    header.channelHash = 0;
    header.relayNode = (uint8_t)backend->nodeNum;
    meshtastic_write_header(header, frame.data());
    uint32_t extraNonce;
    do {
        extraNonce = randomU32();
    } while (extraNonce == 0);
    return meshtastic_pki_encrypt(backend->keyPair.privateKey, peerKey.data(), header.id, header.from, extraNonce, plaintext, plaintextLength, frame.data() + MESHTASTIC_HEADER_SIZE);
}

/** Sends a packet that doesn't belong to a message, encrypted with the public key of the recipient */
bool transmitPki(Backend* backend, const std::array<uint8_t, MESHTASTIC_PUBLIC_KEY_SIZE>& peerKey, const MeshtasticHeader& header, const meshtastic_Data& data) {
    tt::std::vector<uint8_t> frame;
    return encodePki(backend, peerKey, header, data, frame) && mesh_tx_queue_add(backend->txQueue, frame.data(), frame.size(), 0) == ERROR_NONE;
}

/** Encodes @a message into the payload of @a data. @return false when it doesn't fit. */
bool setPayload(meshtastic_Data& data, meshtastic_PortNum port, const pb_msgdesc_t* fields, const void* message) {
    data.portnum = port;
    size_t length;
    if (!meshtastic_encode(fields, message, data.payload.bytes, sizeof(data.payload.bytes), &length)) {
        return false;
    }
    data.payload.size = static_cast<pb_size_t>(length);
    return true;
}

/** Announces this node, to everyone or to one node, which can be asked to answer with its own NodeInfo */
void sendNodeInfo(Backend* backend, uint32_t to = MESHTASTIC_BROADCAST, bool wantResponse = false) {
    char name[MESH_NAME_MAX_LENGTH + 1];
    mesh_host_get_node_name(backend->host, name, sizeof(name));
    meshtastic_User user = meshtastic_User_init_zero;
    strncpy(user.id, meshtastic_node_id(backend->nodeNum).c_str(), sizeof(user.id) - 1);
    strncpy(user.long_name, name, sizeof(user.long_name) - 1);
    strncpy(user.short_name, name, 4);
    user.hw_model = meshtastic_HardwareModel_PRIVATE_HW;
    if (hasKeyPair(backend)) {
        user.public_key.size = MESHTASTIC_PUBLIC_KEY_SIZE;
        memcpy(user.public_key.bytes, backend->keyPair.publicKey, MESHTASTIC_PUBLIC_KEY_SIZE);
    }

    meshtastic_Data data = meshtastic_Data_init_zero;
    if (!setPayload(data, meshtastic_PortNum_NODEINFO_APP, meshtastic_User_fields, &user)) {
        return;
    }
    data.want_response = wantResponse;

    MeshtasticHeader header;
    header.to = to;
    header.id = newPacketId();
    const Channel* primary = findChannel(backend, 0);
    if (primary != nullptr && transmit(backend, *primary, header, data, 0)) {
        LOG_I(TAG, "NodeInfo sent as %s \"%s\"", user.id, name);
    }
    if (to == MESHTASTIC_BROADCAST) {
        backend->lastNodeInfoMs = getMillis();
    }
}

/** Asks a node for its NodeInfo, which carries the public key that its direct messages are decrypted with */
void requestPublicKey(Backend* backend, uint32_t nodeNum) {
    const uint64_t nowMs = getMillis();
    const auto previous = backend->keyRequests.find(nodeNum);
    if (previous != backend->keyRequests.end() && nowMs - previous->second < KEY_REQUEST_INTERVAL_MS) {
        return;
    }
    if (backend->keyRequests.size() >= MAX_KNOWN_KEYS) {
        backend->keyRequests.erase(backend->keyRequests.begin());
    }
    backend->keyRequests[nodeNum] = nowMs;
    sendNodeInfo(backend, nodeNum, true);
}

/** Answers a request for this node's NodeInfo with one to that node, which doesn't ask for an answer again */
void replyWithNodeInfo(Backend* backend, uint32_t nodeNum) {
    const uint64_t nowMs = getMillis();
    const auto previous = backend->nodeInfoReplies.find(nodeNum);
    if (previous != backend->nodeInfoReplies.end() && nowMs - previous->second < NODE_INFO_REPLY_INTERVAL_MS) {
        return;
    }
    if (backend->nodeInfoReplies.size() >= MAX_KNOWN_KEYS) {
        backend->nodeInfoReplies.erase(backend->nodeInfoReplies.begin());
    }
    backend->nodeInfoReplies[nodeNum] = nowMs;
    sendNodeInfo(backend, nodeNum, false);
}

/** Marks the name of a node as the most recently heard, which decides what is evicted and what is stored */
void touchName(Backend* backend, uint32_t nodeNum) {
    const auto position = std::find(backend->nameUse.begin(), backend->nameUse.end(), nodeNum);
    if (position == backend->nameUse.end()) {
        return;
    }
    // A name that wasn't among the stored ones becomes one of them
    if (static_cast<size_t>(backend->nameUse.end() - position) > MAX_STORED_NAMES) {
        backend->namesDirty = true;
    }
    backend->nameUse.erase(position);
    backend->nameUse.push_back(nodeNum);
}

void setName(Backend* backend, uint32_t nodeNum, const char* name) {
    if (!backend->names.contains(nodeNum)) {
        if (backend->names.size() >= MAX_KNOWN_NAMES) {
            backend->names.erase(backend->nameUse.front());
            backend->nameUse.erase(backend->nameUse.begin());
        }
        backend->nameUse.push_back(nodeNum);
    } else {
        touchName(backend, nodeNum);
    }
    auto& known = backend->names[nodeNum];
    if (known != name) {
        known = name;
        backend->namesDirty = true;
    }
}

/** The name that the user saved for the node as a contact, or else the name that the node announced, or else its id */
tt::std::string getSenderName(Backend* backend, uint32_t nodeNum) {
    struct Search {
        MeshAddress address;
        tt::std::string name;
    } search { .address = toAddress(nodeNum), .name = {} };
    mesh_host_for_each_contact(backend->host, [](const MeshAddress* address, const char* name, void* context) {
        auto* search = static_cast<Search*>(context);
        if (address->length != search->address.length || memcmp(address->bytes, search->address.bytes, address->length) != 0) {
            return true;
        }
        search->name = name;
        return false;
    }, &search);
    if (!search.name.empty()) {
        return search.name;
    }
    const auto iterator = backend->names.find(nodeNum);
    return (iterator != backend->names.end()) ? iterator->second : meshtastic_node_id(nodeNum);
}

/** Identifies a packet in the transmit queue: the rebroadcast of a packet, or the acknowledgement of one with this node as @a from */
uint64_t packetTag(uint32_t from, uint32_t id) {
    return (static_cast<uint64_t>(from) << 32) | id;
}

void sendRoutingAck(Backend* backend, const Channel& channel, uint32_t to, uint32_t requestId, uint8_t hopLimit) {
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    meshtastic_Data data = meshtastic_Data_init_zero;
    if (!setPayload(data, meshtastic_PortNum_ROUTING_APP, meshtastic_Routing_fields, &routing)) {
        return;
    }
    data.request_id = requestId;
    MeshtasticHeader header;
    header.to = to;
    header.id = newPacketId();
    header.hopLimit = hopLimit;
    header.hopStart = hopLimit;
    // One that still waits for the radio is replaced
    const uint64_t tag = packetTag(backend->nodeNum, requestId);
    mesh_tx_queue_cancel_tag(backend->txQueue, tag);
    transmit(backend, channel, header, data, 0, tag);
}

/** Whether a packet comes from its sender, and not from a node that sent it on. Nodes without hop_start don't tell. */
bool isFromSender(const MeshtasticHeader& header) {
    return header.hopStart != 0 && header.hopLimit == header.hopStart;
}

/** Acknowledges a packet to this node that asks for it */
void acknowledge(Backend* backend, const Channel& channel, const MeshtasticHeader& header, const meshtastic_Data& data) {
    // The sender of an answer, such as an acknowledgement, only needs to know that the next node has it
    const bool isAnswer = data.request_id != 0;
    if (isAnswer && !isFromSender(header)) {
        return;
    }
    sendRoutingAck(backend, channel, header.from, header.id, isAnswer ? 0 : MESHTASTIC_DEFAULT_HOP_LIMIT);
    backend->acknowledgedPackets.push_back({ .from = header.from, .id = header.id, .channelIndex = channel.index });
    while (backend->acknowledgedPackets.size() > ACKNOWLEDGED_PACKETS_LIMIT) {
        backend->acknowledgedPackets.pop_front();
    }
}

/** Acknowledges a packet again when its sender repeats it, as the sender didn't get the acknowledgement */
void acknowledgeAgain(Backend* backend, const MeshtasticHeader& header) {
    if (header.to != backend->nodeNum || !header.wantAck || !isFromSender(header)) {
        return;
    }
    const auto packet = std::find_if(backend->acknowledgedPackets.begin(), backend->acknowledgedPackets.end(), [&header](const AcknowledgedPacket& existing) {
        return existing.from == header.from && existing.id == header.id;
    });
    const Channel* channel = packet != backend->acknowledgedPackets.end() ? findChannel(backend, packet->channelIndex) : nullptr;
    if (channel != nullptr) {
        sendRoutingAck(backend, *channel, header.from, header.id, 0);
    }
}

/**
 * Gets the error of a Routing message, NONE for an acknowledgement
 * @return false when it isn't a valid Routing message
 */
bool getRoutingError(const meshtastic_Data& data, meshtastic_Routing_Error* error) {
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    if (!meshtastic_decode(meshtastic_Routing_fields, data.payload.bytes, data.payload.size, &routing)) {
        return false;
    }
    *error = (routing.which_variant == meshtastic_Routing_error_reason_tag) ? routing.error_reason : meshtastic_Routing_Error_NONE;
    return true;
}

// region Telemetry

/** Whether @a data answers a position or telemetry request that this node sent to its sender */
bool isTelemetryAnswer(Backend* backend, const MeshtasticHeader& header, const meshtastic_Data& data) {
    const auto request = std::find_if(backend->telemetryRequests.begin(), backend->telemetryRequests.end(), [&](const std::pair<uint32_t, uint32_t>& sent) {
        return sent.first == data.request_id && sent.second == header.from;
    });
    if (request == backend->telemetryRequests.end()) {
        return false;
    }
    backend->telemetryRequests.erase(request);
    return true;
}

/** @return false when it wasn't queued */
bool sendTelemetryRequest(Backend* backend, const Channel& channel, uint32_t to, meshtastic_PortNum port, const pb_msgdesc_t* fields, const void* message) {
    meshtastic_Data data = meshtastic_Data_init_zero;
    if (!setPayload(data, port, fields, message)) {
        return false;
    }
    data.want_response = true;
    MeshtasticHeader header;
    header.to = to;
    header.id = newPacketId();
    // Sent with the node's public key when it's known, as nodes like this one only answer authenticated requests
    const auto peerKey = backend->publicKeys.find(to);
    const bool queued = (peerKey != backend->publicKeys.end() && hasKeyPair(backend))
        ? transmitPki(backend, peerKey->second, header, data)
        : transmit(backend, channel, header, data, 0);
    if (!queued) {
        return false;
    }
    if (backend->telemetryRequests.size() >= PENDING_TELEMETRY_LIMIT) {
        backend->telemetryRequests.pop_front();
    }
    backend->telemetryRequests.emplace_back(header.id, to);
    return true;
}

/**
 * Asks a node for its position and its device metrics, which Meshtastic nodes answer separately
 * @retval ERROR_NONE when at least one of the requests was queued
 */
error_t requestTelemetry(void* context, const MeshAddress* node) {
    auto* backend = static_cast<Backend*>(context);
    if (node->length != 4) {
        return ERROR_INVALID_ARGUMENT;
    }
    const Channel* primary = findChannel(backend, 0);
    if (primary == nullptr) {
        return ERROR_NOT_FOUND;
    }
    const uint32_t to = node->bytes[0] | (node->bytes[1] << 8) | (node->bytes[2] << 16) | ((uint32_t)node->bytes[3] << 24);
    // An empty position and empty device metrics ask for nothing but an answer
    const meshtastic_Position position = meshtastic_Position_init_zero;
    const bool positionQueued = sendTelemetryRequest(backend, *primary, to, meshtastic_PortNum_POSITION_APP, meshtastic_Position_fields, &position);
    meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
    request.which_variant = meshtastic_Telemetry_device_metrics_tag;
    const bool metricsQueued = sendTelemetryRequest(backend, *primary, to, meshtastic_PortNum_TELEMETRY_APP, meshtastic_Telemetry_fields, &request);
    return (positionQueued || metricsQueued) ? ERROR_NONE : ERROR_RESOURCE;
}

/**
 * Answers a request with the public key of the requester, so only that node can read it
 * @return false when it wasn't queued
 */
bool sendTelemetryReply(Backend* backend, uint32_t to, uint32_t requestId, meshtastic_PortNum port, const pb_msgdesc_t* fields, const void* message) {
    const auto peerKey = backend->publicKeys.find(to);
    meshtastic_Data data = meshtastic_Data_init_zero;
    if (peerKey == backend->publicKeys.end() || !hasKeyPair(backend) || !setPayload(data, port, fields, message)) {
        return false;
    }
    data.request_id = requestId;
    MeshtasticHeader header;
    header.to = to;
    header.id = newPacketId();
    return transmitPki(backend, peerKey->second, header, data);
}

uint32_t currentTime() {
    const int64_t now = (int64_t)time(nullptr);
    return (now >= MIN_VALID_WALL_TIME) ? (uint32_t)now : 0;
}

/** Answers a position request with what the host allows the requester */
void answerPosition(Backend* backend, const MeshtasticHeader& header) {
    const MeshAddress requester = toAddress(header.from);
    const uint32_t permissions = mesh_host_get_telemetry_permissions(backend->host, &requester);
    if ((permissions & MESH_TELEMETRY_PERMISSION_LOCATION) == 0) {
        return;
    }
    const uint64_t nowMs = getMillis();
    const auto previous = backend->positionReplies.find(header.from);
    if (previous != backend->positionReplies.end() && nowMs - previous->second < POSITION_REPLY_INTERVAL_MS) {
        return;
    }
    MeshTelemetry own;
    mesh_host_get_own_telemetry(backend->host, MESH_TELEMETRY_PERMISSION_LOCATION, &own);
    if ((own.fields & MESH_TELEMETRY_LOCATION) == 0) {
        return;
    }
    meshtastic_Position position = meshtastic_Position_init_zero;
    position.has_latitude_i = true;
    position.latitude_i = own.latitude;
    position.has_longitude_i = true;
    position.longitude_i = own.longitude;
    position.has_altitude = (own.fields & MESH_TELEMETRY_ALTITUDE) != 0;
    position.altitude = own.altitude;
    position.time = currentTime();
    // An internal source, so receivers trust the time
    position.location_source = meshtastic_Position_LocSource_LOC_INTERNAL;
    if (!sendTelemetryReply(backend, header.from, header.id, meshtastic_PortNum_POSITION_APP, meshtastic_Position_fields, &position)) {
        return;
    }
    if (backend->positionReplies.size() >= MAX_KNOWN_KEYS && !backend->positionReplies.contains(header.from)) {
        backend->positionReplies.erase(backend->positionReplies.begin());
    }
    backend->positionReplies[header.from] = nowMs;
}

/** Answers a request for device metrics with what the host allows the requester */
void answerDeviceMetrics(Backend* backend, const MeshtasticHeader& header) {
    const MeshAddress requester = toAddress(header.from);
    const uint32_t permissions = mesh_host_get_telemetry_permissions(backend->host, &requester);
    if ((permissions & MESH_TELEMETRY_PERMISSION_BASE) == 0) {
        return;
    }
    MeshTelemetry own;
    mesh_host_get_own_telemetry(backend->host, MESH_TELEMETRY_PERMISSION_BASE, &own);
    meshtastic_Telemetry telemetry = meshtastic_Telemetry_init_zero;
    telemetry.time = currentTime();
    telemetry.which_variant = meshtastic_Telemetry_device_metrics_tag;
    auto& metrics = telemetry.variant.device_metrics;
    metrics.has_battery_level = (own.fields & MESH_TELEMETRY_BATTERY_LEVEL) != 0;
    metrics.battery_level = own.battery_level;
    metrics.has_voltage = (own.fields & MESH_TELEMETRY_BATTERY_VOLTAGE) != 0;
    metrics.voltage = static_cast<float>(own.battery_millivolts) / 1000.0f;
    sendTelemetryReply(backend, header.from, header.id, meshtastic_PortNum_TELEMETRY_APP, meshtastic_Telemetry_fields, &telemetry);
}

/**
 * A position that answers a request of this node, or that a saved contact sent
 * @param[in] pki whether it was encrypted with this node's public key, which authenticates the sender
 */
void onPosition(Backend* backend, const MeshtasticHeader& header, const meshtastic_Data& data, bool toUs, bool pki) {
    meshtastic_Position position = meshtastic_Position_init_zero;
    if (!meshtastic_decode(meshtastic_Position_fields, data.payload.bytes, data.payload.size, &position)) {
        return;
    }
    // Only a request that the sender's key authenticates is answered
    if (meshtastic_wants_response(data) && toUs && pki) {
        answerPosition(backend, header);
    }
    const MeshAddress from = toAddress(header.from);
    // A node without a fix sends 0, 0
    const bool hasLocation = position.has_latitude_i && position.has_longitude_i && (position.latitude_i != 0 || position.longitude_i != 0);
    if (!hasLocation || (!isTelemetryAnswer(backend, header, data) && !mesh_host_is_contact(backend->host, &from))) {
        return;
    }
    MeshTelemetry telemetry {};
    telemetry.fields = MESH_TELEMETRY_LOCATION;
    telemetry.latitude = position.latitude_i;
    telemetry.longitude = position.longitude_i;
    if (position.has_altitude) {
        telemetry.fields |= MESH_TELEMETRY_ALTITUDE;
        telemetry.altitude = position.altitude;
    }
    mesh_host_telemetry_received(backend->host, &from, &telemetry);
}

/** Device or environment metrics that answer a request of this node, or that a saved contact sent. See onPosition(). */
void onTelemetry(Backend* backend, const MeshtasticHeader& header, const meshtastic_Data& data, bool toUs, bool pki) {
    meshtastic_Telemetry received = meshtastic_Telemetry_init_zero;
    if (!meshtastic_decode(meshtastic_Telemetry_fields, data.payload.bytes, data.payload.size, &received)) {
        return;
    }
    const bool hasDeviceMetrics = received.which_variant == meshtastic_Telemetry_device_metrics_tag;
    if (meshtastic_wants_response(data) && toUs && pki && hasDeviceMetrics) {
        answerDeviceMetrics(backend, header);
    }
    const MeshAddress from = toAddress(header.from);
    if (!isTelemetryAnswer(backend, header, data) && !mesh_host_is_contact(backend->host, &from)) {
        return;
    }
    MeshTelemetry telemetry {};
    // Above 100 means that the node is powered externally
    if (hasDeviceMetrics) {
        const auto& metrics = received.variant.device_metrics;
        // Above 100 means that the node is powered externally
        if (metrics.has_battery_level && metrics.battery_level <= 100) {
            telemetry.fields |= MESH_TELEMETRY_BATTERY_LEVEL;
            telemetry.battery_level = static_cast<uint8_t>(metrics.battery_level);
        }
        if (metrics.has_voltage && std::isfinite(metrics.voltage) && metrics.voltage > 0.0f && metrics.voltage < 100.0f) {
            telemetry.fields |= MESH_TELEMETRY_BATTERY_VOLTAGE;
            telemetry.battery_millivolts = static_cast<uint32_t>(std::lround(metrics.voltage * 1000.0f));
        }
    } else if (received.which_variant == meshtastic_Telemetry_environment_metrics_tag) {
        const auto& metrics = received.variant.environment_metrics;
        if (metrics.has_temperature && std::isfinite(metrics.temperature) && metrics.temperature > -100.0f && metrics.temperature < 200.0f) {
            telemetry.fields |= MESH_TELEMETRY_TEMPERATURE;
            telemetry.temperature = static_cast<int32_t>(std::lround(metrics.temperature * 10.0f));
        }
        if (metrics.has_relative_humidity && std::isfinite(metrics.relative_humidity) && metrics.relative_humidity >= 0.0f && metrics.relative_humidity <= 100.0f) {
            telemetry.fields |= MESH_TELEMETRY_HUMIDITY;
            telemetry.humidity = static_cast<uint32_t>(std::lround(metrics.relative_humidity * 10.0f));
        }
        if (metrics.has_barometric_pressure && std::isfinite(metrics.barometric_pressure) && metrics.barometric_pressure > 0.0f && metrics.barometric_pressure < 2000.0f) {
            telemetry.fields |= MESH_TELEMETRY_PRESSURE;
            telemetry.pressure = static_cast<uint32_t>(std::lround(metrics.barometric_pressure * 100.0f));
        }
    }
    if (telemetry.fields != 0) {
        mesh_host_telemetry_received(backend->host, &from, &telemetry);
    }
}

// endregion

// region Direct messages

/** The time unit of the delay before a node sends a packet on: 2.5 LoRa symbols, as in Meshtastic */
uint32_t getSlotMs(Backend* backend) {
    MeshRadioProfile profile;
    mesh_host_get_radio_profile(backend->host, &profile);
    const float symbolMs = profile.bandwidth > 0 ? static_cast<float>(1u << profile.spreading_factor) * 1000.0f / static_cast<float>(profile.bandwidth) : 0.0f;
    return std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(2.5f * symbolMs)));
}

/** How long a transmitted message waits for its acknowledgement before it is sent again, or before it fails */
uint32_t getAckTimeoutMs(Backend* backend, const DirectSend& send) {
    const uint32_t hopMs = mesh_host_get_airtime_ms(backend->host, send.frame.size()) + (1u << CONTENTION_WINDOW_MAX) * getSlotMs(backend);
    // A retry only waits for the first hop. The last wait is for every hop there and back.
    const bool lastWait = send.relayed || send.retries >= MAX_RETRIES;
    const uint32_t hops = lastWait ? 2 * (MESHTASTIC_DEFAULT_HOP_LIMIT + 1) : 2;
    return hops * hopMs + PROCESSING_TIME_MS;
}

auto findDirectSend(Backend* backend, uint32_t packetId) {
    return std::find_if(backend->directSends.begin(), backend->directSends.end(), [packetId](const DirectSend& send) { return send.packetId == packetId; });
}

/** Adds the message to the transmit queue. onFrameDone() is called when it left the queue, which can be during this call. */
bool queueDirectSend(Backend* backend, DirectSend& send) {
    send.queued = true;
    if (mesh_tx_queue_add(backend->txQueue, send.frame.data(), send.frame.size(), send.seq) != ERROR_NONE) {
        send.queued = false;
        return false;
    }
    return true;
}

/** Only the recipient can read a direct message, so it is never encrypted with the key of a channel */
bool encodeDirectSend(Backend* backend, DirectSend& send) {
    const auto peerKey = backend->publicKeys.find(send.to);
    if (peerKey == backend->publicKeys.end() || !hasKeyPair(backend)) {
        return false;
    }
    touchPublicKey(backend, send.to);
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    memcpy(data.payload.bytes, send.text.data(), send.text.size());
    data.payload.size = static_cast<pb_size_t>(send.text.size());
    MeshtasticHeader header;
    header.to = send.to;
    header.id = send.packetId;
    header.wantAck = true;
    if (!encodePki(backend, peerKey->second, header, data, send.frame)) {
        send.frame.clear();
        return false;
    }
    send.text.clear();
    return true;
}

/** Called when a frame of a message left the transmit queue. It doesn't add or remove direct messages, as callers can be using them. */
void onFrameDone(void* context, uint32_t seq, bool transmitted) {
    auto* backend = static_cast<Backend*>(context);
    const auto send = std::find_if(backend->directSends.begin(), backend->directSends.end(), [seq](const DirectSend& existing) { return existing.seq == seq; });
    if (send == backend->directSends.end()) {
        mesh_host_message_transmitted(backend->host, seq, transmitted);
        return;
    }
    // A radio can report a failure for a packet that it did send, so a failure also waits for the acknowledgement
    send->queued = false;
    send->deadlineMs = getMillis() + getAckTimeoutMs(backend, *send);
    if (transmitted) {
        mesh_host_message_transmitted(backend->host, seq, true);
    }
}

/** @return false when the message failed */
bool updateDirectSend(Backend* backend, DirectSend& send) {
    const uint64_t nowMs = getMillis();
    if (send.queued) {
        return true;
    }
    if (send.frame.empty()) {
        if (encodeDirectSend(backend, send)) {
            // Tried again at the next tick when the transmit queue is full
            send.deadlineMs = 0;
        } else if (nowMs >= send.deadlineMs) {
            LOG_W(TAG, "No public key of node %08x, so its message isn't sent", static_cast<unsigned>(send.to));
            return false;
        } else {
            requestPublicKey(backend, send.to);
            return true;
        }
    }
    if (send.deadlineMs == 0) {
        queueDirectSend(backend, send);
        return true;
    }
    if (nowMs < send.deadlineMs) {
        return true;
    }
    if (send.relayed || send.retries >= MAX_RETRIES) {
        return false;
    }
    send.retries++;
    if (queueDirectSend(backend, send)) {
        mesh_host_set_retry(backend->host, send.seq, send.retries, MAX_RETRIES);
    } else {
        send.retries--;
    }
    return true;
}

void updateDirectSends(Backend* backend) {
    for (auto iterator = backend->directSends.begin(); iterator != backend->directSends.end();) {
        if (updateDirectSend(backend, *iterator)) {
            ++iterator;
            continue;
        }
        mesh_host_set_delivery(backend->host, iterator->seq, MESH_DELIVERY_FAILED);
        backend->failedSends.push_back({ .packetId = iterator->packetId, .seq = iterator->seq, .to = iterator->to });
        while (backend->failedSends.size() > FAILED_SENDS_LIMIT) {
            backend->failedSends.pop_front();
        }
        iterator = backend->directSends.erase(iterator);
    }
}

/** The recipient, or a node on the way to it, answered a direct message of this node */
void onRoutingAnswer(Backend* backend, uint32_t from, uint32_t packetId, bool delivered) {
    const auto send = findDirectSend(backend, packetId);
    if (send != backend->directSends.end()) {
        // Only the recipient knows that it was delivered
        if (delivered && send->to != from) {
            return;
        }
        const uint32_t seq = send->seq;
        backend->directSends.erase(send);
        // A retry can be waiting
        mesh_tx_queue_cancel(backend->txQueue, seq);
        mesh_host_set_delivery(backend->host, seq, delivered ? MESH_DELIVERY_DELIVERED : MESH_DELIVERY_FAILED);
        return;
    }
    const auto failed = std::find_if(backend->failedSends.begin(), backend->failedSends.end(), [packetId, from](const FailedSend& existing) { return existing.packetId == packetId && existing.to == from; });
    if (delivered && failed != backend->failedSends.end()) {
        mesh_host_set_delivery(backend->host, failed->seq, MESH_DELIVERY_DELIVERED);
        backend->failedSends.erase(failed);
    }
}

// endregion

/** @param[in] pki whether it was encrypted with this node's public key */
void onData(Backend* backend, const Channel& channel, const MeshtasticHeader& header, const meshtastic_Data& data, bool pki, float rssi, float snr) {
    const MeshAddress from = toAddress(header.from);
    const bool toUs = header.to == backend->nodeNum;

    // Everyone who knows the key of the channel can send this with the node number of someone else
    if (toUs && !pki && data.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP) {
        LOG_W(TAG, "Ignoring a direct message from node %08x that isn't encrypted with a public key", static_cast<unsigned>(header.from));
        return;
    }
    if (toUs && header.wantAck) {
        acknowledge(backend, channel, header, data);
    }

    switch (data.portnum) {
        case meshtastic_PortNum_TEXT_MESSAGE_APP: {
            if (!toUs && header.to != MESHTASTIC_BROADCAST) {
                return;
            }
            const tt::std::string text(reinterpret_cast<const char*>(data.payload.bytes), data.payload.size);
            const tt::std::string sender = getSenderName(backend, header.from);
            // Channel messages have no peer, so they group by channel instead of by sender
            mesh_host_receive_text(backend->host, toUs ? &from : nullptr, channel.index, sender.c_str(), text.c_str(), rssi, snr, 0);
            break;
        }
        case meshtastic_PortNum_NODEINFO_APP: {
            meshtastic_User user = meshtastic_User_init_zero;
            if (meshtastic_decode(meshtastic_User_fields, data.payload.bytes, data.payload.size, &user) && user.long_name[0] != '\0') {
                setName(backend, header.from, user.long_name);
                rememberPublicKey(backend, header.from, user.public_key.bytes, user.public_key.size);
                mesh_host_advert_heard(backend->host, &from, user.long_name, rssi, snr);
                // A node that asks for this node's NodeInfo, to learn its public key, gets it right away
                if (meshtastic_wants_response(data) && toUs) {
                    replyWithNodeInfo(backend, header.from);
                }
            }
            break;
        }
        case meshtastic_PortNum_POSITION_APP:
            onPosition(backend, header, data, toUs, pki);
            break;
        case meshtastic_PortNum_TELEMETRY_APP:
            onTelemetry(backend, header, data, toUs, pki);
            break;
        case meshtastic_PortNum_ROUTING_APP: {
            meshtastic_Routing_Error error;
            if (toUs && getRoutingError(data, &error)) {
                onRoutingAnswer(backend, header.from, data.request_id, error == meshtastic_Routing_Error_NONE);
            }
            break;
        }
        default:
            break;
    }
}

// region MeshBackendApi

void* create(MeshHost* host) {
    auto* backend = tt::newObject<Backend>();
    if (backend == nullptr) {
        return nullptr;
    }
    backend->host = host;
    backend->txQueue = mesh_tx_queue_create(host, TX_QUEUE_LIMIT, onFrameDone, backend);
    if (backend->txQueue == nullptr) {
        tt::deleteObject(backend);
        return nullptr;
    }
    if (!loadOrCreateNodeNum(backend) || !loadOrCreateKeyPair(backend) || !loadPublicKeys(backend) || !loadChannels(backend)) {
        mesh_tx_queue_destroy(backend->txQueue);
        tt::deleteObject(backend);
        return nullptr;
    }
    loadNames(backend);
    LOG_I(TAG, "Node %s", meshtastic_node_id(backend->nodeNum).c_str());
    return backend;
}

void destroy(void* context) {
    auto* backend = static_cast<Backend*>(context);
    if (backend->keysDirty) {
        savePublicKeys(backend);
    }
    if (backend->namesDirty) {
        saveNames(backend);
    }
    mesh_tx_queue_destroy(backend->txQueue);
    tt::deleteObject(backend);
}

/** The primary channel that was never customised takes the name of the selected preset. It isn't saved, so a channel that was configured with a preset's name keeps its name. */
void followPreset(Backend* backend, const char* presetName) {
    for (auto& channel : backend->channels) {
        if (channel.index == 0 && channel.followsPreset && strcmp(channel.name, presetName) != 0) {
            // Copied because addChannel() replaces the channel
            const MeshtasticChannelKey key = channel.key;
            addChannel(backend, 0, presetName, key, true);
            return;
        }
    }
}

error_t getRadioProfile(void* context, RadioRegion region, RadioModulation modulation, size_t presetIndex, MeshRadioProfile* profile) {
    auto* backend = static_cast<Backend*>(context);
    if (modulation != RADIO_MODULATION_LORA || presetIndex >= MODEM_PRESETS.size()) {
        return ERROR_NOT_SUPPORTED;
    }
    const ModemPreset& preset = MODEM_PRESETS[presetIndex];
    for (const auto& info : REGIONS) {
        if (info.region != region) {
            continue;
        }
        if (preset.bandwidth > info.frequencyEnd - info.frequencyStart) {
            return ERROR_NOT_SUPPORTED;
        }
        // Without a backend there are no channels, and the preset's own name selects the slot
        if (backend != nullptr) {
            followPreset(backend, preset.name);
        }
        // The slot that the primary channel's name selects
        const Channel* primary = (backend != nullptr) ? findChannel(backend, 0) : nullptr;
        const char* slotName = (primary != nullptr && primary->name[0] != '\0') ? primary->name : preset.name;
        const int32_t frequency = meshtastic_channel_frequency(slotName, info.frequencyStart, info.frequencyEnd, preset.bandwidth);
        if (frequency - preset.bandwidth / 2 < info.frequencyStart || frequency + preset.bandwidth / 2 > info.frequencyEnd) {
            return ERROR_NOT_SUPPORTED;
        }
        *profile = {
            .modulation = RADIO_MODULATION_LORA,
            .frequency = frequency,
            .bandwidth = preset.bandwidth,
            .spreading_factor = preset.spreadingFactor,
            .coding_rate = preset.codingRate,
            .sync_word = 0x2B,
            .preamble_length = 16,
            .power = std::min(info.powerLimit, MAX_RADIO_POWER),
            .channel = 0,
        };
        return ERROR_NONE;
    }
    return ERROR_NOT_SUPPORTED;
}

void onStart(void* context) {
    sendNodeInfo(static_cast<Backend*>(context));
}

bool isValidContactAddress(void*, const MeshAddress* address) {
    return address->length == 4;
}

void onContactRemoved(void* context, const MeshAddress* contact) {
    if (contact->length == 4) {
        const uint32_t nodeNum = contact->bytes[0] | (contact->bytes[1] << 8) | (contact->bytes[2] << 16) | ((uint32_t)contact->bytes[3] << 24);
        forgetPublicKey(static_cast<Backend*>(context), nodeNum);
    }
}

void onNodeNameChanged(void* context) {
    sendNodeInfo(static_cast<Backend*>(context));
}

// region Rebroadcasting

/**
 * Like Meshtastic, a node with a weaker signal waits less, so the node that reaches furthest sends the packet on first.
 */
uint32_t getRebroadcastDelayMs(Backend* backend, float snr) {
    const float position = std::clamp((std::isnan(snr) ? CONTENTION_SNR_MIN : snr) - CONTENTION_SNR_MIN, 0.0f, CONTENTION_SNR_MAX - CONTENTION_SNR_MIN) / (CONTENTION_SNR_MAX - CONTENTION_SNR_MIN);
    const int window = CONTENTION_WINDOW_MIN + static_cast<int>(std::lround(position * (CONTENTION_WINDOW_MAX - CONTENTION_WINDOW_MIN)));
    return (randomU32() % (1u << window)) * getSlotMs(backend);
}

/** Queues a packet of another node to be sent on with one hop less, which is how Meshtastic floods packets */
void scheduleRebroadcast(Backend* backend, const MeshtasticHeader& received, const uint8_t* frame, size_t length, float snr) {
    // A packet with a next hop is routed by that node only
    const bool otherNextHop = received.nextHop != 0 && received.nextHop != (uint8_t)backend->nodeNum;
    if (received.hopLimit == 0 || received.to == backend->nodeNum || otherNextHop || backend->rebroadcasts.size() >= PENDING_REBROADCASTS_LIMIT) {
        return;
    }
    PendingRebroadcast& rebroadcast = backend->rebroadcasts.emplace_back();
    rebroadcast.from = received.from;
    rebroadcast.id = received.id;
    rebroadcast.length = length;
    memcpy(rebroadcast.frame, frame, length);
    MeshtasticHeader header = received;
    header.hopLimit--;
    // This node keeps no routes, and other nodes drop a packet with the next hop of another node
    header.nextHop = 0;
    header.relayNode = (uint8_t)backend->nodeNum;
    meshtastic_write_header(header, rebroadcast.frame);
    const uint32_t delayMs = getRebroadcastDelayMs(backend, snr);
    rebroadcast.dueMs = getMillis() + delayMs;
    mesh_host_schedule_tick(backend->host, delayMs);
}

/** Another node sent the packet on, so this node doesn't have to, also when it waits in the transmit queue */
void cancelRebroadcast(Backend* backend, uint32_t from, uint32_t id) {
    std::erase_if(backend->rebroadcasts, [from, id](const PendingRebroadcast& rebroadcast) {
        return rebroadcast.from == from && rebroadcast.id == id;
    });
    mesh_tx_queue_cancel_tag(backend->txQueue, packetTag(from, id));
}

void sendDueRebroadcasts(Backend* backend) {
    const uint64_t nowMs = getMillis();
    while (!backend->rebroadcasts.empty()) {
        auto due = std::min_element(backend->rebroadcasts.begin(), backend->rebroadcasts.end(), [](const PendingRebroadcast& a, const PendingRebroadcast& b) {
            return a.dueMs < b.dueMs;
        });
        if (due->dueMs > nowMs) {
            mesh_host_schedule_tick(backend->host, static_cast<uint32_t>(due->dueMs - nowMs));
            return;
        }
        mesh_tx_queue_add_tagged(backend->txQueue, due->frame, due->length, 0, packetTag(due->from, due->id));
        backend->rebroadcasts.erase(due);
    }
}

// endregion

bool onReceive(void* context, const uint8_t* frame, size_t length, float rssi, float snr) {
    auto* backend = static_cast<Backend*>(context);
    MeshtasticHeader header;
    if (!meshtastic_read_header(frame, length, &header) || length == MESHTASTIC_HEADER_SIZE ||
        length - MESHTASTIC_HEADER_SIZE > MESHTASTIC_MAX_PAYLOAD_SIZE) {
        return false;
    }
    if (header.from == backend->nodeNum) {
        // Another node sent a channel message of this node on
        for (auto& send : backend->channelSends) {
            if (send.packetId == header.id) {
                if (send.repeats < UINT8_MAX) {
                    send.repeats++;
                }
                mesh_host_set_repeats(backend->host, send.seq, send.repeats);
                break;
            }
        }
        // Nodes ignore a packet that they sent on before, so a retry has no use. The acknowledgement still has to arrive.
        const auto directSend = findDirectSend(backend, header.id);
        // The relay node is one byte, so another node can have the same one
        const bool sentOn = header.relayNode != (uint8_t)backend->nodeNum || header.hopLimit < header.hopStart;
        if (directSend != backend->directSends.end() && !directSend->relayed && sentOn) {
            directSend->relayed = true;
            // Also when the radio reported that it failed to send the packet
            mesh_host_message_transmitted(backend->host, directSend->seq, true);
            // A retry can be waiting. The queue doesn't report a cancelled frame.
            mesh_tx_queue_cancel(backend->txQueue, directSend->seq);
            directSend->queued = false;
            directSend->deadlineMs = getMillis() + getAckTimeoutMs(backend, *directSend);
        }
        return true;
    }

    const auto key = std::make_pair(header.from, header.id);
    if (std::find(backend->seenPackets.begin(), backend->seenPackets.end(), key) != backend->seenPackets.end()) {
        // Another node sent it on, unlike a retry of the sender. Nodes without hop_start don't tell.
        if (header.hopStart == 0 || header.hopLimit < header.hopStart) {
            cancelRebroadcast(backend, header.from, header.id);
        }
        acknowledgeAgain(backend, header);
        return true;
    }
    backend->seenPackets.push_back(key);
    while (backend->seenPackets.size() > SEEN_PACKETS_LIMIT) {
        backend->seenPackets.pop_front();
    }

    const MeshAddress from = toAddress(header.from);
    // The name may be known from before a restart, while the node only announces it every few hours
    const auto knownName = backend->names.find(header.from);
    mesh_host_node_heard(backend->host, &from, knownName != backend->names.end() ? knownName->second.c_str() : nullptr, rssi, snr);
    touchName(backend, header.from);
    // Also packets that this node can't read, like Meshtastic's default rebroadcast mode
    scheduleRebroadcast(backend, header, frame, length, snr);

    // A direct message with a public key has channel hash 0. The overhead makes it too short for anything else to be valid.
    const size_t payloadLength = length - MESHTASTIC_HEADER_SIZE;
    uint8_t plaintext[MESHTASTIC_MAX_PAYLOAD_SIZE];
    // A channel can hash to 0 as well, so a frame that can't be authenticated as PKI is still tried on the channels
    bool pkiKeyMissing = false;
    if (header.channelHash == 0 && header.to == backend->nodeNum && payloadLength > MESHTASTIC_PKI_OVERHEAD && hasKeyPair(backend)) {
        const auto peerKey = backend->publicKeys.find(header.from);
        const Channel* primary = findChannel(backend, 0);
        meshtastic_Data data = meshtastic_Data_init_zero;
        if (peerKey == backend->publicKeys.end()) {
            pkiKeyMissing = true;
        } else {
            touchPublicKey(backend, header.from);
            if (primary != nullptr &&
                meshtastic_pki_decrypt(backend->keyPair.privateKey, peerKey->second.data(), header.id, header.from, frame + MESHTASTIC_HEADER_SIZE, payloadLength, plaintext) &&
                meshtastic_decode(meshtastic_Data_fields, plaintext, payloadLength - MESHTASTIC_PKI_OVERHEAD, &data)) {
                // Acknowledgements are routing messages, which are encrypted with the primary channel
                onData(backend, *primary, header, data, true, rssi, snr);
                return true;
            }
        }
    }

    // The 1-byte hash can match several channels: the one that decodes to a valid Data message wins
    for (const auto& channel : backend->channels) {
        if (channel.hash != header.channelHash) {
            continue;
        }
        meshtastic_Data data = meshtastic_Data_init_zero;
        // A wrong key can decode to a Data message without a port
        if (meshtastic_crypt(channel.key, header.id, header.from, frame + MESHTASTIC_HEADER_SIZE, plaintext, payloadLength) &&
            meshtastic_decode(meshtastic_Data_fields, plaintext, payloadLength, &data) && data.portnum != meshtastic_PortNum_UNKNOWN_APP) {
            onData(backend, channel, header, data, false, rssi, snr);
            return true;
        }
    }

    if (pkiKeyMissing) {
        // The sender may have learned this node's key without this node having learned its own. Ask for it, and let a
        // copy of this frame count again once the key is known, as it can't be authenticated now.
        // Removed by its own id before the request, which records an outgoing packet of its own
        std::erase(backend->seenPackets, key);
        requestPublicKey(backend, header.from);
    }
    return false;
}

void onTick(void* context) {
    auto* backend = static_cast<Backend*>(context);
    mesh_tx_queue_pump(backend->txQueue);
    const uint64_t nowMs = getMillis();
    const bool wasPersisted = backend->keyPersisted;
    retryPersistKeyPair(backend);
    if (!wasPersisted && backend->keyPersisted) {
        // The announcements until now had no key, so peers learn it now instead of at the next periodic one
        sendNodeInfo(backend);
    }
    if (backend->keysDirty) {
        savePublicKeys(backend);
    }
    if (backend->namesDirty) {
        saveNames(backend);
    }
    sendDueRebroadcasts(backend);
    if (nowMs - backend->lastNodeInfoMs >= NODE_INFO_INTERVAL_MS) {
        sendNodeInfo(backend);
    }
    updateDirectSends(backend);
}

error_t sendText(void* context, uint32_t seq, const MeshAddress* to, uint8_t channelIndex, const char* text) {
    auto* backend = static_cast<Backend*>(context);

    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    const size_t textLength = strlen(text);
    if (textLength > sizeof(data.payload.bytes)) {
        return ERROR_OUT_OF_RANGE;
    }
    if (to != nullptr) {
        if (to->length != 4) {
            return ERROR_INVALID_ARGUMENT;
        }
        if (backend->directSends.size() >= DIRECT_SENDS_LIMIT) {
            return ERROR_RESOURCE;
        }
        DirectSend& send = backend->directSends.emplace_back();
        send.packetId = newPacketId();
        send.seq = seq;
        send.to = to->bytes[0] | (to->bytes[1] << 8) | (to->bytes[2] << 16) | ((uint32_t)to->bytes[3] << 24);
        send.text = text;
        send.deadlineMs = getMillis() + KEY_TIMEOUT_MS;
        updateDirectSend(backend, send);
        return ERROR_NONE;
    }
    memcpy(data.payload.bytes, text, textLength);
    data.payload.size = static_cast<pb_size_t>(textLength);

    MeshtasticHeader header;
    header.id = newPacketId();
    header.to = MESHTASTIC_BROADCAST;
    const Channel* channel = findChannel(backend, channelIndex);
    if (channel == nullptr) {
        return ERROR_NOT_FOUND;
    }
    if (!transmit(backend, *channel, header, data, seq)) {
        return ERROR_RESOURCE;
    }
    backend->channelSends.push_back({ .packetId = header.id, .seq = seq, .repeats = 0 });
    while (backend->channelSends.size() > CHANNEL_SENDS_LIMIT) {
        backend->channelSends.pop_front();
    }
    return ERROR_NONE;
}

error_t getChannels(void* context, MeshChannel* channels, size_t maxCount, size_t* count) {
    auto* backend = static_cast<Backend*>(context);
    *count = 0;
    for (const auto& channel : backend->channels) {
        if (*count >= maxCount) {
            break;
        }
        MeshChannel& out = channels[(*count)++];
        out = {};
        out.index = channel.index;
        strncpy(out.name, channel.name, MESH_NAME_MAX_LENGTH);
        memcpy(out.key, channel.key.bytes, channel.key.length);
        out.key_length = channel.key.length;
    }
    return ERROR_NONE;
}

error_t getChannelUri(void* context, uint8_t index, char* uri, size_t uriSize) {
    auto* backend = static_cast<Backend*>(context);
    const Channel* channel = findChannel(backend, index);
    if (channel == nullptr) {
        return ERROR_NOT_FOUND;
    }
    // Meshtastic names a primary channel without a name after the modem preset
    const char* name = channel->followsPreset ? "" : channel->name;
    // Meshtastic channel names have at most 11 characters
    if (strlen(name) > 11) {
        return ERROR_OUT_OF_RANGE;
    }
    return meshtastic_build_channel_url(name, channel->key.bytes, channel->key.length, uri, uriSize) ? ERROR_NONE : ERROR_BUFFER_OVERFLOW;
}

error_t setChannel(void* context, const MeshChannel* channel) {
    auto* backend = static_cast<Backend*>(context);
    MeshtasticChannelKey key {};
    if (!meshtastic_expand_psk(channel->key, channel->key_length, &key)) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (findChannel(backend, channel->index) == nullptr && backend->channels.size() >= MAX_CHANNELS) {
        return ERROR_RESOURCE;
    }
    addChannel(backend, channel->index, channel->name, key);
    saveChannels(backend);
    return ERROR_NONE;
}

error_t removeChannel(void* context, uint8_t index) {
    auto* backend = static_cast<Backend*>(context);
    // Meshtastic needs the primary channel to place the node in a frequency slot
    if (index == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    const size_t removed = std::erase_if(backend->channels, [index](const Channel& existing) { return existing.index == index; });
    if (removed == 0) {
        return ERROR_NOT_FOUND;
    }
    saveChannels(backend);
    return ERROR_NONE;
}

// endregion

void onTransmitDone(void* context, MeshTransmitResult result) {
    mesh_tx_queue_on_transmit_done(static_cast<Backend*>(context)->txQueue, result);
}

void cancelSend(void* context, uint32_t seq) {
    auto* backend = static_cast<Backend*>(context);
    std::erase_if(backend->directSends, [seq](const DirectSend& send) { return send.seq == seq; });
    mesh_tx_queue_cancel(backend->txQueue, seq);
}

error_t sendRaw(void* context, const uint8_t* data, size_t length) {
    return mesh_tx_queue_add(static_cast<Backend*>(context)->txQueue, data, length, 0);
}

void getTxQueueInfo(void* context, uint32_t* length, bool* dutyCycleBlocked) {
    mesh_tx_queue_get_info(static_cast<Backend*>(context)->txQueue, length, dutyCycleBlocked);
}

} // namespace

const MeshBackendApi meshtastic_backend_api = {
    .id = "meshtastic",
    .create = create,
    .destroy = destroy,
    .presets = PRESET_NAMES.data(),
    .get_radio_profile = getRadioProfile,
    .get_preset_region = nullptr,
    .get_preset_network = nullptr,
    .on_start = onStart,
    .on_receive = onReceive,
    .on_tick = onTick,
    .send_text = sendText,
    .get_channels = getChannels,
    .set_channel = setChannel,
    .get_contact_uri = nullptr,
    .is_valid_contact_address = isValidContactAddress,
    .on_node_name_changed = onNodeNameChanged,
    .remove_channel = removeChannel,
    .send_advert = nullptr,
    .on_transmit_done = onTransmitDone,
    .cancel_send = cancelSend,
    .on_contact_removed = onContactRemoved,
    .set_contact_path = nullptr,
    .get_contact_path = nullptr,
    .reset_contact_path = nullptr,
    .features = MESH_FEATURE_KEYED_CHANNELS | MESH_FEATURE_TELEMETRY | MESH_FEATURE_FIXED_PRIMARY_CHANNEL,
    .request_telemetry = requestTelemetry,
    .send_raw = sendRaw,
    .get_tx_queue_info = getTxQueueInfo,
    .get_channel_uri = getChannelUri,
};
