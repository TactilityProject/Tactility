// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <mesh/mesh.h>

#include <tactility/error.h>

#include <cstddef>
#include <cstdint>

/**
 * Durable message log: records are appended to a RAM buffer and flushed to numbered segment files.
 * When the segment count exceeds its budget, the oldest segment is deleted. The index lives in RAM and
 * is rebuilt at open() by scanning the record headers. Not thread-safe.
 */
class MeshStore final {
public:
    struct Limits {
        size_t bufferSize;
        size_t segmentSize;
        size_t segmentCount;
    };

    /**
     * Identifies the conversation of a channel. A channel that was left frees its index for another channel, so the id decides.
     * Without an id (0) only the index does: the backend has no channels, or its channels aren't known yet.
     */
    struct ChannelKey {
        uint8_t index;
        uint32_t id;

        ChannelKey(uint8_t index = 0, uint32_t id = 0) : index(index), id(id) {}

        bool operator==(const ChannelKey& other) const { return id == other.id && (id != 0 || index == other.index); }
    };

    /** The id of messages without an id whose channel was left before they got one */
    static constexpr uint32_t LEFT_CHANNEL_ID = 1;

    static constexpr Limits DEFAULT_LIMITS = { .bufferSize = 8 * 1024, .segmentSize = 32 * 1024, .segmentCount = 16 };

private:
    struct IndexEntry {
        uint32_t seq;
        /** Segment number, or PENDING for records still in the buffer */
        uint32_t segment;
        uint32_t offset;
        enum MeshDeliveryState delivery;
        /** Index and id of the channel, meaningful for messages without a peer. The id is 0 when the message has none. */
        uint8_t channel;
        uint32_t channelId;
        /** Hash of the peer address, 0 for channel messages */
        uint64_t peerHash;
        /** Position of the backend id in backends, which the index can't tell otherwise without reading the message */
        uint8_t backend;
        bool outgoing;
    };

    static constexpr uint32_t PENDING = UINT32_MAX;
    /** An id that is in no entry: the backend is unknown, or the table is full */
    static constexpr uint8_t NO_BACKEND = UINT8_MAX;

    Limits limits;
    tt::std::string directory;
    uint8_t* buffer = nullptr;
    bool opened = false;
    bool flushWhenFull = true;
    size_t bufferCapacity = 0;
    size_t bufferUsed = 0;
    tt::std::vector<IndexEntry> index;
    /** The distinct backend ids in the index, so conversations are told apart exactly without reading messages */
    tt::std::vector<tt::std::string> backends;
    tt::std::vector<uint32_t> segments;
    uint32_t currentSegmentSize = 0;
    uint32_t nextSeq = 1;
    uint64_t firstPendingMs = 0;

    tt::std::string getSegmentPath(uint32_t segment) const;
    /** @return the end offset of the last valid record */
    uint32_t scanSegment(uint32_t segment);
    /** Same as scanSegment(), record by record, for when there is no memory to read the segment at once */
    uint32_t scanSegmentStreaming(uint32_t segment);
    uint8_t internBackend(const char* backend);
    uint8_t findBackend(const char* backend) const;
    IndexEntry makeIndexEntry(const MeshMessage& message, uint32_t channelId, uint32_t segment, uint32_t offset);
    void applyRecord(uint8_t type, const uint8_t* payload, size_t length, uint32_t segment, uint32_t offset);
    error_t appendRecord(uint8_t type, const uint8_t* payload, size_t length, uint32_t seq);
    IndexEntry* findEntry(uint32_t seq);
    const IndexEntry* findEntry(uint32_t seq) const;
    error_t readEntry(const IndexEntry& entry, MeshMessage* message) const;
    void enforceBudget();
    /** Removes the messages of the conversation from the index. The index decides, so no message is read. */
    void eraseConversation(const char* backend, const MeshAddress* peer, ChannelKey channel, uint32_t lastSeq);
    /** Gives the messages of a channel index that have no id the id */
    void setChannelId(const char* backend, ChannelKey channel, uint32_t lastSeq);

public:
    explicit MeshStore(const Limits& limits = DEFAULT_LIMITS);
    ~MeshStore();

