// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/drivers/radio.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Mesh networking service. One protocol backend (e.g. MeshCore or Meshtastic) is active at a time and owns
 * the radio. Messages are stored durably, independent of the backend that produced them.
 *
 * Received raw frames are available to anyone through radio_rx_event_channel() with the radio device as source.
 */

/** Incremented when the API changes in a way that matters to apps */
#define MESH_API_VERSION 2

#define MESH_BACKEND_ID_MAX_LENGTH 15
#define MESH_ADDRESS_MAX_LENGTH 32
#define MESH_NAME_MAX_LENGTH 31
#define MESH_TEXT_MAX_LENGTH 200
#define MESH_CHANNEL_KEY_MAX_LENGTH 32
/** The channel of a stored message whose channel was left */
#define MESH_CHANNEL_NONE UINT8_MAX

enum MeshState {
    /** The service is not running */
    MESH_STATE_OFF,
    /** Running and connected to the mesh */
    MESH_STATE_ON,
    /** There is no radio device */
    MESH_STATE_NO_RADIO,
    /** The radio is owned by someone else */
    MESH_STATE_RADIO_BUSY,
    /** No regulatory region is set on the radio (see radio_set_region()), so it stays off */
    MESH_STATE_NO_REGION,
    /** No backend is registered or the selected backend doesn't exist */
    MESH_STATE_NO_BACKEND,
    /** The radio or backend failed to start */
    MESH_STATE_ERROR,
};

enum MeshTimeSource {
    /** Wall time unknown */
    MESH_TIME_SOURCE_NONE,
    /** System clock (set by RTC, NTP or GPS) */
    MESH_TIME_SOURCE_SYSTEM,
    /** Time reported by the sender over the mesh */
    MESH_TIME_SOURCE_MESH,
};

enum MeshDeliveryState {
    /** Incoming message */
    MESH_DELIVERY_RECEIVED,
    /** Outgoing message waiting for the radio */
    MESH_DELIVERY_QUEUED,
    /** Outgoing message of a backend that is not active. It resumes when that backend becomes active again. */
    MESH_DELIVERY_BLOCKED,
    /** Transmitted */
    MESH_DELIVERY_SENT,
    /** Acknowledged by the recipient */
    MESH_DELIVERY_DELIVERED,
    MESH_DELIVERY_FAILED,
    MESH_DELIVERY_CANCELLED,
    /** Sent again, as the event's retry_attempt of retry_max */
    MESH_DELIVERY_RETRYING,
    /** A channel message that was heard being repeated, as the event's repeat_count */
    MESH_DELIVERY_REPEATED,
};

/** Backend-specific node address, e.g. a public key or a node number */
struct MeshAddress {
    uint8_t length;
    uint8_t bytes[MESH_ADDRESS_MAX_LENGTH];
};

struct MeshMessage {
    /** Unique, increasing sequence number */
    uint32_t seq;
    char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
    bool outgoing;
    enum MeshDeliveryState delivery;
    /** Sender of an incoming message, recipient of an outgoing one. Empty for channel messages. */
    struct MeshAddress peer;
    /** The index that the channel has now, or MESH_CHANNEL_NONE when it was left */
    uint8_t channel;
    char sender_name[MESH_NAME_MAX_LENGTH + 1];
    /** Seconds since the Unix epoch, see time_source */
    int64_t wall_time;
    enum MeshTimeSource time_source;
    /** Milliseconds since boot when the message was stored */
    uint64_t uptime_ms;
    /** Signal strength of an incoming message in dBm */
    float rssi;
    /** Signal-to-noise ratio of an incoming message in dB, NAN when unknown */
    float snr;
    char text[MESH_TEXT_MAX_LENGTH + 1];
};

struct MeshNode {
    char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
    struct MeshAddress address;
    char name[MESH_NAME_MAX_LENGTH + 1];
    /** Milliseconds since boot, of any frame from the node */
    uint64_t last_heard_ms;
    float rssi;
    float snr;
    /** Milliseconds since boot, of the last advert from the node. 0 when none was heard. */
    uint64_t last_advert_ms;
};

