// SPDX-License-Identifier: Apache-2.0
#include <mesh_meshcore/meshcore_backend.h>
#include <mesh_meshcore/meshcore_lpp.h>
#include <mesh_meshcore/meshcore_protocol.h>

#include <mesh/backend.h>
#include <mesh/random.h>

#include <Mesh.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/StaticPoolPacketManager.h>

#include <tactility/Memory.hpp>
#include <tactility/std/deque.hpp>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <tactility/filesystem/file.h>
#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/time.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/stat.h>

constexpr auto* TAG = "meshcore";

namespace {

constexpr size_t MAX_CONTACTS = 64;
constexpr size_t MAX_CHANNELS = 8;
constexpr uint64_t ADVERT_INTERVAL_MS = 12ULL * 3600 * 1000;
/** How long to wait before a flooded advert that failed is tried again */
constexpr uint64_t ADVERT_RETRY_MS = 60 * 1000;
/** How long to wait for the acknowledgement of one attempt */
constexpr uint64_t ACK_TIMEOUT_MS = 20 * 1000;
/** The attempt number of a message is 2 bits wide, so there are 4 attempts */
constexpr uint8_t MAX_RETRIES = 3;
/** The deadline of a message whose packet hasn't been transmitted yet. The wait for the ACK starts once it was. */
constexpr uint64_t WAITING_FOR_TRANSMISSION = UINT64_MAX;
/** The attempts over a known path come first, and flooding takes over for the others */
constexpr uint8_t PATH_ATTEMPTS = 2;
constexpr size_t RECENT_TEXTS_LIMIT = 32;
constexpr size_t CHANNEL_SENDS_LIMIT = 8;
constexpr int64_t MIN_VALID_WALL_TIME = 1700000000;
constexpr size_t MESHCORE_MAX_PATH_SIZE = MAX_PATH_SIZE;
/** The packets that can be queued, received or sent at the same time */
constexpr int PACKET_POOL_SIZE = 16;
/** The delay of an acknowledgement, like MeshCore's companion firmware */
constexpr uint32_t ACK_DELAY_MS = 200;
/** How often the mesh runs while it has work: a transmission, or packets that wait */
constexpr uint32_t BUSY_TICK_MS = 20;
constexpr uint32_t WAITING_TICK_MS = 200;
/** The minimum SNR that a spreading factor needs, from SF7 to SF12, as MeshCore scores received packets */
constexpr float SNR_THRESHOLDS[] = { -7.5f, -10.0f, -12.5f, -15.0f, -17.5f, -20.0f };

struct Contact {
    uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE];
    char name[MESH_NAME_MAX_LENGTH + 1];
};

struct Channel {
    uint8_t index;
    char name[MESH_NAME_MAX_LENGTH + 1];
    uint8_t key[16];
    mesh::GroupChannel group;
};

/** A channel message of this node. Channel messages aren't acknowledged, so repeaters sending it on again is the only sign that it got out. */
struct ChannelSend {
    uint32_t seq;
    uint8_t packetHash[MAX_HASH_SIZE];
    uint8_t repeats;
    /** The library is done with the packet */
    bool done;
};

/** The repeaters between this node and a contact, in the order of sending to the contact */
struct KnownPath {
    uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE];
    uint8_t length;
    uint8_t hashSize;
    uint8_t hops[MESHCORE_MAX_PATH_SIZE];
};

/** A direct message that waits for an acknowledgement. Every attempt has its own acknowledgement hash. */
struct PendingSend {
    uint32_t seq;
    uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE];
    uint32_t timestamp;
    tt::std::string text;
    /** The attempts below this number go over @a path, unless it was set by the user */
    uint8_t pathAttempts;
    /** A path that the user set replaces flooding, so all attempts go over it */
    bool manualPath;
    KnownPath path;
    /** 0 for the first transmission */
    uint8_t attempt;
    uint32_t ackHashes[MAX_RETRIES + 1];
    /** The packet of the latest attempt */
    uint8_t packetHash[MAX_HASH_SIZE];
    uint64_t deadlineMs;
};

/** A telemetry request that waits for its response, which repeats the tag */
struct PendingTelemetry {
    uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE];
    uint32_t tag;
};

/** The telemetry requests that wait for a response. Older ones are given up. */
constexpr size_t PENDING_TELEMETRY_LIMIT = 8;

constexpr auto* PUBLIC_CHANNEL_NAME = "Public";

uint64_t getMillis() {
    return get_micros_since_boot() / 1000;
}

bool isWallTimeValid() {
    return static_cast<int64_t>(time(nullptr)) >= MIN_VALID_WALL_TIME;
}

/** MeshCore uses seconds since the epoch, or uptime when the clock was never set */
uint32_t getTimestamp() {
    const int64_t now = (int64_t)time(nullptr);
    return (now >= MIN_VALID_WALL_TIME) ? (uint32_t)now : (uint32_t)(getMillis() / 1000);
}

// region Adapters of the MeshCore library

/**
 * The radio of the host. The library polls it: a received frame waits here until the library reads it,
 * and a transmission is complete once the host reported it.
 */
class HostRadio final : public mesh::Radio {
    struct Frame {
        uint8_t data[MAX_TRANS_UNIT];
        size_t length;
        float rssi;
        float snr;
    };

    MeshHost* host;
    tt::std::deque<Frame> received;
    float lastRssi = 0.0f;
    float lastSnr = 0.0f;
    /** A frame to transmit */
    struct Outgoing {
        uint8_t data[MAX_TRANS_UNIT];
        size_t length = 0;
        uint8_t hash[MAX_HASH_SIZE] = {};
        bool active = false;
        /** It waits for the host to be free, or for a retry after the channel was busy */
        bool pending = false;
        bool inFlight = false;
        /** Its message was cancelled, so it isn't tried again */
        bool cancelled = false;
        uint64_t busySinceMs = 0;
        uint64_t retryAtMs = 0;
    };
    /** The frame that the library waits for */
    Outgoing current;
    bool txComplete = false;
    /**
     * A frame that the library stopped waiting for. The host can take longer than the library expects, e.g. while it
     * listens before talking or receives a packet, so it's still sent and its outcome is reported later.
     */
    Outgoing late;

    struct LateResult {
        uint8_t hash[MAX_HASH_SIZE];
        bool transmitted;
    };
    tt::std::deque<LateResult> lateResults;

    void finishLate(bool transmitted) {
        LateResult& result = lateResults.emplace_back();
        memcpy(result.hash, late.hash, MAX_HASH_SIZE);
        result.transmitted = transmitted;
        late = {};
    }

    /** Whether the frame waits to be started, and its retry time has come */
    static bool isDue(const Outgoing& frame, uint64_t nowMs) {
        return frame.active && frame.pending && frame.retryAtMs <= nowMs;
    }

    void tryStart() {
        if (current.inFlight || late.inFlight || mesh_host_is_transmitting(host)) {
            return;
        }
        const uint64_t nowMs = getMillis();
        // The late frame goes first, as the library's frame came after it
        Outgoing* frame = isDue(late, nowMs) ? &late : (isDue(current, nowMs) ? &current : nullptr);
        if (frame == nullptr) {
            return;
        }
        const error_t result = mesh_host_transmit_now(host, frame->data, frame->length);
        if (result == ERROR_NONE) {
            frame->inFlight = true;
            frame->pending = false;
        } else if (result != ERROR_INVALID_STATE && result != ERROR_NOT_ALLOWED) {
            // A frame of the library that can't be transmitted times out in the library
            frame->pending = false;
            if (frame == &late) {
                finishLate(false);
            }
        }
    }

public:
    explicit HostRadio(MeshHost* host) : host(host) {}

    static constexpr size_t RECEIVE_LIMIT = 8;

    /** @return false when the frame was dropped, because too many frames wait */
    bool receive(const uint8_t* data, size_t length, float rssi, float snr) {
        if (received.size() >= RECEIVE_LIMIT || length > MAX_TRANS_UNIT) {
            return false;
        }
        Frame& frame = received.emplace_back();
        memcpy(frame.data, data, length);
        frame.length = length;
        // The library converts the SNR to an integer, so a radio that doesn't report it counts as 0 dB
        frame.rssi = std::isnan(rssi) ? 0.0f : rssi;
        frame.snr = std::isnan(snr) ? 0.0f : snr;
        return true;
    }

    bool hasReceived() const { return !received.empty(); }

    bool isBusy() const { return current.active || late.active; }

    /** Whether the library stopped waiting for the packet with @a hash, while the host still sends it */
    bool isLate(const uint8_t hash[MAX_HASH_SIZE]) const {
        return late.active && memcmp(late.hash, hash, MAX_HASH_SIZE) == 0;
    }

    /** Takes the outcome of a frame that the library stopped waiting for. @return false when there is none */
    bool takeLateResult(uint8_t hash[MAX_HASH_SIZE], bool* transmitted) {
        if (lateResults.empty()) {
            return false;
        }
        memcpy(hash, lateResults.front().hash, MAX_HASH_SIZE);
        *transmitted = lateResults.front().transmitted;
        lateResults.pop_front();
        return true;
    }

