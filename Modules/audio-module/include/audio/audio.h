// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/audio_codec.h>
#include <tactility/error.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

/** The maximum length of an audio device name, without the terminating null character */
#define AUDIO_DEVICE_NAME_MAX_LENGTH 31

/** The saved settings of an audio device for one direction */
struct AudioDeviceSettings {
    /** 0..100 */
    float volume;
    bool muted;
};

/** @return true to continue iterating */
typedef bool (*AudioDeviceCallback)(struct Device* device, void* context);

/**
 * Calls @a callback for every started AUDIO_CODEC_TYPE device that supports @a direction.
 * @param[in] direction AUDIO_CODEC_DIR_INPUT or AUDIO_CODEC_DIR_OUTPUT
 */
void audio_for_each_device(enum AudioCodecDirection direction, void* context, AudioDeviceCallback callback);

/**
 * @brief Gets the device that is used for @a direction while it is started.
 * The first call reads the settings file. The other functions read the settings that it loaded.
 * @param[out] out_name the device name, empty when the device is picked automatically
 * @retval ERROR_NONE on success
 * @retval ERROR_BUFFER_OVERFLOW when the name doesn't fit
 */
error_t audio_get_default_device(enum AudioCodecDirection direction, char* out_name, size_t out_name_size);

/**
 * @brief Sets the device that is used for @a direction while it is started, saves it and binds it to the audio stream.
 * While it isn't started, a device is picked automatically.
 * @param[in] name the device name, or NULL or empty to pick one automatically
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT when the name is too long
 */
error_t audio_set_default_device(enum AudioCodecDirection direction, const char* name);

/** @return true when a device that is connected becomes the default device of the directions that it supports */
bool audio_get_switch_to_new_devices(void);

/** Sets and saves whether a device that is connected becomes the default device of the directions that it supports */
void audio_set_switch_to_new_devices(bool enabled);

/** @return the device that the audio stream uses for @a direction, or NULL when there is none */
struct Device* audio_get_active_device(enum AudioCodecDirection direction);

/**
 * Gets the saved settings of a device. Devices that have no saved settings get the defaults.
 * The settings of devices that are disconnected are kept.
 */
void audio_get_device_settings(const char* name, enum AudioCodecDirection direction, struct AudioDeviceSettings* out_settings);

/** Saves the settings of a device. It doesn't change the audio stream. */
void audio_set_device_settings(const char* name, enum AudioCodecDirection direction, const struct AudioDeviceSettings* settings);

/** @return the saved setting that tells whether @a direction is enabled */
bool audio_get_direction_enabled(enum AudioCodecDirection direction);

/** Saves whether @a direction is enabled. It doesn't change the audio stream. */
void audio_set_direction_enabled(enum AudioCodecDirection direction, bool enabled);

/** Binds the default devices and applies the enabled directions and the settings of the active devices to the audio stream */
void audio_apply_settings(void);

/** Applies the saved settings of the active device of @a direction to the audio stream, e.g. after it changed */
void audio_apply_device_settings(enum AudioCodecDirection direction);

#ifdef __cplusplus
}
#endif