/** A node that the user saved for direct messages */
struct MeshContact {
    char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
    struct MeshAddress address;
    char name[MESH_NAME_MAX_LENGTH + 1];
};

/** Which values of a MeshTelemetry the node reported */
enum MeshTelemetryField {
    MESH_TELEMETRY_LOCATION = 1 << 0,
    MESH_TELEMETRY_ALTITUDE = 1 << 1,
    MESH_TELEMETRY_BATTERY_VOLTAGE = 1 << 2,
    MESH_TELEMETRY_BATTERY_LEVEL = 1 << 3,
    MESH_TELEMETRY_TEMPERATURE = 1 << 4,
    MESH_TELEMETRY_HUMIDITY = 1 << 5,
    MESH_TELEMETRY_PRESSURE = 1 << 6,
};

/** Telemetry that a node reported, see mesh_request_telemetry(). Only the values in `fields` are valid. */
struct MeshTelemetry {
    /** MeshTelemetryField values, combined */
    uint32_t fields;
    /** Seconds since the Unix epoch when it was received, 0 when the time wasn't known */
    int64_t received_time;
    /** Degrees in WGS84 times 10^7, positive is north */
    int32_t latitude;
    /** Degrees in WGS84 times 10^7, positive is east */
    int32_t longitude;
    /** Meters above mean sea level */
    int32_t altitude;
    uint32_t battery_millivolts;
    /** Percent, 0 to 100 */
    uint8_t battery_level;
    /** Degrees Celsius times 10 */
    int32_t temperature;
    /** Relative humidity in percent times 10 */
    uint32_t humidity;
    /** Pascal */
    uint32_t pressure;
};

/** What this node shares with a contact that requests its telemetry, see mesh_set_contact_telemetry_sharing() */
enum MeshTelemetryPermission {
    /** Battery and sensors */
    MESH_TELEMETRY_PERMISSION_BASE = 1 << 0,
    /** The location, when location services are enabled */
    MESH_TELEMETRY_PERMISSION_LOCATION = 1 << 1,
};

/**
 * A channel of the active backend. How the name and key combine is backend-specific: Meshtastic derives
 * the channel identity from both, while for MeshCore the name is only a local label.
 */
struct MeshChannel {
    uint8_t index;
    char name[MESH_NAME_MAX_LENGTH + 1];
    uint8_t key[MESH_CHANNEL_KEY_MAX_LENGTH];
    uint8_t key_length;
};

// region Service control

/** Turn the service on or off. The choice is persisted. */
error_t mesh_set_enabled(bool enabled);

bool mesh_is_enabled(void);

enum MeshState mesh_get_state(void);

const char* mesh_state_to_string(enum MeshState state);

/** Set the name this node announces. The choice is persisted. */
error_t mesh_set_node_name(const char* name);

error_t mesh_get_node_name(char* name, size_t name_size);

/** Set boosted RX gain for radios that support it. It is on by default. The choice is persisted. */
error_t mesh_set_rx_boosted_gain(bool enabled);

/**
 * Get whether boosted RX gain is on.
 * @retval ERROR_NOT_FOUND when there is no radio
 * @retval ERROR_NOT_SUPPORTED when the radio has no boosted RX gain
 */
error_t mesh_get_rx_boosted_gain(bool* enabled);

/** @return true when a started radio can be used for mesh networking */
bool mesh_is_available(void);

/** @return the number of started radios that can be used for mesh networking: LoRa radios, and ESP-NOW radios */
size_t mesh_get_radio_count(void);

/**
 * @param[in] index the radio index, below mesh_get_radio_count()
 * @param[out] name the name of the radio device
 * @retval ERROR_NOT_FOUND for an invalid index
 */
error_t mesh_get_radio_name(size_t index, char* name, size_t name_size);

enum MeshRadioKind {
    MESH_RADIO_LORA,
    MESH_RADIO_ESPNOW
};