    void transmitDone(MeshTransmitResult result) {
        Outgoing* frame = late.inFlight ? &late : (current.inFlight ? &current : nullptr);
        if (frame == nullptr) {
            return;
        }
        frame->inFlight = false;
        bool transmitted = false;
        bool finished = true;
        if (result == MESH_TRANSMIT_DONE) {
            transmitted = true;
        } else if (result == MESH_TRANSMIT_CHANNEL_BUSY && !frame->cancelled) {
            const uint64_t nowMs = getMillis();
            if (frame->busySinceMs == 0) {
                frame->busySinceMs = nowMs;
            }
            if (nowMs - frame->busySinceMs < mesh_host_get_channel_busy_limit_ms(host)) {
                frame->retryAtMs = nowMs + MESH_CHANNEL_BUSY_RETRY_DELAY_MS;
                frame->pending = true;
                finished = false;
            } else {
                mesh_host_frame_dropped(host);
            }
        }
        if (!finished) {
            return;
        }
        if (frame == &late) {
            finishLate(transmitted);
        } else if (transmitted) {
            txComplete = true;
        }
        // A frame of the library that wasn't transmitted times out in the library
    }

    /** Stops sending the packet with @a hash when it waits for the radio or for a retry */
    void cancel(const uint8_t hash[MAX_HASH_SIZE]) {
        for (Outgoing* frame : { &current, &late }) {
            if (!frame->active || memcmp(frame->hash, hash, MAX_HASH_SIZE) != 0) {
                continue;
            }
            frame->cancelled = true;
            frame->pending = false;
            if (frame == &late && !frame->inFlight) {
                finishLate(false);
            }
        }
    }

    int recvRaw(uint8_t* bytes, int size) override {
        if (received.empty()) {
            return 0;
        }
        const Frame& frame = received.front();
        const int length = std::min(static_cast<int>(frame.length), size);
        memcpy(bytes, frame.data, length);
        lastRssi = frame.rssi;
        lastSnr = frame.snr;
        received.pop_front();
        return length;
    }

    uint32_t getEstAirtimeFor(int length) override {
        return mesh_host_get_airtime_ms(host, length);
    }

    float packetScore(float snr, int length) override {
        MeshRadioProfile profile;
        mesh_host_get_radio_profile(host, &profile);
        const int32_t sf = profile.spreading_factor;
        if (sf < 7 || sf > 12 || snr < SNR_THRESHOLDS[sf - 7]) {
            return 0.0f;
        }
        const float successRate = (snr - SNR_THRESHOLDS[sf - 7]) / 10.0f;
        const float collisionPenalty = 1.0f - (static_cast<float>(length) / 256.0f);
        return std::clamp(successRate * collisionPenalty, 0.0f, 1.0f);
    }

    bool startSendRaw(const uint8_t* bytes, int length) override {
        mesh::Packet packet;
        if (length <= 0 || length > static_cast<int>(MAX_TRANS_UNIT) || !mesh_host_fits_duty_cycle(host, length) ||
            !packet.readFrom(bytes, static_cast<uint8_t>(length))) {
            return false;
        }
        current = {};
        memcpy(current.data, bytes, length);
        current.length = length;
        packet.calculatePacketHash(current.hash);
        current.active = true;
        current.pending = true;
        txComplete = false;
        tryStart();
        return true;
    }

    bool isSendComplete() override { return txComplete; }

    void onSendFinished() override {
        // The library gave up on a frame that the host still sends, or that waits for a retry
        if (current.active && !txComplete && !current.cancelled && (current.inFlight || current.pending)) {
            if (late.active) {
                // Only one frame can wait like this. The older one is given up.
                if (late.inFlight) {
                    current = {};
                    txComplete = false;
                    return;
                }
                finishLate(false);
            }
            late = current;
        }
        current = {};
        txComplete = false;
    }

    void loop() override { tryStart(); }

    bool isInRecvMode() const override { return !mesh_host_is_transmitting(host); }

    bool isReceiving() override { return mesh_host_is_receiving(host); }

    float getLastRSSI() const override { return lastRssi; }

    float getLastSNR() const override { return lastSnr; }
};

class Clock final : public mesh::MillisecondClock {
public:
    unsigned long getMillis() override { return static_cast<unsigned long>(::getMillis()); }
};

class Random final : public mesh::RNG {
public:
    void random(uint8_t* destination, size_t size) override { mesh_random(destination, size); }
};

/** The system clock. MeshCore nodes don't set it, as Tactility keeps the time. */
class SystemClock final : public mesh::RTCClock {
public:
    uint32_t getCurrentTime() override { return getTimestamp(); }
    void setCurrentTime(uint32_t) override {}
};

// endregion

class Node;

struct Backend {
    MeshHost* host = nullptr;
    HostRadio radio;
    Clock clock;
    Random random;
    SystemClock systemClock;
    StaticPoolPacketManager packets { PACKET_POOL_SIZE };
    SimpleMeshTables tables;
    Node* node = nullptr;
    /** The library runs once the radio started */
    bool started = false;
    tt::std::vector<Contact> contacts;
    tt::std::vector<Channel> channels;
    tt::std::vector<PendingSend> pendingSends;
    /** Paths that a contact sent back. They are lost on restart. */
    tt::std::vector<KnownPath> knownPaths;
    /** Paths that the user set. They are kept across restarts and used instead of the learned ones. */
    tt::std::vector<KnownPath> manualPaths;
    tt::std::deque<ChannelSend> channelSends;
    /** Timestamp and sender of received direct messages, to drop the retries of a message that arrived already */
    tt::std::deque<uint64_t> recentTexts;
    uint64_t lastAdvertMs = 0;
    /** Wall time of the last flooded advert, 0 when unknown */
    uint32_t lastFloodAdvertTime = 0;
    /** The advert that follows a start waits for a valid clock, to see whether the last flooded one is recent enough */
    bool floodAdvertPending = false;
    /** A failed flooded advert isn't tried again before this uptime */
    uint64_t nextFloodAdvertMs = 0;
    /** The contacts changed and are written at the next tick, so that many adverts cause one write */
    bool contactsDirty = false;
    tt::std::deque<PendingTelemetry> pendingTelemetry;

    explicit Backend(MeshHost* host) : host(host), radio(host) {}
};

// region Persistence

/** Runs @a work on the file operations task, as the service thread can't access files */
template <typename Work>
bool runFileWork(Backend* backend, Work work) {
    return mesh_host_run_file_work(backend->host, [](void* context) { (*static_cast<Work*>(context))(); }, &work) == ERROR_NONE;
}

bool getPath(Backend* backend, const char* name, char* path, size_t size) {
    return mesh_host_get_data_path(backend->host, name, path, size) == ERROR_NONE;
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

/**
 * identity.bin holds the public key, then the private key.
 * @return false when the file can't be read. A new identity would replace the one that contacts know.
 */
bool loadOrCreateIdentity(Backend* backend, mesh::LocalIdentity& identity) {
    constexpr size_t SIZE = PUB_KEY_SIZE + PRV_KEY_SIZE;
    char path[FILE_MAX_PATH_STRING_LENGTH];
    const bool hasPath = getPath(backend, "identity.bin", path, sizeof(path));
    tt::std::vector<uint8_t> data;
    const error_t error = hasPath ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return false;
    }
    if (error == ERROR_NONE && data.size() == SIZE) {
        // The library reads the private key first
        uint8_t keys[SIZE];
        memcpy(keys, data.data() + PUB_KEY_SIZE, PRV_KEY_SIZE);
        memcpy(keys + PRV_KEY_SIZE, data.data(), PUB_KEY_SIZE);
        identity.readFrom(keys, SIZE);
        return true;
    }
    if (error == ERROR_NONE) {
        setAside(path);
    }
    identity = mesh::LocalIdentity(&backend->random);
    uint8_t keys[SIZE];
    identity.writeTo(keys, SIZE);
    uint8_t file[SIZE];
    memcpy(file, keys + PRV_KEY_SIZE, PUB_KEY_SIZE);
    memcpy(file + PUB_KEY_SIZE, keys, PRV_KEY_SIZE);
    if (!hasPath || !writeFile(path, file, SIZE)) {
        LOG_E(TAG, "Failed to save the identity");
    }
    return true;
}

/** @return false when the file can't be read, as a save would then replace the contacts in it */
bool loadContacts(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    const error_t error = getPath(backend, "contacts.bin", path, sizeof(path)) ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE) {
        return error == ERROR_NOT_FOUND;
    }
    for (size_t offset = 0; offset + sizeof(Contact) <= data.size() && backend->contacts.size() < MAX_CONTACTS; offset += sizeof(Contact)) {
        Contact contact;
        memcpy(&contact, data.data() + offset, sizeof(Contact));
        contact.name[MESH_NAME_MAX_LENGTH] = '\0';
        backend->contacts.push_back(contact);
    }
    return true;
}

/** The contacts stay dirty when the write failed, so the next tick tries again */
void saveContacts(Backend* backend) {
    bool saved = false;
    runFileWork(backend, [backend, &saved] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        saved = getPath(backend, "contacts.bin", path, sizeof(path)) &&
            writeFile(path, reinterpret_cast<const uint8_t*>(backend->contacts.data()), backend->contacts.size() * sizeof(Contact));
    });
    backend->contactsDirty = !saved;
}

