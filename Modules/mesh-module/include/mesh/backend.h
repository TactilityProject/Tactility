// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mesh/mesh.h>

#include <tactility/drivers/radio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Interface between the mesh service and a protocol backend. Not part of the app SDK.
 *
 * The service calls every backend function on its own thread, and backends call the mesh_host_*() functions
 * only from those calls, so backends need no locking.
 *
 * The service thread can't access files, as its stack is in external RAM. create() and destroy() run on the file operations
 * task while the service thread waits, so they can. Other functions access files with mesh_host_run_file_work().
 */

/** The service, as seen by a backend */
struct MeshHost;

/** How a transmission that was started with mesh_host_transmit_now() ended */
enum MeshTransmitResult {
    MESH_TRANSMIT_DONE,
    /** The channel was busy or the radio was receiving, so nothing was sent */
    MESH_TRANSMIT_CHANNEL_BUSY,
    MESH_TRANSMIT_FAILED,
};

/** Radio configuration a backend needs for a region */
struct MeshRadioProfile {
    enum RadioModulation modulation;
    int32_t frequency;
    int32_t bandwidth;
    int32_t spreading_factor;
    int32_t coding_rate;
    int32_t sync_word;
    int32_t preamble_length;
    int32_t power;
    /** Radio channel for radios that are tuned by channel, e.g. a Wi-Fi channel for ESP-NOW. 0 when the frequency tunes the radio. */
    int32_t channel;
};

struct MeshBackendApi {
    /** Unique id, at most MESH_BACKEND_ID_MAX_LENGTH characters */
    const char* id;

    /** Create the backend state. Called on the file operations task when the backend becomes active. */
    void* (*create)(struct MeshHost* host);

    /** Destroy the backend state. Called on the file operations task when another backend becomes active or the service stops. */
    void (*destroy)(void* backend);

    /** Optional NULL-terminated list of selectable radio preset names. Index 0 is the default preset. */
    const char* const* presets;

    /**
     * @param[in] modulation RADIO_MODULATION_LORA, or RADIO_MODULATION_ESPNOW for a radio that can't do LoRa
     * @param[in] backend the backend state, or NULL to only get the parameters of @a preset for a backend that isn't active
     * @param[in] preset index in presets, 0 when the backend has none. Presets are for LoRa.
     * @retval ERROR_NOT_SUPPORTED when the backend can't operate in @a region with @a modulation and @a preset
     */
    error_t (*get_radio_profile)(void* backend, enum RadioRegion region, enum RadioModulation modulation, size_t preset, struct MeshRadioProfile* profile);

    /**
     * Optional. The region that @a preset needs, for presets that set their own frequency.
     * Doesn't use the host or the backend state, and can be called from any thread.
     * @param[in] current the region of the radio
     * @param[out] region @a current when the preset fits it or doesn't depend on the region
     * @retval ERROR_NOT_SUPPORTED when no region allows the preset
     */
    error_t (*get_preset_region)(size_t preset, enum RadioRegion current, enum RadioRegion* region);

    /**
     * Optional. The network parameters of a preset. Doesn't use the host or the backend state, and can be called from any thread.
     * @param[out] network the values of the preset, with an empty scope for none
     */
    void (*get_preset_network)(size_t preset, struct MeshNetworkSettings* network);

    /** Called once the radio is on with the backend's profile */
    void (*on_start)(void* backend);

    /** A frame was received */
    /** @return false when the frame couldn't be read, e.g. a malformed frame or a channel without a known key */
    bool (*on_receive)(void* backend, const uint8_t* data, size_t length, float rssi, float snr);

    /** Called about once per second, and when the time that the backend asked for with mesh_host_schedule_tick() is reached */
    void (*on_tick)(void* backend);

    /**
     * Encode and transmit an outgoing text message. Once its frame is out or failed, the backend reports it with
     * mesh_host_message_transmitted().
     * @param[in] to the recipient, NULL for a channel message
     */
    error_t (*send_text)(void* backend, uint32_t seq, const struct MeshAddress* to, uint8_t channel, const char* text);