/**
 * @param[in] index the radio index, below mesh_get_radio_count()
 * @param[out] kind what the radio does
 * @retval ERROR_NOT_FOUND for an invalid index
 */
error_t mesh_get_radio_kind(size_t index, enum MeshRadioKind* kind);

/**
 * Select the radio to use. The choice is persisted by name.
 * @param[in] name the name of a radio, or NULL or empty for the default radio: the first radio that isn't ESP-NOW,
 * or the first ESP-NOW radio when there is no other
 * @retval ERROR_NOT_FOUND when there is no such radio
 */
error_t mesh_set_radio(const char* name);

/**
 * Get the name of the radio that is used: the selected radio, or the default radio
 * @retval ERROR_NOT_FOUND when there is no radio
 */
error_t mesh_get_radio(char* name, size_t name_size);

// endregion

// region Backends

size_t mesh_get_backend_count(void);

/**
 * @param[in] index the backend index, below mesh_get_backend_count()
 * @param[out] id the backend id
 * @param[in] id_size size of @a id
 * @retval ERROR_NOT_FOUND for an invalid index
 */
error_t mesh_get_backend_id(size_t index, char* id, size_t id_size);

/**
 * Select the active backend. Outgoing messages of the previous backend that weren't sent yet become
 * MESH_DELIVERY_BLOCKED. The choice is persisted.
 * @retval ERROR_NOT_FOUND when no such backend is registered
 */
error_t mesh_set_backend(const char* id);

/** @retval ERROR_NOT_FOUND when no backend is selected */
error_t mesh_get_backend(char* id, size_t id_size);

/*
 * Presets and radio settings are kept per backend, so a backend can be configured before it is selected.
 * @a backend is the id of a backend, or NULL for the selected backend.
 */

/** @return the number of radio presets of the backend, 0 when it has none or the radio doesn't use LoRa */
size_t mesh_get_preset_count(const char* backend);

/**
 * @param[in] index the preset index, below mesh_get_preset_count()
 * @retval ERROR_NOT_FOUND for an invalid index
 */
error_t mesh_get_preset_name(const char* backend, size_t index, char* name, size_t name_size);

/**
 * Select the radio preset of a backend. The choice is persisted. The radio settings of the backend are cleared.
 * @retval ERROR_NOT_FOUND when the backend has no such preset
 * @retval ERROR_NOT_SUPPORTED when the region of the radio doesn't allow the preset, e.g. a bandwidth wider than its band
 */
error_t mesh_set_preset(const char* backend, const char* name);

/**
 * Get the region that a preset needs, because some presets set their own frequency.
 * The region of the radio when the preset fits it or doesn't depend on the region.
 * @retval ERROR_NOT_FOUND when the backend has no such preset
 * @retval ERROR_NOT_SUPPORTED when no region allows the preset
 */
error_t mesh_get_preset_region(const char* backend, const char* name, enum RadioRegion* region);

/** Get the selected preset name, which is the backend's default preset when none was selected */
error_t mesh_get_preset(const char* backend, char* name, size_t name_size);

/** LoRa parameters of a backend. A value of 0 uses the value of the preset. */
struct MeshRadioSettings {
    /** In Hz */
    int32_t frequency;
    /** In Hz */
    int32_t bandwidth;
    int32_t spreading_factor;
    /** The denominator of the coding rate: 5 for 4/5 up to 8 for 4/8 */
    int32_t coding_rate;
    /** In dBm */
    int32_t power;
};

/**
 * Set LoRa parameters of a backend. The choice is persisted and resets when the preset changes.
 * The radio is reconfigured when the backend is selected and the service is running.
 * @retval ERROR_NOT_FOUND when there is no such backend
 */
error_t mesh_set_radio_settings(const char* backend, const struct MeshRadioSettings* settings);

error_t mesh_get_radio_settings(const char* backend, struct MeshRadioSettings* settings);

