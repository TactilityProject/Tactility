// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include <tactility/device.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief One step of a buzzer sequence.
 *
 * A frequency of 0 is a pause. Duration is in milliseconds.
 */
struct BuzzerNote {
    uint16_t frequency_hz;
    uint16_t duration_ms;
};

/**
 * @brief API for buzzer drivers.
 *
 * play() starts a sequence and returns immediately; the driver owns the playback task and
 * state. A driver may return ERROR_RESOURCE_BUSY when a sequence is already playing. stop()
 * cancels playback and returns once the output is silent when the driver supports it.
 */
struct BuzzerApi {
    /**
     * @brief Starts a sequence of notes.
     * @param[in] device the buzzer device
     * @param[in] notes the notes to play; may be null when count is 0
     * @param[in] count number of notes
     * @retval ERROR_NONE when playback started
     * @retval ERROR_RESOURCE_BUSY when a sequence is already playing
     */
    error_t (*play)(struct Device* device, const struct BuzzerNote* notes, size_t count);
    /** @brief Stops playback. */
    error_t (*stop)(struct Device* device);
    /** @brief Whether a sequence is currently playing. */
    bool (*is_playing)(struct Device* device);
};

/**
 * @brief Starts a sequence of notes on the specified buzzer device.
 */
error_t buzzer_play(struct Device* device, const struct BuzzerNote* notes, size_t count);

/**
 * @brief Stops playback on the specified buzzer device.
 */
error_t buzzer_stop(struct Device* device);

/**
 * @brief Whether the specified buzzer device is playing a sequence.
 */
bool buzzer_is_playing(struct Device* device);

/** Device type for buzzers. */
extern const struct DeviceType BUZZER_TYPE;

#ifdef __cplusplus
}
#endif