    /** Optional */
    error_t (*get_channels)(void* backend, struct MeshChannel* channels, size_t max_count, size_t* count);

    /** Optional */
    error_t (*set_channel)(void* backend, const struct MeshChannel* channel);

    /**
     * Optional. Write a URI that other apps turn into a contact, to show as a QR code.
     * @param[in] contact the contact's address, or NULL for this node
     * @param[in] name the name of the contact, or of this node
     * @retval ERROR_BUFFER_OVERFLOW when the URI doesn't fit
     */
    error_t (*get_contact_uri)(void* backend, const struct MeshAddress* contact, const char* name, char* uri, size_t uri_size);

    /** Optional. Whether @a address can be the address of a contact, e.g. a public key of the right length. */
    bool (*is_valid_contact_address)(void* backend, const struct MeshAddress* address);

    /** Optional. The name this node announces changed, so the backend can announce it again. */
    void (*on_node_name_changed)(void* backend);

    /**
     * Optional.
     * @retval ERROR_NOT_FOUND when there is no such channel
     * @retval ERROR_INVALID_ARGUMENT when the backend can't do without the channel
     */
    error_t (*remove_channel)(void* backend, uint8_t index);

    /**
     * Optional. Announce this node now.
     * @retval ERROR_RESOURCE when the advert couldn't be sent
     */
    error_t (*send_advert)(void* backend, enum MeshAdvertRoute route);

    /** The transmission that the backend started with mesh_host_transmit_now() ended */
    void (*on_transmit_done)(void* backend, enum MeshTransmitResult result);

    /** Optional. The message with sequence number @a seq was cancelled, so it must not be sent (again). */
    void (*cancel_send)(void* backend, uint32_t seq);

    /**
     * Optional. A contact was removed by the user, which a backend can take as the explicit reset of what it remembers about
     * the node, such as a pinned public key. Called on the service thread.
     */
    void (*on_contact_removed)(void* backend, const struct MeshAddress* contact);

    /**
     * Optional. See mesh_set_contact_path(). The hops are validated by the host to be at least 1 and a hash size of 1 to 4,
     * and the host checked that the contact is saved. The backend returns ERROR_RESOURCE when the path couldn't be stored
     * and ERROR_OUT_OF_RANGE when it has no room for a path of another contact.
     */
    error_t (*set_contact_path)(void* backend, const struct MeshAddress* contact, const uint8_t* hops, size_t hop_count, size_t hash_size);

    /** Optional. See mesh_get_contact_path(). */
    error_t (*get_contact_path)(void* backend, const struct MeshAddress* contact, struct MeshContactPath* path);

    /** Optional. See mesh_reset_contact_path(). */
    error_t (*reset_contact_path)(void* backend, const struct MeshAddress* contact);

    /** The MeshFeature values that the backend supports, combined, see mesh_supports() */
    uint32_t features;

    /**
     * Optional, required for MESH_FEATURE_TELEMETRY. Ask a node for its telemetry, see mesh_request_telemetry().
     * The backend reports the answer with mesh_host_telemetry_received().
     * @retval ERROR_NOT_FOUND when the backend doesn't know the node's key
     */
    error_t (*request_telemetry)(void* backend, const struct MeshAddress* node);

    /**
     * Optional. Transmit a frame that the caller of mesh_raw_send() encoded.
     * @retval ERROR_RESOURCE when the frame can't be queued
     */
    error_t (*send_raw)(void* backend, const uint8_t* data, size_t length);

    /**
     * Optional. The frames that wait to be transmitted, for mesh_get_info().
     * @param[out] duty_cycle_blocked whether they are held back because the airtime budget is used up
     */
    void (*get_tx_queue_info)(void* backend, uint32_t* length, bool* duty_cycle_blocked);