/** @return false when the file can't be read, as a save would then replace the paths in it */
bool loadManualPaths(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    const error_t error = getPath(backend, "paths.bin", path, sizeof(path)) ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE) {
        return error == ERROR_NOT_FOUND;
    }
    for (size_t offset = 0; offset + sizeof(KnownPath) <= data.size() && backend->manualPaths.size() < MAX_CONTACTS; offset += sizeof(KnownPath)) {
        KnownPath knownPath;
        memcpy(&knownPath, data.data() + offset, sizeof(KnownPath));
        if (knownPath.length > 0 && knownPath.hashSize >= 1 && knownPath.hashSize <= 4 && knownPath.length * knownPath.hashSize <= MESHCORE_MAX_PATH_SIZE) {
            backend->manualPaths.push_back(knownPath);
        }
    }
    return true;
}

/** Writes the proposed list. The list in use only changes after this succeeded. */
bool saveManualPaths(Backend* backend, const tt::std::vector<KnownPath>& paths) {
    bool saved = false;
    runFileWork(backend, [backend, &paths, &saved] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        saved = getPath(backend, "paths.bin", path, sizeof(path)) &&
            writeFile(path, reinterpret_cast<const uint8_t*>(paths.data()), paths.size() * sizeof(KnownPath));
    });
    return saved;
}

void loadLastFloodAdvertTime(Backend* backend) {
    backend->lastFloodAdvertTime = 0;
    runFileWork(backend, [backend] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        tt::std::vector<uint8_t> data;
        if (getPath(backend, "advert_time.bin", path, sizeof(path)) && readFile(path, data) == ERROR_NONE && data.size() == sizeof(uint32_t)) {
            memcpy(&backend->lastFloodAdvertTime, data.data(), sizeof(uint32_t));
        }
    });
}

void saveLastFloodAdvertTime(Backend* backend) {
    runFileWork(backend, [backend] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        if (getPath(backend, "advert_time.bin", path, sizeof(path))) {
            writeFile(path, reinterpret_cast<const uint8_t*>(&backend->lastFloodAdvertTime), sizeof(uint32_t));
        }
    });
}

void addChannel(Backend* backend, uint8_t index, const char* name, const uint8_t key[16]) {
    Channel channel {};
    channel.index = index;
    strncpy(channel.name, name, MESH_NAME_MAX_LENGTH);
    memcpy(channel.key, key, 16);
    memcpy(channel.group.secret, key, 16);
    mesh::Utils::sha256(channel.group.hash, PATH_HASH_SIZE, key, 16);
    std::erase_if(backend->channels, [index](const Channel& existing) { return existing.index == index; });
    backend->channels.push_back(channel);
    std::sort(backend->channels.begin(), backend->channels.end(), [](const Channel& a, const Channel& b) { return a.index < b.index; });
}

// File: records of index (1) + name (32) + key (16). The format is the one of older versions, which can read a file back.
// A save replaces the file as a whole, so a file that is whole records is complete and an empty one is an empty list.
constexpr size_t CHANNEL_RECORD_SIZE = 1 + MESH_NAME_MAX_LENGTH + 1 + 16;

/**
 * Adds the channels of a saved file.
 * @return false when the file ends in a partial record, in which case no channel was added
 */
bool parseChannels(Backend* backend, const tt::std::vector<uint8_t>& data) {
    if (data.size() % CHANNEL_RECORD_SIZE != 0) {
        return false;
    }
    for (size_t offset = 0; offset < data.size(); offset += CHANNEL_RECORD_SIZE) {
        char name[MESH_NAME_MAX_LENGTH + 1];
        memcpy(name, data.data() + offset + 1, sizeof(name));
        name[MESH_NAME_MAX_LENGTH] = '\0';
        addChannel(backend, data[offset], name, data.data() + offset + 1 + sizeof(name));
    }
    return true;
}

/** @return false when the file can't be read, as a save would then replace the channels in it */
bool loadChannels(Backend* backend) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    tt::std::vector<uint8_t> data;
    const error_t error = getPath(backend, "channels.bin", path, sizeof(path)) ? readFile(path, data) : ERROR_NOT_FOUND;
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        return false;
    }
    if (error == ERROR_NONE) {
        if (parseChannels(backend, data)) {
            return true;
        }
        setAside(path);
    }
    // Only a node without a saved list starts with the Public channel, so that it can be removed
    addChannel(backend, 0, PUBLIC_CHANNEL_NAME, MESHCORE_PUBLIC_CHANNEL_KEY);
    return true;
}

void saveChannels(Backend* backend) {
    tt::std::vector<uint8_t> data;
    for (const auto& channel : backend->channels) {
        data.push_back(channel.index);
        data.insert(data.end(), channel.name, channel.name + MESH_NAME_MAX_LENGTH + 1);
        data.insert(data.end(), channel.key, channel.key + 16);
    }
    bool saved = false;
    runFileWork(backend, [backend, &data, &saved] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        saved = getPath(backend, "channels.bin", path, sizeof(path)) && writeFile(path, data.data(), data.size());
    });
    if (!saved) {
        LOG_E(TAG, "Failed to save the channels");
    }
}

// endregion

MeshAddress toAddress(const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE]) {
    MeshAddress address {};
    address.length = MESHCORE_PUBLIC_KEY_SIZE;
    memcpy(address.bytes, publicKey, MESHCORE_PUBLIC_KEY_SIZE);
    return address;
}

