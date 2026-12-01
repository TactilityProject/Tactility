// SPDX-License-Identifier: Apache-2.0
#pragma once

/*
 * Deprecated: the functions that older firmwares exported for the output volume, mute and the play/pause request.
 * They call the functions of <sound/sound.h>, so apps that were built with them keep working.
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define SOUND_DEPRECATED(message) __attribute__((deprecated(message)))
#else
#define SOUND_DEPRECATED(message)
#endif

SOUND_DEPRECATED("Use sound_get_output_volume()") float tactility_audio_get_output_volume(void);
SOUND_DEPRECATED("Use sound_set_output_volume()") void tactility_audio_set_output_volume(float percent);
SOUND_DEPRECATED("Use sound_is_output_muted()") bool tactility_audio_is_output_muted(void);
SOUND_DEPRECATED("Use sound_set_output_muted()") void tactility_audio_set_output_muted(bool muted);
SOUND_DEPRECATED("Use sound_consume_play_pause_request()") bool tactility_audio_consume_play_pause_request(void);
SOUND_DEPRECATED("Use sound_clear_play_pause_request()") void tactility_audio_clear_play_pause_request(void);

#ifdef __cplusplus
}
#endif