/**
 * Get the LoRa parameters that a backend would run with: the preset's values with the settings applied.
 * The values of the radio when the backend is running. Otherwise the backend's defaults, which can differ from
 * what it runs with when its state selects the frequency, like the primary channel of Meshtastic.
 * @retval ERROR_INVALID_STATE when the radio doesn't use LoRa or has no region
 */
error_t mesh_get_radio_parameters(const char* backend, struct MeshRadioSettings* parameters);

/** Region scope that turns the scope off, for a preset that has one */
#define MESH_REGION_SCOPE_NONE "*"

/** The largest number of bytes per hop in the path of a packet */
#define MESH_PATH_HASH_SIZE_MAX 3

/** Network parameters of a backend that don't concern the radio. A backend ignores the ones it doesn't have. */
struct MeshNetworkSettings {
    /** Bytes per hop in the path of a packet, 0 uses the value of the preset */
    int32_t path_hash_size;
    /** Name of the region that flooded packets are limited to, empty uses the value of the preset, MESH_REGION_SCOPE_NONE for no scope */
    char region_scope[MESH_NAME_MAX_LENGTH + 1];
};

/**
 * Set network parameters of a backend. The choice is persisted and resets when the preset changes.
 * The radio is reconfigured when the backend is selected and the service is running.
 * @retval ERROR_INVALID_ARGUMENT when the path hash size is negative or above MESH_PATH_HASH_SIZE_MAX
 * @retval ERROR_NOT_FOUND when there is no such backend
 */
error_t mesh_set_network_settings(const char* backend, const struct MeshNetworkSettings* settings);

error_t mesh_get_network_settings(const char* backend, struct MeshNetworkSettings* settings);

/**
 * Get the network parameters that a backend would run with: the preset's values with the settings applied.
 * The scope is empty for none.
 * @retval ERROR_NOT_FOUND when there is no such backend
 */
error_t mesh_get_network_parameters(const char* backend, struct MeshNetworkSettings* parameters);

// endregion

/** Technical status of the mesh service and its radio */
struct MeshInfo {
    enum MeshState state;
    char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
    enum RadioRegion region;
    /** The radio parameters that the backend runs with. 0 for the ones that don't apply, e.g. for ESP-NOW. */
    struct MeshRadioSettings radio;
    /** Allowed share of the airtime in percent, 100 when the region has no limit */
    uint32_t duty_cycle_percent;
    /** Length of the period that the airtime is counted over */
    uint32_t duty_cycle_window_ms;
    /** Airtime used in the last period */
    uint32_t airtime_used_ms;
    /** Airtime that may be used per period, 0 when there is no limit */
    uint32_t airtime_budget_ms;
    /** Whether frames are held back because the budget is used up */
    bool duty_cycle_blocked;
    /** Frames that wait for the radio */
    uint32_t tx_queue_length;
    /** Frames since the service started */
    uint32_t frames_sent;
    uint32_t frames_failed;
    uint32_t frames_received;
    /** Received frames that the backend couldn't read, e.g. from another network */
    uint32_t frames_unreadable;
    /** Stored messages */
    uint32_t messages_total;
    uint32_t messages_received;
    /** Outgoing messages that were transmitted or acknowledged */
    uint32_t messages_sent;
    uint32_t messages_failed;
    uint32_t nodes_heard;
    uint32_t contacts;
};

/**
 * Get the technical status of the service.
 * @retval ERROR_INVALID_STATE when the service is not running
 */
error_t mesh_get_info(struct MeshInfo* info);

// region Messaging

/**
 * Queue a text message on the active backend.
 * @param[in] to the recipient, or NULL to send to @a channel
 * @param[in] channel the channel index, ignored when @a to is set
 * @param[in] text the text, at most MESH_TEXT_MAX_LENGTH bytes
 * @param[out] seq the sequence number of the stored message (optional)
 * @retval ERROR_INVALID_STATE when the service is not on
 * @retval ERROR_NOT_FOUND when there is no such channel
 * @retval ERROR_OUT_OF_RANGE when the text is too long
 */