Contact* findContact(Backend* backend, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE]) {
    for (auto& contact : backend->contacts) {
        if (memcmp(contact.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0) {
            return &contact;
        }
    }
    return nullptr;
}

/**
 * The nodes whose key starts with @a hash: the heard nodes, and the contacts that the user saved.
 * A saved contact may not be heard yet, e.g. when it advertises rarely, and its messages must be readable too.
 */
tt::std::vector<Contact> findSenders(Backend* backend, uint8_t hash) {
    struct Search {
        uint8_t hash;
        tt::std::vector<Contact> senders;
    } search { .hash = hash, .senders = {} };
    for (const auto& contact : backend->contacts) {
        if (contact.publicKey[0] == hash) {
            search.senders.push_back(contact);
        }
    }
    mesh_host_for_each_contact(backend->host, [](const MeshAddress* address, const char* name, void* context) {
        auto* search = static_cast<Search*>(context);
        if (address->length != MESHCORE_PUBLIC_KEY_SIZE || address->bytes[0] != search->hash) {
            return true;
        }
        for (const auto& sender : search->senders) {
            if (memcmp(sender.publicKey, address->bytes, MESHCORE_PUBLIC_KEY_SIZE) == 0) {
                return true;
            }
        }
        Contact& contact = search->senders.emplace_back();
        memcpy(contact.publicKey, address->bytes, MESHCORE_PUBLIC_KEY_SIZE);
        strncpy(contact.name, name, MESH_NAME_MAX_LENGTH);
        contact.name[MESH_NAME_MAX_LENGTH] = '\0';
        return true;
    }, &search);
    return search.senders;
}

const KnownPath* findKnownPath(Backend* backend, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE]) {
    for (const auto& path : backend->manualPaths) {
        if (memcmp(path.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0) {
            return &path;
        }
    }
    for (const auto& path : backend->knownPaths) {
        if (memcmp(path.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0) {
            return &path;
        }
    }
    return nullptr;
}

void forgetPath(Backend* backend, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE]) {
    std::erase_if(backend->knownPaths, [publicKey](const KnownPath& path) {
        return memcmp(path.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0;
    });
}

/** @param pathLength the path length as the library encodes it: the hash size above the hop count */
void learnPath(Backend* backend, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], const uint8_t* hops, uint8_t pathLength) {
    KnownPath path {};
    memcpy(path.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE);
    path.length = pathLength & 63;
    path.hashSize = (pathLength >> 6) + 1;
    memcpy(path.hops, hops, static_cast<size_t>(path.length) * path.hashSize);
    forgetPath(backend, publicKey);
    if (backend->knownPaths.size() >= MAX_CONTACTS) {
        backend->knownPaths.erase(backend->knownPaths.begin());
    }
    backend->knownPaths.push_back(path);
}

uint8_t encodePathLength(const KnownPath& path) {
    return static_cast<uint8_t>(((path.hashSize - 1) << 6) | (path.length & 63));
}

uint32_t readU32(const uint8_t* data) {
    return data[0] | (data[1] << 8) | (data[2] << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

/** Identifies a message by its time, sender and text, and not by its attempt number, so that its retries get the same id */
uint64_t getTextId(uint32_t timestamp, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], const char* text) {
    uint64_t hash = 14695981039346656037ULL;
    const auto add = [&hash](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ULL; };
    for (size_t i = 0; i < sizeof(timestamp); i++) {
        add(static_cast<uint8_t>(timestamp >> (8 * i)));
    }
    for (size_t i = 0; i < MESHCORE_PUBLIC_KEY_SIZE; i++) {
        add(publicKey[i]);
    }
    for (; *text != '\0'; text++) {
        add(static_cast<uint8_t>(*text));
    }
    return hash;
}

/** A MeshCore node on the host's radio. The library routes, encrypts and schedules, this class connects it to the host. */
class Node final : public mesh::Mesh {
    Backend* backend;
    /** The candidates of the latest searchPeersByHash() */
    tt::std::vector<Contact> senders;

    void completeSend(uint32_t ackHash) {
        // An acknowledgement of an earlier attempt that arrives late counts too
        for (auto iterator = backend->pendingSends.begin(); iterator != backend->pendingSends.end(); ++iterator) {
            if (std::find(iterator->ackHashes, iterator->ackHashes + iterator->attempt + 1, ackHash) != iterator->ackHashes + iterator->attempt + 1) {
                mesh_host_set_delivery(backend->host, iterator->seq, MESH_DELIVERY_DELIVERED);
                backend->pendingSends.erase(iterator);
                return;
            }
        }
    }

    bool onTelemetryResponse(const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], const uint8_t* data, size_t length) {
        if (length < 4) {
            return false;
        }
        const uint32_t tag = readU32(data);
        const auto pending = std::find_if(backend->pendingTelemetry.begin(), backend->pendingTelemetry.end(), [publicKey, tag](const PendingTelemetry& existing) {
            return existing.tag == tag && memcmp(existing.publicKey, publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0;
        });
        if (pending == backend->pendingTelemetry.end()) {
            return false;
        }
        backend->pendingTelemetry.erase(pending);
        MeshTelemetry telemetry {};
        meshcore_lpp_decode(data + 4, length - 4, &telemetry);
        const MeshAddress address = toAddress(publicKey);
        mesh_host_telemetry_received(backend->host, &address, &telemetry);
        return true;
    }

    /**
     * Answers a telemetry request with what the host allows the requester. A flooded request is answered with the path it took,
     * so the requester learns the way back.
     */
    void answerTelemetry(const Contact& contact, const mesh::Packet* request, const uint8_t* secret, const uint8_t* data, size_t length) {
        const MeshAddress address = toAddress(contact.publicKey);
        uint32_t permissions = mesh_host_get_telemetry_permissions(backend->host, &address);
        // The requester can ask for less with the inverse of a mask. Its bits are those of MeshTelemetryPermission.
        if (length > 5) {
            permissions &= static_cast<uint8_t>(~data[5]);
        }
        if ((permissions & MESH_TELEMETRY_PERMISSION_BASE) == 0) {
            return;
        }
        MeshTelemetry own;
        mesh_host_get_own_telemetry(backend->host, permissions, &own);
        uint8_t response[4 + 64];
        memcpy(response, data, 4);
        const size_t responseLength = 4 + meshcore_lpp_encode(own, response + 4, 64);
        const mesh::Identity identity(contact.publicKey);
        if (request->isRouteFlood()) {
            if (mesh::Packet* reply = createPathReturn(identity, secret, request->path, request->path_len, PAYLOAD_TYPE_RESPONSE, response, responseLength)) {
                sendFloodInNetwork(reply);
            }
        } else if (mesh::Packet* reply = createDatagram(PAYLOAD_TYPE_RESPONSE, identity, secret, response, responseLength)) {
            sendToContact(contact.publicKey, reply);
        }
    }

    void onText(const Contact& contact, const mesh::Packet* packet, const uint8_t* secret, uint8_t* data, size_t length) {
        if (length <= 5) {
            return;
        }
        const uint32_t timestamp = readU32(data);
        // The decrypted data is padded with zeros, the text ends before them
        data[length] = 0;
        const char* text = reinterpret_cast<const char*>(data + 5);
        const size_t textLength = strlen(text);
        if ((data[4] >> 2) != TXT_TYPE_PLAIN) {
            return;
        }

        // The hash of the timestamp, flags and text with the sender's key proves that the message arrived.
        // The 5th byte repeats the extended attempt number and the 6th is random, to make the packet unique.
        uint8_t ack[6];
        mesh::Utils::sha256(ack, 4, data, 5 + textLength, contact.publicKey, PUB_KEY_SIZE);
        ack[4] = data[5 + textLength + 1];
        getRNG()->random(ack + 5, 1);
        if (packet->isRouteFlood()) {
            // The path that the message took tells the sender how to reach this node directly
            if (mesh::Packet* reply = createPathReturn(mesh::Identity(contact.publicKey), secret, packet->path, packet->path_len, PAYLOAD_TYPE_ACK, ack, sizeof(ack))) {
                sendFloodInNetwork(reply, ACK_DELAY_MS);
            }
        } else if (mesh::Packet* reply = createAck(ack, sizeof(ack))) {
            sendToContact(contact.publicKey, reply, ACK_DELAY_MS);
        }

        const uint64_t textId = getTextId(timestamp, contact.publicKey, text);
        if (std::find(backend->recentTexts.begin(), backend->recentTexts.end(), textId) != backend->recentTexts.end()) {
            return;
        }
        backend->recentTexts.push_back(textId);
        while (backend->recentTexts.size() > RECENT_TEXTS_LIMIT) {
            backend->recentTexts.pop_front();
        }
        const MeshAddress address = toAddress(contact.publicKey);
        const float rssi = backend->radio.getLastRSSI();
        mesh_host_node_heard(backend->host, &address, nullptr, rssi, packet->getSNR());
        mesh_host_receive_text(backend->host, &address, 0, contact.name, text, rssi, packet->getSNR(), timestamp);
    }

    static bool samePacket(const mesh::Packet* packet, const uint8_t hash[MAX_HASH_SIZE]) {
        uint8_t packetHash[MAX_HASH_SIZE];
        packet->calculatePacketHash(packetHash);
        return memcmp(packetHash, hash, MAX_HASH_SIZE) == 0;
    }

    /** Forgets the oldest channel messages that went out, beyond CHANNEL_SENDS_LIMIT. Those that wait are kept. */
    void trimChannelSends() {
        size_t count = backend->channelSends.size();
        for (auto iterator = backend->channelSends.begin(); iterator != backend->channelSends.end() && count > CHANNEL_SENDS_LIMIT;) {
            if (iterator->done) {
                iterator = backend->channelSends.erase(iterator);
                count--;
            } else {
                ++iterator;
            }
        }
    }

    void onTransmitted(const mesh::Packet* packet, bool transmitted) {
        uint8_t hash[MAX_HASH_SIZE];
        packet->calculatePacketHash(hash);
        // Reported by onLateTransmitted() once the host knows the outcome
        if (!transmitted && backend->radio.isLate(hash)) {
            return;
        }
        onTransmitted(hash, transmitted);
    }

    void onTransmitted(const uint8_t hash[MAX_HASH_SIZE], bool transmitted) {
        for (auto iterator = backend->pendingSends.begin(); iterator != backend->pendingSends.end(); ++iterator) {
            if (memcmp(hash, iterator->packetHash, MAX_HASH_SIZE) != 0) {
                continue;
            }
            mesh_host_message_transmitted(backend->host, iterator->seq, transmitted);
            if (transmitted) {
                iterator->deadlineMs = getMillis() + ACK_TIMEOUT_MS;
            } else {
                backend->pendingSends.erase(iterator);
            }
            return;
        }
        for (auto& send : backend->channelSends) {
            if (memcmp(hash, send.packetHash, MAX_HASH_SIZE) == 0) {
                send.done = true;
                mesh_host_message_transmitted(backend->host, send.seq, transmitted);
                trimChannelSends();
                return;
            }
        }
    }

protected:
    float getAirtimeBudgetFactor() const override {
        // The share of the airtime is 1 / (1 + factor)
        const uint32_t percent = mesh_host_get_duty_cycle_percent(backend->host);
        return (percent >= 100 || percent == 0) ? 0.0f : 100.0f / static_cast<float>(percent) - 1.0f;
    }

    int searchPeersByHash(const uint8_t* hash) override {
        senders = findSenders(backend, hash[0]);
        return static_cast<int>(senders.size());
    }

    void getPeerSharedSecret(uint8_t* secret, int index) override {
        self_id.calcSharedSecret(secret, senders[index].publicKey);
    }

    void onPeerDataRecv(mesh::Packet* packet, uint8_t type, int index, const uint8_t* secret, uint8_t* data, size_t length) override {
        const Contact contact = senders[index];
        if (type == PAYLOAD_TYPE_TXT_MSG) {
            onText(contact, packet, secret, data, length);
        } else if (type == PAYLOAD_TYPE_REQ && length >= 5 && data[4] == MESHCORE_REQUEST_TELEMETRY) {
            answerTelemetry(contact, packet, secret, data, length);
        } else if (type == PAYLOAD_TYPE_RESPONSE) {
            onTelemetryResponse(contact.publicKey, data, length);
        }
    }

    bool onPeerPathRecv(mesh::Packet*, int index, const uint8_t*, uint8_t* path, uint8_t pathLength, uint8_t extraType, uint8_t* extra, uint8_t extraLength) override {
        // The library doesn't check that the packet contains the whole path. The extra length wraps around when it doesn't.
        const size_t pathBytes = static_cast<size_t>(pathLength & 63) * ((pathLength >> 6) + 1);
        if (1 + pathBytes + 1 + extraLength > MAX_PACKET_PAYLOAD) {
            LOG_W(TAG, "Ignoring a path that is longer than its packet");
            return false;
        }
        const Contact contact = senders[index];
        learnPath(backend, contact.publicKey, path, pathLength);
        if (extraType == PAYLOAD_TYPE_ACK && extraLength >= 4) {
            completeSend(readU32(extra));
        } else if (extraType == PAYLOAD_TYPE_RESPONSE) {
            onTelemetryResponse(contact.publicKey, extra, extraLength);
        }
        // The library answers a flooded path with this node's path
        return true;
    }

    void onAckRecv(mesh::Packet* packet, uint32_t ackHash) override {
        const size_t before = backend->pendingSends.size();
        completeSend(ackHash);
        if (backend->pendingSends.size() != before) {
            packet->markDoNotRetransmit();
        }
    }

    void onAdvertRecv(mesh::Packet* packet, const mesh::Identity& identity, uint32_t, const uint8_t* appData, size_t appDataLength) override {
        AdvertDataParser parser(appData, static_cast<uint8_t>(appDataLength));
        if (!parser.isValid()) {
            return;
        }
        auto* contact = findContact(backend, identity.pub_key);
        if (contact == nullptr) {
            if (backend->contacts.size() >= MAX_CONTACTS) {
                backend->contacts.erase(backend->contacts.begin());
            }
            contact = &backend->contacts.emplace_back();
            *contact = {};
            memcpy(contact->publicKey, identity.pub_key, MESHCORE_PUBLIC_KEY_SIZE);
        }
        if (parser.hasName()) {
            strncpy(contact->name, parser.getName(), MESH_NAME_MAX_LENGTH);
            contact->name[MESH_NAME_MAX_LENGTH] = '\0';
        }
        backend->contactsDirty = true;
        const MeshAddress address = toAddress(identity.pub_key);
        mesh_host_advert_heard(backend->host, &address, contact->name, backend->radio.getLastRSSI(), packet->getSNR());
    }

    int searchChannelsByHash(const uint8_t* hash, mesh::GroupChannel channels[], int maxMatches) override {
        int count = 0;
        for (const auto& channel : backend->channels) {
            if (count < maxMatches && channel.group.hash[0] == hash[0]) {
                channels[count++] = channel.group;
            }
        }
        return count;
    }

    void onGroupDataRecv(mesh::Packet* packet, uint8_t type, const mesh::GroupChannel& group, uint8_t* data, size_t length) override {
        if (type != PAYLOAD_TYPE_GRP_TXT || length < 5 || (data[4] >> 2) != TXT_TYPE_PLAIN) {
            return;
        }
        const auto channel = std::find_if(backend->channels.begin(), backend->channels.end(), [&group](const Channel& candidate) {
            return memcmp(candidate.group.secret, group.secret, sizeof(group.secret)) == 0;
        });
        if (channel == backend->channels.end()) {
            return;
        }
        data[length] = 0;
        // Channel messages carry the sender's name as a "name: " prefix
        const tt::std::string text(reinterpret_cast<const char*>(data + 5));
        tt::std::string sender;
        tt::std::string body = text;
        const size_t separator = text.find(": ");
        if (separator != tt::std::string::npos) {
            sender = text.substr(0, separator);
            body = text.substr(separator + 2);
        }
        mesh_host_receive_text(backend->host, nullptr, channel->index, sender.c_str(), body.c_str(), backend->radio.getLastRSSI(), packet->getSNR(), readU32(data));
    }

    void logRx(mesh::Packet* packet, int, float) override {
        // A channel message of this node that a repeater sends on
        if (packet->getPayloadType() != PAYLOAD_TYPE_GRP_TXT) {
            return;
        }
        for (auto& send : backend->channelSends) {
            if (samePacket(packet, send.packetHash)) {
                if (send.repeats < UINT8_MAX) {
                    send.repeats++;
                }
                mesh_host_set_repeats(backend->host, send.seq, send.repeats);
                return;
            }
        }
    }

    void logTx(mesh::Packet* packet, int) override { onTransmitted(packet, true); }

    void logTxFail(mesh::Packet* packet, int) override { onTransmitted(packet, false); }

public:
    /** The outcome of a packet that the library stopped waiting for, see HostRadio::isLate() */
    void onLateTransmitted(const uint8_t hash[MAX_HASH_SIZE], bool transmitted) { onTransmitted(hash, transmitted); }

    explicit Node(Backend* backend) :
        mesh::Mesh(backend->radio, backend->clock, backend->random, backend->systemClock, backend->packets, backend->tables),
        backend(backend) {}

    /**
     * Floods a packet with the path hash size of the network, and a code that limits it to the region scope.
     * @return false when the scope's code couldn't be computed, because sending the packet without it would leave the scope
     */
    bool sendFloodInNetwork(mesh::Packet* packet, uint32_t delayMs = 0) {
        MeshNetworkSettings network;
        mesh_host_get_network(backend->host, &network);
        const auto hashSize = static_cast<uint8_t>(std::clamp<int32_t>(network.path_hash_size, 1, 3));
        if (network.region_scope[0] == '\0') {
            sendFlood(packet, delayMs, hashSize);
            return true;
        }
        uint8_t key[16];
        meshcore_scope_key(network.region_scope, key);
        uint16_t codes[2] = { 0, 0 };
        if (!meshcore_transport_code(key, packet->getPayloadType(), packet->payload, packet->payload_len, &codes[0])) {
            releasePacket(packet);
            return false;
        }
        sendFlood(packet, codes, delayMs, hashSize);
        return true;
    }

    /** Sends a packet over the known path of a contact, or floods it when there is none */
    bool sendToContact(const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], mesh::Packet* packet, uint32_t delayMs = 0) {
        if (const KnownPath* path = findKnownPath(backend, publicKey)) {
            sendDirect(packet, path->hops, encodePathLength(*path), delayMs);
            return true;
        }
        return sendFloodInNetwork(packet, delayMs);
    }

    /** A zero hop advert is a direct packet without a path, so repeaters don't send it on */
    bool sendAdvert(bool flood) {
        char name[MESH_NAME_MAX_LENGTH + 1];
        mesh_host_get_node_name(backend->host, name, sizeof(name));
        uint8_t appData[MAX_ADVERT_DATA_SIZE];
        const uint8_t appDataLength = AdvertDataBuilder(ADV_TYPE_CHAT, name).encodeTo(appData);
        mesh::Packet* packet = createAdvert(self_id, appData, appDataLength);
        if (packet == nullptr) {
            return false;
        }
        if (flood) {
            return sendFloodInNetwork(packet);
        }
        sendZeroHop(packet);
        return true;
    }

    /** Builds and sends an attempt of a direct message: over the known path for the first ones, flooded after that */
    bool sendAttempt(PendingSend& send, uint8_t attempt) {
        const size_t textLength = send.text.size();
        uint8_t data[5 + MAX_TEXT_LENGTH + 2];
        if (textLength > MAX_TEXT_LENGTH) {
            return false;
        }
        memcpy(data, &send.timestamp, 4);
        data[4] = attempt & 3;
        memcpy(data + 5, send.text.c_str(), textLength);
        mesh::Utils::sha256(reinterpret_cast<uint8_t*>(&send.ackHashes[attempt]), 4, data, 5 + textLength, self_id.pub_key, PUB_KEY_SIZE);
        uint8_t secret[PUB_KEY_SIZE];
        self_id.calcSharedSecret(secret, send.publicKey);
        mesh::Packet* packet = createDatagram(PAYLOAD_TYPE_TXT_MSG, mesh::Identity(send.publicKey), secret, data, 5 + textLength);
        if (packet == nullptr) {
            return false;
        }
        packet->calculatePacketHash(send.packetHash);
        if (attempt < send.pathAttempts || send.manualPath) {
            sendDirect(packet, send.path.hops, encodePathLength(send.path));
            return true;
        }
        return sendFloodInNetwork(packet);
    }

    /**
     * @retval ERROR_OUT_OF_RANGE when it doesn't fit in a packet
     * @retval ERROR_RESOURCE when no packet is free
     */
    error_t sendChannelText(uint32_t seq, const Channel& channel, const char* text) {
        char name[MESH_NAME_MAX_LENGTH + 1];
        mesh_host_get_node_name(backend->host, name, sizeof(name));
        uint8_t data[MAX_PACKET_PAYLOAD];
        const uint32_t timestamp = getTimestamp();
        memcpy(data, &timestamp, 4);
        data[4] = TXT_TYPE_PLAIN << 2;
        const int length = snprintf(reinterpret_cast<char*>(data + 5), sizeof(data) - 5, "%s: %s", name, text);
        if (length < 0 || 5 + length > MAX_GROUP_DATA_LENGTH) {
            return ERROR_OUT_OF_RANGE;
        }
        mesh::Packet* packet = createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, channel.group, data, 5 + length);
        if (packet == nullptr) {
            return ERROR_RESOURCE;
        }
        ChannelSend send { .seq = seq, .packetHash = {}, .repeats = 0, .done = false };
        packet->calculatePacketHash(send.packetHash);
        if (!sendFloodInNetwork(packet)) {
            return ERROR_RESOURCE;
        }
        backend->channelSends.push_back(send);
        trimChannelSends();
        return ERROR_NONE;
    }

    error_t requestTelemetry(const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], uint32_t tag) {
        // The tag, the request type, an empty permission mask and random bytes that make the packet unique
        uint8_t data[13] = {};
        memcpy(data, &tag, 4);
        data[4] = MESHCORE_REQUEST_TELEMETRY;
        getRNG()->random(data + 9, 4);
        uint8_t secret[PUB_KEY_SIZE];
        self_id.calcSharedSecret(secret, publicKey);
        mesh::Packet* packet = createDatagram(PAYLOAD_TYPE_REQ, mesh::Identity(publicKey), secret, data, sizeof(data));
        return (packet != nullptr && sendToContact(publicKey, packet)) ? ERROR_NONE : ERROR_RESOURCE;
    }

    error_t sendRaw(const uint8_t* data, size_t length) {
        mesh::Packet* packet = obtainNewPacket();
        if (packet == nullptr) {
            return ERROR_RESOURCE;
        }
        if (!tryParsePacket(packet, data, static_cast<int>(length))) {
            releasePacket(packet);
            return ERROR_INVALID_ARGUMENT;
        }
        sendPacket(packet, 1);
        return ERROR_NONE;
    }

    /** Removes the packet of a cancelled message from the queue */
    void cancel(const uint8_t hash[MAX_HASH_SIZE]) {
        backend->radio.cancel(hash);
        for (int i = 0; i < backend->packets.getOutboundTotal(); i++) {
            if (samePacket(backend->packets.getOutboundByIdx(i), hash)) {
                releasePacket(backend->packets.removeOutboundByIdx(i));
                return;
            }
        }
    }

    bool isDutyCycleBlocked() {
        return getRemainingTxBudget() < getEstAirtimeFor(MAX_TRANS_UNIT) / 2 || !mesh_host_fits_duty_cycle(backend->host, MAX_TRANS_UNIT);
    }

    uint32_t getEstAirtimeFor(int length) { return backend->radio.getEstAirtimeFor(length); }

    static constexpr size_t MAX_TEXT_LENGTH = 10 * CIPHER_BLOCK_SIZE;
};

