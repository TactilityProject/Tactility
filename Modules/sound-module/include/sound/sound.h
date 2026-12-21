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
#define SOUND_DEVICE_NAME_MAX_LENGTH 31

/** The saved settings of an audio device for one direction */
struct SoundDeviceSettings {
    /** 0..100 */
    float volume;
    bool muted;
};

/** @return true to continue iterating */
typedef bool (*SoundDeviceCallback)(struct Device* device, void* context);

/**
 * Calls @a callback for every started AUDIO_CODEC_TYPE device that supports @a direction.
 * @param[in] direction AUDIO_CODEC_DIR_INPUT or AUDIO_CODEC_DIR_OUTPUT
 */
void sound_for_each_device(enum AudioCodecDirection direction, void* context, SoundDeviceCallback callback);

/**
 * @brief Gets the device that is used for @a direction while it is started.
 * The first call reads the settings file. The other functions read the settings that it loaded.
 * @param[out] out_name the device name, empty when the device is picked automatically
 * @retval ERROR_NONE on success
 * @retval ERROR_BUFFER_OVERFLOW when the name doesn't fit
 */
error_t sound_get_default_device(enum AudioCodecDirection direction, char* out_name, size_t out_name_size);

/**
 * @brief Sets the device that is used for @a direction while it is started, saves it and binds it to the audio stream.
 * While it isn't started, a device is picked automatically.
 * @param[in] name the device name, or NULL or empty to pick one automatically
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT when the name is too long
 */
error_t sound_set_default_device(enum AudioCodecDirection direction, const char* name);

/** @return true when a device that is connected becomes the default device of the directions that it supports */
bool sound_get_switch_to_new_devices(void);

/** Sets and saves whether a device that is connected becomes the default device of the directions that it supports */
void sound_set_switch_to_new_devices(bool enabled);

/** @return the device that the audio stream uses for @a direction, or NULL when there is none. The caller must call device_put() on it. */
struct Device* sound_get_active_device(enum AudioCodecDirection direction);

/**
 * Gets the saved settings of a device. Devices that have no saved settings get the defaults.
 * The settings of devices that are disconnected are kept.
 */
void sound_get_device_settings(const char* name, enum AudioCodecDirection direction, struct SoundDeviceSettings* out_settings);

/** Saves the settings of a device. It doesn't change the audio stream. */
void sound_set_device_settings(const char* name, enum AudioCodecDirection direction, const struct SoundDeviceSettings* settings);

/** @return the saved setting that tells whether @a direction is enabled */
bool sound_get_direction_enabled(enum AudioCodecDirection direction);

/** Saves whether @a direction is enabled. It doesn't change the audio stream. */
void sound_set_direction_enabled(enum AudioCodecDirection direction, bool enabled);

/** @return the volume of the output in the range 0..100, or 0 without audio */
float sound_get_output_volume(void);

/** Sets the volume of the output in the range 0..100, which is saved for the active device */
void sound_set_output_volume(float percent);

/** @return true when the output is muted */
bool sound_is_output_muted(void);

/** Mutes or unmutes the output, which is saved for the active device */
void sound_set_output_muted(bool muted);

/**
 * Requests a media transport Play/Pause toggle, e.g. from a headset button or media keyboard. Safe to call from any task.
 * A media app consumes the request with sound_consume_play_pause_request() on its own task and toggles playback.
 */
void sound_request_play_pause(void);

/** Returns and clears a pending Play/Pause request. @return false when nothing was requested */
bool sound_consume_play_pause_request(void);

/** Clears a pending Play/Pause request without acting on it, e.g. when a media app opens */
void sound_clear_play_pause_request(void);

/** Binds the default devices and applies the enabled directions and the settings of the active devices to the audio stream */
void sound_apply_settings(void);

/** Applies the saved settings of the active device of @a direction to the audio stream, e.g. after it changed */
void sound_apply_device_settings(enum AudioCodecDirection direction);

#ifdef __cplusplus
}
#endif