    MeshStore(const MeshStore&) = delete;
    MeshStore& operator=(const MeshStore&) = delete;

    /** Open the store in @a directory (created when missing) and rebuild the index */
    error_t open(const char* directory);

    /** Flush and close */
    void close();

    /**
     * Without flushing when full, add() and setDelivery() never access files: the buffer grows instead, up to 4 times its size.
     * The owner then flushes from a task that can access files.
     */
    void setFlushWhenFull(bool enabled) { flushWhenFull = enabled; }

    /**
     * Store a new message. Its seq is assigned by the store.
     * @param[in] channelId the id of the channel of a channel message, see ChannelKey
     */
    error_t add(MeshMessage* message, uint32_t channelId = 0);

    /**
     * Gives the messages of @a backend that have no channel id the id of the channel with their index in @a channels,
     * or LEFT_CHANNEL_ID when there is none. This is recorded in the log.
     */
    error_t assignChannelIds(const char* backend, const tt::std::vector<ChannelKey>& channels);

    /** @return the id of the channel of a message, 0 when it has none. Never reads a file. */
    uint32_t getChannelId(uint32_t seq) const;

    error_t setDelivery(uint32_t seq, enum MeshDeliveryState delivery);

    error_t get(uint32_t seq, MeshMessage* message) const;

    /** Whether get() of @a seq reads a segment file, because the message isn't in the buffer anymore */
    bool needsRead(uint32_t seq) const;

    /** The delivery state of a message, from the index. Never reads a file. */
    error_t getDelivery(uint32_t seq, enum MeshDeliveryState* delivery) const;

    /** False while open() is still reading the segments, so other threads never see a half built index */
    bool isOpen() const { return opened; }

    /** Oldest first: the messages with a seq above @a afterSeq */
    size_t getAfter(uint32_t afterSeq, MeshMessage* messages, size_t maxCount) const;

    /** Newest first, see mesh_history_get() */
    size_t getHistory(uint32_t beforeSeq, MeshMessage* messages, size_t maxCount) const;

    /**
     * Newest first, like getHistory(), limited to the messages of one conversation of @a backend.
     * @param[in] peer the peer of a direct conversation, or nullptr for the conversation of @a channel
     */
    size_t getConversation(const char* backend, const MeshAddress* peer, ChannelKey channel, uint32_t beforeSeq, MeshMessage* messages, size_t maxCount) const;

    /**
     * Delete the messages of one conversation of @a backend, see getConversation(). The deletion is recorded in the log.
     * The text stays in the segment files until the oldest segments are deleted.
     */
    error_t removeConversation(const char* backend, const MeshAddress* peer, ChannelKey channel);

    /** Sequence numbers of outgoing messages of @a backend in the given delivery state, oldest first. Never reads a file. */
    tt::std::vector<uint32_t> findOutgoing(const char* backend, enum MeshDeliveryState delivery) const;

    /** Write the buffer to the current segment */
    error_t flush();

    /** Whether the buffer is mostly full or holds records older than @a maxAgeMs */
    bool shouldFlush(uint64_t nowMs, uint64_t maxAgeMs);

    /** Flush when shouldFlush() */
    void flushIfNeeded(uint64_t nowMs, uint64_t maxAgeMs);

    size_t getMessageCount() const { return index.size(); }

    /** The sequence number of the newest message, 0 when there is none. Sequence numbers are per store. */
    uint32_t getLastSeq() const { return nextSeq - 1; }

    /** Hash of a peer address, 0 for none, as the index keeps it */
    static uint64_t hashPeerAddress(const MeshAddress* peer);

    size_t countDelivery(enum MeshDeliveryState delivery) const {
        size_t count = 0;
        for (const auto& entry : index) {
            count += entry.delivery == delivery ? 1 : 0;
        }
        return count;
    }
};