/** Runs the library, and asks the host to call again while it has work */
void runNode(Backend* backend) {
    if (!backend->started) {
        return;
    }
    backend->node->loop();
    uint8_t hash[MAX_HASH_SIZE];
    bool transmitted = false;
    while (backend->radio.takeLateResult(hash, &transmitted)) {
        backend->node->onLateTransmitted(hash, transmitted);
    }
    if (backend->radio.isBusy() || backend->radio.hasReceived() || backend->packets.getOutboundCount(static_cast<uint32_t>(getMillis())) > 0) {
        mesh_host_schedule_tick(backend->host, BUSY_TICK_MS);
    } else if (backend->packets.getFreeCount() < PACKET_POOL_SIZE) {
        mesh_host_schedule_tick(backend->host, WAITING_TICK_MS);
    }
}

/** @return false when it couldn't be sent */
bool sendAdvert(Backend* backend, bool flood = true) {
    const bool sent = backend->node->sendAdvert(flood);
    if (sent) {
        char name[MESH_NAME_MAX_LENGTH + 1];
        mesh_host_get_node_name(backend->host, name, sizeof(name));
        LOG_I(TAG, "Advert sent as \"%s\"", name);
    }
    if (flood) {
        if (!sent) {
            backend->nextFloodAdvertMs = getMillis() + ADVERT_RETRY_MS;
        } else {
            backend->lastAdvertMs = getMillis();
            if (isWallTimeValid()) {
                backend->lastFloodAdvertTime = static_cast<uint32_t>(time(nullptr));
                saveLastFloodAdvertTime(backend);
            }
        }
    }
    runNode(backend);
    return sent;
}