error_t mesh_send_text(const struct MeshAddress* to, uint8_t channel, const char* text, uint32_t* seq);

/**
 * Cancel an outgoing message that is queued or blocked.
 * @retval ERROR_NOT_FOUND when there is no such message
 * @retval ERROR_INVALID_STATE when the message can't be cancelled anymore
 */
error_t mesh_cancel(uint32_t seq);

/**
 * Send a backend-specific frame as-is.
 * @param[in] backend the backend that must be active
 * @retval ERROR_INVALID_STATE when @a backend is not the active backend
 */
error_t mesh_raw_send(const char* backend, const uint8_t* data, size_t length);

/** @retval ERROR_NOT_FOUND when there is no such message */
error_t mesh_message_get(uint32_t seq, struct MeshMessage* message);

/**
 * Read the messages of one conversation of the active backend, newest first.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 * @param[in] channel the channel index, ignored when @a peer is set
 * @param[in] before_seq only return messages older than this, or 0 for the newest
 * @param[out] messages buffer for the messages
 * @param[in] max_count capacity of @a messages
 * @param[out] count the number of messages returned
 * @retval ERROR_INVALID_STATE when the service is not running, or the store of the selected backend failed to open
 */
error_t mesh_conversation_get(const struct MeshAddress* peer, uint8_t channel, uint32_t before_seq, struct MeshMessage* messages, size_t max_count, size_t* count);

/** Unread counts stop here, so that a UI shows "99+" for it and counting a long backlog stays cheap */
#define MESH_UNREAD_COUNT_LIMIT 100

/**
 * Get the number of messages of a conversation that arrived since it was last marked as read, for the active backend,
 * at most MESH_UNREAD_COUNT_LIMIT.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 */
uint32_t mesh_get_unread(const struct MeshAddress* peer, uint8_t channel);

/**
 * Mark the messages of a conversation as read. Emits MESH_EVENT_UNREAD when there were unread messages.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 */
void mesh_mark_read(const struct MeshAddress* peer, uint8_t channel);

/**
 * Mark the messages of all conversations of the active backend as read, contacts and channels.
 * Emits MESH_EVENT_UNREAD once when there were unread messages.
 */
void mesh_mark_all_read(void);

/**
 * Whether new messages of a conversation raise a notification, for the selected backend. It is on by default.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 */
bool mesh_get_conversation_notifications(const struct MeshAddress* peer, uint8_t channel);

/**
 * Turn the notifications of a conversation on or off. Unread counts are kept either way. The choice is persisted.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 * @retval ERROR_INVALID_STATE when no backend is selected, or for a channel when the backend hasn't run yet
 * @retval ERROR_NOT_FOUND when there is no such channel
 * @retval ERROR_RESOURCE when the choice couldn't be stored
 */
error_t mesh_set_conversation_notifications(const struct MeshAddress* peer, uint8_t channel, bool enabled);

/**
 * Delete the stored messages of one conversation, which is a direct conversation with @a peer or a channel of the active backend.
 * The deletion is persisted. Messages that are still being sent are deleted too.
 * @param[in] peer the peer of a direct conversation, or NULL for the conversation of @a channel
 * @retval ERROR_INVALID_STATE when the service is not running, or the store of the selected backend failed to open
 */
error_t mesh_delete_conversation(const struct MeshAddress* peer, uint8_t channel);

/**
 * Read stored messages, newest first.
 * @param[in] before_seq only return messages older than this, or 0 for the newest
 * @param[out] messages buffer for the messages
 * @param[in] max_count capacity of @a messages
 * @param[out] count the number of messages returned
 * @retval ERROR_INVALID_STATE when the service is not running, or the store of the selected backend failed to open
 */
error_t mesh_history_get(uint32_t before_seq, struct MeshMessage* messages, size_t max_count, size_t* count);

// endregion

// region Contacts

