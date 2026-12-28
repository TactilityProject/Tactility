// SPDX-License-Identifier: Apache-2.0
#include <sound/sound.h>
#include <tactility/audio_service.h>
#include <sound/module.h>

#include <tactility/device_event.h>
#include <tactility/error.h>
#include <tactility/module.h>

extern "C" {

void sound_on_device_event(const void* source, const void* data, size_t size, void* context);

static EventSubscription* device_subscription = nullptr;

/** Devices that start after this are connected later, e.g. USB audio, and are switched to */
static error_t start() {
    return event_subscribe_callback(device_event_channel(), nullptr, sound_on_device_event, nullptr, &device_subscription);
}

static error_t stop() {
    event_unsubscribe(device_subscription);
    device_subscription = nullptr;
    return ERROR_NONE;
}

// The table exports the deprecated functions too
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
static const ModuleSymbol sound_module_symbols[] = {
    DEFINE_MODULE_SYMBOL(sound_for_each_device),
    DEFINE_MODULE_SYMBOL(sound_get_default_device),
    DEFINE_MODULE_SYMBOL(sound_set_default_device),
    DEFINE_MODULE_SYMBOL(sound_get_switch_to_new_devices),
    DEFINE_MODULE_SYMBOL(sound_set_switch_to_new_devices),
    DEFINE_MODULE_SYMBOL(sound_get_active_device),
    DEFINE_MODULE_SYMBOL(sound_get_device_settings),
    DEFINE_MODULE_SYMBOL(sound_set_device_settings),
    DEFINE_MODULE_SYMBOL(sound_get_direction_enabled),
    DEFINE_MODULE_SYMBOL(sound_set_direction_enabled),
    DEFINE_MODULE_SYMBOL(sound_apply_settings),
    DEFINE_MODULE_SYMBOL(sound_apply_device_settings),
    DEFINE_MODULE_SYMBOL(sound_get_output_volume),
    DEFINE_MODULE_SYMBOL(sound_set_output_volume),
    DEFINE_MODULE_SYMBOL(sound_is_output_muted),
    DEFINE_MODULE_SYMBOL(sound_set_output_muted),
    DEFINE_MODULE_SYMBOL(sound_request_play_pause),
    DEFINE_MODULE_SYMBOL(sound_consume_play_pause_request),
    DEFINE_MODULE_SYMBOL(sound_clear_play_pause_request),
    // Deprecated, exported for apps that were built with them
    DEFINE_MODULE_SYMBOL(tactility_audio_get_output_volume),
    DEFINE_MODULE_SYMBOL(tactility_audio_set_output_volume),
    DEFINE_MODULE_SYMBOL(tactility_audio_is_output_muted),
    DEFINE_MODULE_SYMBOL(tactility_audio_set_output_muted),
    DEFINE_MODULE_SYMBOL(tactility_audio_consume_play_pause_request),
    DEFINE_MODULE_SYMBOL(tactility_audio_clear_play_pause_request),
    MODULE_SYMBOL_TERMINATOR
};
#pragma GCC diagnostic pop

Module sound_module = {
    .name = "sound",
    .start = start,
    .stop = stop,
    .drivers = nullptr,
    .symbols = sound_module_symbols,
    .internal = nullptr,
};

}