// region MeshBackendApi

void* create(MeshHost* host) {
    auto* backend = tt::newObject<Backend>(host);
    if (backend == nullptr) {
        return nullptr;
    }
    backend->node = tt::newObject<Node>(backend);
    if (backend->node == nullptr) {
        tt::deleteObject(backend);
        return nullptr;
    }
    if (!loadOrCreateIdentity(backend, backend->node->self_id) || !loadContacts(backend) || !loadManualPaths(backend) || !loadChannels(backend)) {
        tt::deleteObject(backend->node);
        tt::deleteObject(backend);
        return nullptr;
    }
    return backend;
}

void destroy(void* context) {
    auto* backend = static_cast<Backend*>(context);
    if (backend->contactsDirty) {
        saveContacts(backend);
    }
    tt::deleteObject(backend->node);
    tt::deleteObject(backend);
}

constexpr size_t PRESET_DEFAULT = 0;

/** The default preset follows the region of the radio */
struct DefaultProfile {
    RadioRegion region;
    int32_t frequency;
    int32_t bandwidth;
    int32_t spreadingFactor;
    int32_t codingRate;
};

constexpr std::array DEFAULT_PROFILES = {
    DefaultProfile { .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8 },
    DefaultProfile { .region = RADIO_REGION_US_915, .frequency = 910525000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5 },
    DefaultProfile { .region = RADIO_REGION_AU_915, .frequency = 915800000, .bandwidth = 250000, .spreadingFactor = 10, .codingRate = 5 },
};

/** The community suggested settings per country. Preset index 0 is the default, so these start at index 1. */
struct Profile {
    const char* name;
    /** The region that is selected for the preset when the current region doesn't allow its frequency */
    RadioRegion region;
    int32_t frequency;
    int32_t bandwidth;
    int32_t spreadingFactor;
    int32_t codingRate;
    /** Bytes per hop in the path */
    int32_t pathHashSize;
    /** Empty for no scope */
    const char* regionScope;
};