/**
 * Get the saved contacts of the active backend. A node that sends a direct message is saved automatically.
 * @retval ERROR_INVALID_STATE when the service is not running, or the store of the selected backend failed to open
 */
error_t mesh_get_contacts(struct MeshContact* contacts, size_t max_count, size_t* count);

/**
 * Save a contact for the active backend, or rename it when the address is saved already. The choice is persisted.
 * @param[in] name the name to show, or NULL to take it from the nodes that were heard
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_INVALID_ARGUMENT when the active backend doesn't accept the address, e.g. a public key of the wrong length
 */
error_t mesh_add_contact(const struct MeshAddress* address, const char* name);

/**
 * Remove a contact of the active backend. The stored messages remain.
 * @retval ERROR_NOT_FOUND when there is no such contact
 */
error_t mesh_remove_contact(const struct MeshAddress* address);

/**
 * Make messages to a contact go over the given repeaters, instead of being flooded. The path is kept until it is reset.
 * @param[in] hops the hashes of the repeaters in the order of sending to the contact, @a hash_size bytes each
 * @param[in] hop_count at least 1
 * @param[in] hash_size bytes of a repeater's hash, 1 to 4
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_NOT_SUPPORTED when the active backend has no paths, see MESH_FEATURE_CONTACT_PATHS
 * @retval ERROR_NOT_FOUND when there is no such contact
 * @retval ERROR_INVALID_ARGUMENT when the path is empty or too long
 * @retval ERROR_RESOURCE when the path couldn't be stored, in which case the previous path stays
 * @retval ERROR_OUT_OF_RANGE when there is no room for the path of another contact
 */
error_t mesh_set_contact_path(const struct MeshAddress* contact, const uint8_t* hops, size_t hop_count, size_t hash_size);

/**
 * Forget the path of a contact, including the ones that were learned. Messages to it are flooded again.
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_NOT_SUPPORTED when the active backend has no paths
 * @retval ERROR_NOT_FOUND when there is no such contact
 * @retval ERROR_RESOURCE when the reset couldn't be stored, in which case the path stays
 */
error_t mesh_reset_contact_path(const struct MeshAddress* contact);

/** The repeaters that messages to a contact go over */
struct MeshContactPath {
    /** The hashes in the order of sending to the contact, @a hash_size bytes each */
    uint8_t hops[64];
    uint8_t hop_count;
    uint8_t hash_size;
    /** Set by the user with mesh_set_contact_path(), instead of learned from an acknowledgement */
    bool manual;
};

/**
 * Get the path of a contact.
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_NOT_SUPPORTED when the active backend has no paths
 * @retval ERROR_NOT_FOUND when there is no such contact, or messages to it are flooded because it has no path
 */
error_t mesh_get_contact_path(const struct MeshAddress* contact, struct MeshContactPath* path);

/**
 * Get a URI of a contact of the active backend that other mesh apps can scan as a QR code to add it.
 * @param[in] contact the contact's address, or NULL for this node
 * @param[out] uri the URI
 * @retval ERROR_NOT_SUPPORTED when the backend has no such URI
 * @retval ERROR_NOT_FOUND when @a contact isn't a saved contact
 * @retval ERROR_BUFFER_OVERFLOW when the URI doesn't fit
 */
error_t mesh_get_contact_uri(const struct MeshAddress* contact, char* uri, size_t uri_size);

// endregion

// region Telemetry

/**
 * Ask a node for its telemetry, e.g. its location and battery. The answer is reported with MESH_EVENT_TELEMETRY and kept for
 * mesh_get_telemetry(). The node only answers when it shares its telemetry with this node.
 * @retval ERROR_INVALID_STATE when the service is not on
 * @retval ERROR_NOT_SUPPORTED when the active backend doesn't support telemetry, see MESH_FEATURE_TELEMETRY
 * @retval ERROR_NOT_FOUND when the backend doesn't know the node's key
 */
error_t mesh_request_telemetry(const struct MeshAddress* node);

