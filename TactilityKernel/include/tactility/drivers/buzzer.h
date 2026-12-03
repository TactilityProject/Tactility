// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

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
 * Drivers may block for the duration of the sequence. Callers that need to keep running should
 * invoke play() from a task that may block.
 */
struct BuzzerApi {
    /**
     * @brief Plays a sequence of notes.
     * @param[in] device the buzzer device
     * @param[in] notes the notes to play; may be null when count is 0
     * @param[in] count number of notes
     * @retval ERROR_NONE on success
     */
    error_t (*play)(struct Device* device, const struct BuzzerNote* notes, size_t count);
};

/**
 * @brief Plays a sequence of notes on the specified buzzer device.
 */
error_t buzzer_play(struct Device* device, const struct BuzzerNote* notes, size_t count);

/** Device type for buzzers. */
extern const struct DeviceType BUZZER_TYPE;

#ifdef __cplusplus
}
#endif