    /**
     * Optional. See mesh_get_channel_uri().
     * @retval ERROR_NOT_FOUND when there is no such channel
     * @retval ERROR_OUT_OF_RANGE when the channel can't be shared, e.g. because its name is too long for other apps
     * @retval ERROR_BUFFER_OVERFLOW when the URI doesn't fit
     */
    error_t (*get_channel_uri)(void* backend, uint8_t index, char* uri, size_t uri_size);
};

/**
 * Register a backend. Usually called from the backend module's start().
 * @retval ERROR_INVALID_ARGUMENT when the id is empty or has characters other than letters, digits, '_' and '-'
 * @retval ERROR_ALREADY_EXISTS when a backend with the same id is registered
 * @retval ERROR_RESOURCE when the registry is full
 */
error_t mesh_backend_register(const struct MeshBackendApi* api);

error_t mesh_backend_unregister(const struct MeshBackendApi* api);

// region Host functions, only to be called from backend functions

/**
 * Start transmitting a frame now. The backend decides when frames are sent, and the host reports the end of the
 * transmission with on_transmit_done(). The host refuses frames that exceed the duty cycle of the region.
 * @retval ERROR_OUT_OF_RANGE when the frame is empty or too long
 * @retval ERROR_INVALID_STATE when another transmission is ongoing or there is no radio
 * @retval ERROR_NOT_ALLOWED when the frame doesn't fit the duty cycle, see mesh_host_fits_duty_cycle()
 * @retval ERROR_RESOURCE when the radio couldn't start the transmission
 */
error_t mesh_host_transmit_now(struct MeshHost* host, const uint8_t* data, size_t length);

/** How long a backend waits before it tries a frame again after MESH_TRANSMIT_CHANNEL_BUSY */
#define MESH_CHANNEL_BUSY_RETRY_DELAY_MS 200

/**
 * @return how long a backend keeps trying a frame while the channel is busy: at least 4 seconds, like MeshCore, and
 * longer than the longest packet that the radio can be receiving
 */
uint32_t mesh_host_get_channel_busy_limit_ms(struct MeshHost* host);

/** Count a frame that the backend gave up on after the channel stayed busy, as a failed frame */
void mesh_host_frame_dropped(struct MeshHost* host);

/** @return whether a transmission is ongoing, so mesh_host_transmit_now() would be refused */
bool mesh_host_is_transmitting(struct MeshHost* host);

/** @return whether the radio is receiving a frame, for listen-before-talk. False when the radio can't tell. */
bool mesh_host_is_receiving(struct MeshHost* host);

/** Get the radio profile that the backend runs with */
void mesh_host_get_radio_profile(struct MeshHost* host, struct MeshRadioProfile* profile);

/** @return the estimated airtime of a frame of @a length bytes with the radio profile of the backend */
uint32_t mesh_host_get_airtime_ms(struct MeshHost* host, size_t length);

/** @return the share of the airtime that the region allows in percent, over a sliding hour. 100 when there is no limit. */
uint32_t mesh_host_get_duty_cycle_percent(struct MeshHost* host);

/** @return whether a frame of @a length bytes can be transmitted now without exceeding the duty cycle of the region */
bool mesh_host_fits_duty_cycle(struct MeshHost* host, size_t length);

/**
 * Ask for an on_tick() call after @a delay_ms, for timing finer than the regular tick. The earliest of the pending
 * requests counts, and the regular tick also counts as the requested call.
 */
void mesh_host_schedule_tick(struct MeshHost* host, uint32_t delay_ms);

/**
 * Report that the frame of an outgoing message was transmitted or failed. A queued message becomes MESH_DELIVERY_SENT,
 * a failed one MESH_DELIVERY_FAILED.
 */
void mesh_host_message_transmitted(struct MeshHost* host, uint32_t seq, bool transmitted);

/**
 * Store an incoming text message.
 * @param[in] from the sender, NULL for a channel message from an unknown sender
 * @param[in] sender_time the sender's timestamp in seconds since the Unix epoch, 0 when unknown
 * @return the sequence number of the stored message, 0 on failure
 */