constexpr std::array PROFILES = {
    Profile { .name = "Australia", .region = RADIO_REGION_AU_915, .frequency = 915800000, .bandwidth = 250000, .spreadingFactor = 10, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Australia (Narrow)", .region = RADIO_REGION_AU_915, .frequency = 916575000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 7, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Australia (Mid)", .region = RADIO_REGION_AU_915, .frequency = 915075000, .bandwidth = 125000, .spreadingFactor = 9, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Australia: SA, WA", .region = RADIO_REGION_AU_915, .frequency = 923125000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Australia: QLD", .region = RADIO_REGION_AU_915, .frequency = 923125000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Brazil", .region = RADIO_REGION_AU_915, .frequency = 923125000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Canada", .region = RADIO_REGION_US_915, .frequency = 910525000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 3, .regionScope = "" },
    Profile { .name = "Costa Rica", .region = RADIO_REGION_US_915, .frequency = 910525000, .bandwidth = 125000, .spreadingFactor = 11, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "EU/UK (Narrow)", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "EU/UK (Deprecated)", .region = RADIO_REGION_EU_868, .frequency = 869525000, .bandwidth = 250000, .spreadingFactor = 11, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Czech Republic (Narrow)", .region = RADIO_REGION_EU_868, .frequency = 869432000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 2, .regionScope = "" },
    Profile { .name = "EU 433MHz (Long Range)", .region = RADIO_REGION_EU_433, .frequency = 433650000, .bandwidth = 250000, .spreadingFactor = 11, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "EU 433MHz (Narrow)", .region = RADIO_REGION_EU_433, .frequency = 433650000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Hungary", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 2, .regionScope = "" },
    Profile { .name = "Netherlands", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 2, .regionScope = "nl" },
    Profile { .name = "Netherlands (Limburg)", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 2, .regionScope = "nl" },
    Profile { .name = "New Zealand (Narrow)", .region = RADIO_REGION_AU_915, .frequency = 917375000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 2, .regionScope = "" },
    Profile { .name = "New Zealand (Gisborne)", .region = RADIO_REGION_AU_915, .frequency = 917375000, .bandwidth = 250000, .spreadingFactor = 11, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Portugal 433", .region = RADIO_REGION_EU_433, .frequency = 433375000, .bandwidth = 62500, .spreadingFactor = 9, .codingRate = 6, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Portugal 868", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 6, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Slovakia", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 2, .regionScope = "" },
    Profile { .name = "Switzerland", .region = RADIO_REGION_EU_868, .frequency = 869618000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 8, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "USA", .region = RADIO_REGION_US_915, .frequency = 910525000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "USA - Southern California", .region = RADIO_REGION_US_915, .frequency = 927875000, .bandwidth = 62500, .spreadingFactor = 7, .codingRate = 5, .pathHashSize = 3, .regionScope = "" },
    Profile { .name = "Vietnam (Narrow)", .region = RADIO_REGION_US_915, .frequency = 920250000, .bandwidth = 62500, .spreadingFactor = 8, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
    Profile { .name = "Vietnam (Deprecated)", .region = RADIO_REGION_US_915, .frequency = 920250000, .bandwidth = 250000, .spreadingFactor = 11, .codingRate = 5, .pathHashSize = 1, .regionScope = "" },
};

/** "Default", the names of PROFILES, and a terminating nullptr */
constexpr auto presets = [] {
    std::array<const char*, PROFILES.size() + 2> names {};
    names[0] = "Default";
    for (size_t i = 0; i < PROFILES.size(); i++) {
        names[i + 1] = PROFILES[i].name;
    }
    return names;
}();

/** Whether the whole channel of width @a bandwidth around @a frequency lies in one band of @a region */
bool fitsRegion(int32_t frequency, int32_t bandwidth, RadioRegion region) {
    const RadioRegionBand* bands = nullptr;
    const size_t count = radio_get_region_bands(region, &bands);
    const int64_t low = static_cast<int64_t>(frequency) - bandwidth / 2;
    const int64_t high = static_cast<int64_t>(frequency) + bandwidth / 2;
    return std::any_of(bands, bands + count, [=](const RadioRegionBand& band) {
        return low >= band.frequency_min && high <= band.frequency_max;
    });
}

void getPresetNetwork(size_t preset, MeshNetworkSettings* network) {
    *network = { .path_hash_size = 1, .region_scope = {} };
    if (preset != PRESET_DEFAULT && preset <= PROFILES.size()) {
        const Profile& profile = PROFILES[preset - 1];
        network->path_hash_size = profile.pathHashSize;
        strncpy(network->region_scope, profile.regionScope, MESH_NAME_MAX_LENGTH);
    }
}

error_t getPresetRegion(size_t preset, RadioRegion current, RadioRegion* region) {
    *region = current;
    if (preset == PRESET_DEFAULT || preset > PROFILES.size()) {
        return ERROR_NONE;
    }
    const Profile& profile = PROFILES[preset - 1];
    if (fitsRegion(profile.frequency, profile.bandwidth, current)) {
        return ERROR_NONE;
    }
    if (fitsRegion(profile.frequency, profile.bandwidth, profile.region)) {
        *region = profile.region;
        return ERROR_NONE;
    }
    return ERROR_NOT_SUPPORTED;
}

error_t getRadioProfile(void*, RadioRegion region, RadioModulation modulation, size_t preset, MeshRadioProfile* profile) {
    // MeshCore's ESP-NOW transport broadcasts unencrypted frames on the Wi-Fi channel that the radio is on, at 20 dBm.
    // The region doesn't matter, as the Wi-Fi stack limits the power for the country.
    if (modulation == RADIO_MODULATION_ESPNOW) {
        *profile = {
            .modulation = RADIO_MODULATION_ESPNOW,
            .frequency = 0,
            .bandwidth = 0,
            .spreading_factor = 0,
            .coding_rate = 0,
            .sync_word = 0,
            .preamble_length = 0,
            .power = 20,
            .channel = 1,
        };
        return ERROR_NONE;
    }

    if (modulation != RADIO_MODULATION_LORA) {
        return ERROR_NOT_SUPPORTED;
    }

    int32_t frequency = 0;
    int32_t bandwidth = 0;
    int32_t spreadingFactor = 0;
    int32_t codingRate = 0;
    if (preset == PRESET_DEFAULT) {
        const auto* match = std::find_if(DEFAULT_PROFILES.begin(), DEFAULT_PROFILES.end(), [region](const DefaultProfile& candidate) { return candidate.region == region; });
        if (match == DEFAULT_PROFILES.end()) {
            return ERROR_NOT_SUPPORTED;
        }
        frequency = match->frequency;
        bandwidth = match->bandwidth;
        spreadingFactor = match->spreadingFactor;
        codingRate = match->codingRate;
    } else if (preset <= PROFILES.size()) {
        const Profile& match = PROFILES[preset - 1];
        if (!fitsRegion(match.frequency, match.bandwidth, region)) {
            return ERROR_NOT_SUPPORTED;
        }
        frequency = match.frequency;
        bandwidth = match.bandwidth;
        spreadingFactor = match.spreadingFactor;
        codingRate = match.codingRate;
    } else {
        return ERROR_NOT_SUPPORTED;
    }
    // Sync word 0x12 is LoRa's private network sync word
    *profile = {
        .modulation = RADIO_MODULATION_LORA,
        .frequency = frequency,
        .bandwidth = bandwidth,
        .spreading_factor = spreadingFactor,
        .coding_rate = codingRate,
        .sync_word = 0x12,
        .preamble_length = 16,
        .power = 22,
        .channel = 0,
    };
    return ERROR_NONE;
}

/** A zero hop advert only reaches direct neighbours, which keeps frequent restarts from flooding the network */
void onStart(void* context) {
    auto* backend = static_cast<Backend*>(context);
    backend->node->begin();
    backend->started = true;
    loadLastFloodAdvertTime(backend);
    backend->floodAdvertPending = true;
    sendAdvert(backend, false);
}

error_t getContactUri(void* context, const MeshAddress* contact, const char* name, char* uri, size_t uriSize) {
    auto* backend = static_cast<Backend*>(context);
    if (contact != nullptr && contact->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    const uint8_t* publicKey = (contact != nullptr) ? contact->bytes : backend->node->self_id.pub_key;
    // Contacts are shown as companions, as the type of a contact isn't stored
    return meshcore_build_contact_uri(name, publicKey, ADV_TYPE_CHAT, uri, uriSize) ? ERROR_NONE : ERROR_BUFFER_OVERFLOW;
}

bool isValidContactAddress(void*, const MeshAddress* address) {
    return address->length == MESHCORE_PUBLIC_KEY_SIZE;
}

error_t sendAdvertOnRequest(void* context, MeshAdvertRoute route) {
    auto* backend = static_cast<Backend*>(context);
    if (!backend->started) {
        return ERROR_RESOURCE;
    }
    return sendAdvert(backend, route != MESH_ADVERT_ZERO_HOP) ? ERROR_NONE : ERROR_RESOURCE;
}

void onNodeNameChanged(void* context) {
    auto* backend = static_cast<Backend*>(context);
    if (backend->started) {
        sendAdvert(backend);
    }
}

/** The library reads the frame later, so only a frame that isn't a packet is reported as unreadable */
bool onReceive(void* context, const uint8_t* data, size_t length, float rssi, float snr) {
    auto* backend = static_cast<Backend*>(context);
    mesh::Packet packet;
    if (length > MAX_TRANS_UNIT || !backend->node->tryParsePacket(&packet, data, static_cast<int>(length))) {
        LOG_D(TAG, "Unreadable frame (%u bytes)", static_cast<unsigned>(length));
        return false;
    }
    if (!backend->radio.receive(data, length, rssi, snr)) {
        LOG_W(TAG, "Dropped a frame, as too many wait");
    }
    runNode(backend);
    return true;
}

/** Sends the message again as the next attempt */
bool retry(Backend* backend, PendingSend& send) {
    const uint8_t attempt = send.attempt + 1;
    if (!backend->node->sendAttempt(send, attempt)) {
        return false;
    }
    send.attempt = attempt;
    mesh_host_set_retry(backend->host, send.seq, attempt, MAX_RETRIES);
    send.deadlineMs = WAITING_FOR_TRANSMISSION;
    return true;
}

void onTick(void* context) {
    auto* backend = static_cast<Backend*>(context);
    runNode(backend);
    if (!backend->started) {
        return;
    }
    const uint64_t nowMs = getMillis();
    if (backend->contactsDirty) {
        saveContacts(backend);
    }
    if (backend->floodAdvertPending && nowMs >= backend->nextFloodAdvertMs && isWallTimeValid()) {
        const auto now = static_cast<uint32_t>(time(nullptr));
        // A saved time in the future was saved with a wrong clock
        const bool recent = backend->lastFloodAdvertTime != 0 && backend->lastFloodAdvertTime <= now &&
            now - backend->lastFloodAdvertTime < ADVERT_INTERVAL_MS / 1000;
        // A failed advert stays pending
        backend->floodAdvertPending = !recent && !sendAdvert(backend);
    }
    // Without a valid clock the advert would carry an uptime as its time, which other nodes ignore.
    // The pending advert above may have sent one just now, so the last advert can be later than nowMs.
    if (nowMs >= backend->nextFloodAdvertMs && nowMs >= backend->lastAdvertMs && nowMs - backend->lastAdvertMs >= ADVERT_INTERVAL_MS && isWallTimeValid()) {
        sendAdvert(backend);
    }
    for (auto iterator = backend->pendingSends.begin(); iterator != backend->pendingSends.end();) {
        if (nowMs < iterator->deadlineMs) {
            ++iterator;
            continue;
        }
        if (iterator->attempt < MAX_RETRIES && retry(backend, *iterator)) {
            ++iterator;
        } else {
            mesh_host_set_delivery(backend->host, iterator->seq, MESH_DELIVERY_FAILED);
            if (iterator->pathAttempts > 0) {
                forgetPath(backend, iterator->publicKey);
            }
            iterator = backend->pendingSends.erase(iterator);
        }
    }
    runNode(backend);
}

error_t sendText(void* context, uint32_t seq, const MeshAddress* to, uint8_t channelIndex, const char* text) {
    auto* backend = static_cast<Backend*>(context);
    if (!backend->started) {
        return ERROR_RESOURCE;
    }

    if (to == nullptr) {
        for (const auto& channel : backend->channels) {
            if (channel.index == channelIndex) {
                const error_t result = backend->node->sendChannelText(seq, channel, text);
                runNode(backend);
                return result;
            }
        }
        return ERROR_NOT_FOUND;
    }

    if (to->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (strlen(text) > Node::MAX_TEXT_LENGTH) {
        return ERROR_OUT_OF_RANGE;
    }
    PendingSend send {};
    send.seq = seq;
    memcpy(send.publicKey, to->bytes, MESHCORE_PUBLIC_KEY_SIZE);
    send.timestamp = getTimestamp();
    send.text = text;
    if (const KnownPath* path = findKnownPath(backend, to->bytes)) {
        send.path = *path;
        send.pathAttempts = PATH_ATTEMPTS;
        for (const auto& manual : backend->manualPaths) {
            send.manualPath |= &manual == path;
        }
    }
    if (!backend->node->sendAttempt(send, 0)) {
        return ERROR_RESOURCE;
    }
    send.deadlineMs = WAITING_FOR_TRANSMISSION;
    backend->pendingSends.push_back(send);
    runNode(backend);
    return ERROR_NONE;
}

error_t requestTelemetry(void* context, const MeshAddress* node) {
    auto* backend = static_cast<Backend*>(context);
    if (node->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (!backend->started) {
        return ERROR_RESOURCE;
    }
    PendingTelemetry pending {};
    memcpy(pending.publicKey, node->bytes, MESHCORE_PUBLIC_KEY_SIZE);
    mesh_random(&pending.tag, sizeof(pending.tag));
    const error_t result = backend->node->requestTelemetry(node->bytes, pending.tag);
    if (result != ERROR_NONE) {
        return result;
    }
    // Only the latest request to a node is answered
    std::erase_if(backend->pendingTelemetry, [node](const PendingTelemetry& existing) {
        return memcmp(existing.publicKey, node->bytes, MESHCORE_PUBLIC_KEY_SIZE) == 0;
    });
    if (backend->pendingTelemetry.size() >= PENDING_TELEMETRY_LIMIT) {
        backend->pendingTelemetry.pop_front();
    }
    backend->pendingTelemetry.push_back(pending);
    runNode(backend);
    return ERROR_NONE;
}

error_t setContactPath(void* context, const MeshAddress* contact, const uint8_t* hops, size_t hopCount, size_t hashSize) {
    auto* backend = static_cast<Backend*>(context);
    // The service checked that the contact is saved. Contacts that were added by key have no advert here yet.
    if (contact->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    // The path length is 6 bits in a packet
    if (hopCount > 63 || hopCount * hashSize > MESHCORE_MAX_PATH_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    KnownPath path {};
    memcpy(path.publicKey, contact->bytes, MESHCORE_PUBLIC_KEY_SIZE);
    path.length = static_cast<uint8_t>(hopCount);
    path.hashSize = static_cast<uint8_t>(hashSize);
    memcpy(path.hops, hops, hopCount * hashSize);

    tt::std::vector<KnownPath> proposed = backend->manualPaths;
    const size_t replaced = std::erase_if(proposed, [&path](const KnownPath& existing) {
        return memcmp(existing.publicKey, path.publicKey, MESHCORE_PUBLIC_KEY_SIZE) == 0;
    });
    // A path that the user set is never evicted for another contact. Replacing an existing one stays possible.
    if (replaced == 0 && proposed.size() >= MAX_CONTACTS) {
        return ERROR_OUT_OF_RANGE;
    }
    proposed.push_back(path);
    if (!saveManualPaths(backend, proposed)) {
        return ERROR_RESOURCE;
    }
    backend->manualPaths = std::move(proposed);
    forgetPath(backend, contact->bytes);
    return ERROR_NONE;
}

error_t getContactPath(void* context, const MeshAddress* contact, MeshContactPath* path) {
    auto* backend = static_cast<Backend*>(context);
    if (contact->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    const KnownPath* known = findKnownPath(backend, contact->bytes);
    if (known == nullptr) {
        return ERROR_NOT_FOUND;
    }
    *path = {};
    path->hop_count = known->length;
    path->hash_size = known->hashSize;
    memcpy(path->hops, known->hops, static_cast<size_t>(known->length) * known->hashSize);
    for (const auto& manual : backend->manualPaths) {
        path->manual |= &manual == known;
    }
    return ERROR_NONE;
}

error_t resetContactPath(void* context, const MeshAddress* contact) {
    auto* backend = static_cast<Backend*>(context);
    if (contact->length != MESHCORE_PUBLIC_KEY_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    tt::std::vector<KnownPath> proposed = backend->manualPaths;
    const size_t removed = std::erase_if(proposed, [contact](const KnownPath& existing) {
        return memcmp(existing.publicKey, contact->bytes, MESHCORE_PUBLIC_KEY_SIZE) == 0;
    });
    // The old path stays when the reset can't be stored, so it doesn't come back at the next start
    if (removed > 0) {
        if (!saveManualPaths(backend, proposed)) {
            return ERROR_RESOURCE;
        }
        backend->manualPaths = std::move(proposed);
    }
    forgetPath(backend, contact->bytes);
    return ERROR_NONE;
}

void cancelSend(void* context, uint32_t seq) {
    auto* backend = static_cast<Backend*>(context);
    for (const auto& send : backend->pendingSends) {
        if (send.seq == seq) {
            backend->node->cancel(send.packetHash);
        }
    }
    for (const auto& send : backend->channelSends) {
        if (send.seq == seq) {
            backend->node->cancel(send.packetHash);
        }
    }
    std::erase_if(backend->pendingSends, [seq](const PendingSend& send) { return send.seq == seq; });
    std::erase_if(backend->channelSends, [seq](const ChannelSend& send) { return send.seq == seq; });
}

void onTransmitDone(void* context, MeshTransmitResult result) {
    auto* backend = static_cast<Backend*>(context);
    backend->radio.transmitDone(result);
    runNode(backend);
}

error_t sendRaw(void* context, const uint8_t* data, size_t length) {
    auto* backend = static_cast<Backend*>(context);
    if (!backend->started) {
        return ERROR_RESOURCE;
    }
    const error_t result = backend->node->sendRaw(data, length);
    runNode(backend);
    return result;
}

void getTxQueueInfo(void* context, uint32_t* length, bool* dutyCycleBlocked) {
    auto* backend = static_cast<Backend*>(context);
    *length = static_cast<uint32_t>(backend->packets.getOutboundTotal());
    *dutyCycleBlocked = *length > 0 && backend->started && backend->node->isDutyCycleBlocked();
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
        memcpy(out.key, channel.key, 16);
        out.key_length = 16;
    }
    return ERROR_NONE;
}

error_t setChannel(void* context, const MeshChannel* channel) {
    auto* backend = static_cast<Backend*>(context);
    uint8_t key[16];
    if (channel->key_length == 16) {
        memcpy(key, channel->key, sizeof(key));
    } else if (channel->key_length == 0 && channel->name[0] == '#') {
        meshcore_hashtag_channel_key(channel->name, key);
    } else if (channel->key_length == 0 && strcmp(channel->name, PUBLIC_CHANNEL_NAME) == 0) {
        memcpy(key, MESHCORE_PUBLIC_CHANNEL_KEY, sizeof(key));
    } else {
        return ERROR_INVALID_ARGUMENT;
    }
    const bool exists = std::any_of(backend->channels.begin(), backend->channels.end(), [channel](const Channel& existing) {
        return existing.index == channel->index;
    });
    if (!exists && backend->channels.size() >= MAX_CHANNELS) {
        return ERROR_RESOURCE;
    }
    addChannel(backend, channel->index, channel->name, key);
    saveChannels(backend);
    return ERROR_NONE;
}

error_t removeChannel(void* context, uint8_t index) {
    auto* backend = static_cast<Backend*>(context);
    const size_t removed = std::erase_if(backend->channels, [index](const Channel& existing) { return existing.index == index; });
    if (removed == 0) {
        return ERROR_NOT_FOUND;
    }
    saveChannels(backend);
    return ERROR_NONE;
}

// endregion

} // namespace

const MeshBackendApi meshcore_backend_api = {
    .id = "meshcore",
    .create = create,
    .destroy = destroy,
    .presets = presets.data(),
    .get_radio_profile = getRadioProfile,
    .get_preset_region = getPresetRegion,
    .get_preset_network = getPresetNetwork,
    .on_start = onStart,
    .on_receive = onReceive,
    .on_tick = onTick,
    .send_text = sendText,
    .get_channels = getChannels,
    .set_channel = setChannel,
    .get_contact_uri = getContactUri,
    .is_valid_contact_address = isValidContactAddress,
    .on_node_name_changed = onNodeNameChanged,
    .remove_channel = removeChannel,
    .send_advert = sendAdvertOnRequest,
    .on_transmit_done = onTransmitDone,
    .cancel_send = cancelSend,
    .on_contact_removed = nullptr,
    .set_contact_path = setContactPath,
    .get_contact_path = getContactPath,
    .reset_contact_path = resetContactPath,
    .features = MESH_FEATURE_NAMED_CHANNELS | MESH_FEATURE_KEYED_CHANNELS | MESH_FEATURE_ADVERTS | MESH_FEATURE_CONTACT_PATHS | MESH_FEATURE_TELEMETRY,
    .request_telemetry = requestTelemetry,
    .send_raw = sendRaw,
    .get_tx_queue_info = getTxQueueInfo,
    .get_channel_uri = nullptr,
};