/**
 * Get the telemetry that a node reported since the service started.
 * @retval ERROR_NOT_FOUND when the node reported none
 */
error_t mesh_get_telemetry(const struct MeshAddress* node, struct MeshTelemetry* telemetry);

/**
 * Set what this node shares with a contact of the selected backend when the contact requests its telemetry. Nothing is
 * shared by default, and nothing at all while sharing is disabled, see mesh_set_telemetry_sharing_enabled(). The choice is persisted.
 * @param[in] permissions MeshTelemetryPermission values, combined
 * @retval ERROR_INVALID_STATE when no backend is selected
 * @retval ERROR_RESOURCE when the choice couldn't be stored
 */
error_t mesh_set_contact_telemetry_sharing(const struct MeshAddress* contact, uint32_t permissions);

/** @return the MeshTelemetryPermission values that this node shares with a contact of the selected backend, combined */
uint32_t mesh_get_contact_telemetry_sharing(const struct MeshAddress* contact);

/** Allow or disallow sharing telemetry with any contact. Disallowed by default. The choice is persisted. */
error_t mesh_set_telemetry_sharing_enabled(bool enabled);

bool mesh_is_telemetry_sharing_enabled(void);

// endregion

// region Nodes and channels

/** Optional things a backend can do, that a mesh network can support. Combine them in MeshBackendApi::features and mesh_supports(). */
enum MeshFeature {
    /** Join a channel by its name, as the key is derived from the name (e.g. a "#test" channel) */
    MESH_FEATURE_NAMED_CHANNELS = 1 << 0,
    /** Join or create a channel with a key */
    MESH_FEATURE_KEYED_CHANNELS = 1 << 1,
    /** Announce this node on request, see mesh_send_advert() */
    MESH_FEATURE_ADVERTS = 1 << 2,
    /** Choose the repeaters that messages to a contact go over, see mesh_set_contact_path() */
    MESH_FEATURE_CONTACT_PATHS = 1 << 3,
    /** Request and share telemetry, see mesh_request_telemetry() */
    MESH_FEATURE_TELEMETRY = 1 << 4,
    /** The channel with index 0 can't be left or moved, so it stays the same channel when its name changes */
    MESH_FEATURE_FIXED_PRIMARY_CHANNEL = 1 << 5,
};

enum MeshAdvertRoute {
    /** Only reaches the nodes that hear this node directly */
    MESH_ADVERT_ZERO_HOP,
    /** Repeaters send it on, so it reaches the whole network */
    MESH_ADVERT_FLOOD,
};

/**
 * Whether the selected backend supports features, also when it isn't running.
 * @param[in] features MeshFeature values, combined
 * @return true when the backend supports all of them
 */
bool mesh_supports(uint32_t features);

/** Get the nodes heard by the active backend since it started */
error_t mesh_get_nodes(struct MeshNode* nodes, size_t max_count, size_t* count);

/** @retval ERROR_NOT_SUPPORTED when the backend has no channels */
error_t mesh_get_channels(struct MeshChannel* channels, size_t max_count, size_t* count);

/**
 * Add or replace the channel with the same index.
 * A channel without a key (key_length 0) is only accepted when the backend derives the key from the name,
 * like MeshCore does for hashtag channels such as "#test".
 */
error_t mesh_set_channel(const struct MeshChannel* channel);

/**
 * Get a URI of a channel that other mesh apps open, or scan as a QR code, to add the channel.
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_NOT_SUPPORTED when the backend can't share channels
 * @retval ERROR_NOT_FOUND when there is no such channel
 * @retval ERROR_OUT_OF_RANGE when the channel can't be shared, e.g. because its name is too long for other apps
 * @retval ERROR_BUFFER_OVERFLOW when the URI doesn't fit
 */
error_t mesh_get_channel_uri(uint8_t index, char* uri, size_t uri_size);