uint32_t mesh_host_receive_text(
    struct MeshHost* host,
    const struct MeshAddress* from,
    uint8_t channel,
    const char* sender_name,
    const char* text,
    float rssi,
    float snr,
    int64_t sender_time
);

/** Update the delivery state of an outgoing message, e.g. MESH_DELIVERY_DELIVERED when acknowledged */
void mesh_host_set_delivery(struct MeshHost* host, uint32_t seq, enum MeshDeliveryState delivery);

/** Mark an outgoing message as sent again. @a attempt counts from 1 up to @a max. */
void mesh_host_set_retry(struct MeshHost* host, uint32_t seq, uint8_t attempt, uint8_t max);

/** Mark an outgoing channel message as heard being repeated @a count times */
void mesh_host_set_repeats(struct MeshHost* host, uint32_t seq, uint8_t count);

/** Record that a node was heard. @a name may be NULL to keep the known name. */
void mesh_host_node_heard(struct MeshHost* host, const struct MeshAddress* address, const char* name, float rssi, float snr);

/** Record that a node announced itself, e.g. a MeshCore advert or a Meshtastic NodeInfo. Also records the node as heard. */
void mesh_host_advert_heard(struct MeshHost* host, const struct MeshAddress* address, const char* name, float rssi, float snr);

/**
 * @return whether the user saved the node as a contact, which a backend can use to keep what it remembers about the node
 * apart from what it remembers about nodes that it only heard
 */
bool mesh_host_is_contact(struct MeshHost* host, const struct MeshAddress* address);

/**
 * Calls @a visitor for each contact that the user saved for the active backend, until it returns false.
 * A backend can use it to know the keys of contacts that it hasn't heard yet.
 * @warning @a visitor runs with the host's lock held: it must not call mesh_host_*() functions.
 */
void mesh_host_for_each_contact(struct MeshHost* host, bool (*visitor)(const struct MeshAddress* address, const char* name, void* context), void* context);

/**
 * Report telemetry that a node sent. Values that @a telemetry doesn't have are kept from earlier reports of the node,
 * e.g. when a network sends the location and the battery separately. A new location without altitude clears the earlier
 * altitude. The host sets the received time.
 */
void mesh_host_telemetry_received(struct MeshHost* host, const struct MeshAddress* from, const struct MeshTelemetry* telemetry);

/**
 * @return the MeshTelemetryPermission values that this node grants @a requester, combined. 0 when sharing is disabled or
 * @a requester isn't a saved contact. A backend answers a telemetry request only when this isn't 0.
 */
uint32_t mesh_host_get_telemetry_permissions(struct MeshHost* host, const struct MeshAddress* requester);

/**
 * Get the telemetry of this node that @a permissions allow: the battery, and the location when location services have one.
 * @param[in] permissions MeshTelemetryPermission values, combined
 */
void mesh_host_get_own_telemetry(struct MeshHost* host, uint32_t permissions, struct MeshTelemetry* telemetry);

/**
 * Runs @a work on the file operations task and waits until it has completed. The backend state can be used by @a work,
 * as the service thread waits.
 * @retval ERROR_NONE the work ran
 * @retval ERROR_RESOURCE the work couldn't be started
 */
error_t mesh_host_run_file_work(struct MeshHost* host, void (*work)(void* context), void* context);

/** Get a path in the backend's own data directory, which exists after this call. Accesses files: see mesh_host_run_file_work(). */
error_t mesh_host_get_data_path(struct MeshHost* host, const char* child_path, char* out_path, size_t out_path_size);

/** Get the network parameters that the backend runs with: the preset's values with the settings applied. The scope is empty for none. */
void mesh_host_get_network(struct MeshHost* host, struct MeshNetworkSettings* network);

/** Get the name this node announces */
void mesh_host_get_node_name(struct MeshHost* host, char* name, size_t name_size);

// endregion

#ifdef __cplusplus
}
#endif