/**
 * Leave a channel. The stored messages remain, and show up again when a channel with the same name is joined.
 * @retval ERROR_NOT_FOUND when there is no such channel
 * @retval ERROR_INVALID_ARGUMENT when the backend can't do without the channel, e.g. the primary channel of Meshtastic
 * @retval ERROR_NOT_SUPPORTED when the backend has no channels
 */
error_t mesh_remove_channel(uint8_t index);

/**
 * Announce this node now.
 * @retval ERROR_INVALID_STATE when the service is not running
 * @retval ERROR_NOT_SUPPORTED when the backend has no adverts
 * @retval ERROR_RESOURCE when the advert couldn't be sent
 */
error_t mesh_send_advert(enum MeshAdvertRoute route);

// endregion

// region Events

enum MeshEventType {
    /** The service state changed, see MeshEvent.state */
    MESH_EVENT_STATE,
    /** A message was stored, see MeshEvent.seq */
    MESH_EVENT_MESSAGE,
    /** The delivery state of a message changed, see MeshEvent.seq and MeshEvent.delivery */
    MESH_EVENT_DELIVERY,
    /** The node list changed */
    MESH_EVENT_NODE,
    /** The active backend received a frame that isn't a message, see MeshEvent.frame. It isn't stored. */
    MESH_EVENT_FRAME,
    /** A contact was added or removed */
    MESH_EVENT_CONTACT,
    /** A channel was added, replaced or removed */
    MESH_EVENT_CHANNEL,
    /** The number of unread messages of a conversation was reset, see mesh_mark_read() */
    MESH_EVENT_UNREAD,
    /** A node reported its telemetry, see MeshEvent.frame.from and mesh_get_telemetry() */
    MESH_EVENT_TELEMETRY,
};

enum MeshFrameKind {
    /** A frame the backend couldn't read, e.g. a malformed frame or a channel without a known key */
    MESH_FRAME_UNREADABLE,
    /** A node announced itself, see MeshEvent.frame.from and MeshEvent.frame.name */
    MESH_FRAME_ADVERT,
};

struct MeshEvent {
    uint64_t timestamp;
    enum MeshEventType type;
    enum MeshState state;
    uint32_t seq;
    enum MeshDeliveryState delivery;
    /** For MESH_DELIVERY_RETRYING: which retry this is and how many there are at most */
    uint8_t retry_attempt;
    uint8_t retry_max;
    /** For MESH_DELIVERY_REPEATED: how many repeats were heard */
    uint8_t repeat_count;
    struct {
        enum MeshFrameKind kind;
        /** Frame length in bytes, 0 when unknown */
        uint16_t length;
        float rssi;
        float snr;
        struct MeshAddress from;
        char name[MESH_NAME_MAX_LENGTH + 1];
    } frame;
};

#define MESH_EVENT_QUEUE_CAPACITY 8

/**
 * Caller-owned subscription, used like the radio event subscriptions: wait on the event group, then drain
 * with mesh_event_poll().
 * @warning Fields other than `bit` are for internal use only.
 */
struct MeshEventSubscription {
    uint32_t bit;

    struct {
        struct TaskEventGroup* event_group;
        struct MeshEvent queue[MESH_EVENT_QUEUE_CAPACITY];
        uint8_t head;
        uint8_t count;
        struct MeshEventSubscription* next;
    } internal;
};

/**
 * @param[in,out] sub subscription to register, must stay alive until unsubscribed
 * @param[in] event_group caller-owned group to wait on, must outlive @a sub
 * @retval ERROR_RESOURCE @a event_group has no free bits left
 * @retval ERROR_INVALID_STATE @a sub is already registered
 */
error_t mesh_event_subscribe(struct MeshEventSubscription* sub, struct TaskEventGroup* event_group);

error_t mesh_event_unsubscribe(struct MeshEventSubscription* sub);

/**
 * Non-blocking: pop the next event.
 * @retval ERROR_TIMEOUT nothing queued
 */
error_t mesh_event_poll(struct MeshEventSubscription* sub, struct MeshEvent* event);

// endregion

#ifdef __cplusplus
}
#endif
