// SPDX-License-Identifier: Apache-2.0
#include <audio/audio.h>
#include <audio/module.h>

#include <tactility/device_listener.h>
#include <tactility/error.h>
#include <tactility/module.h>

extern "C" {

void audio_on_device_event(Device* device, DeviceEvent event, void* context);

/** Devices that start after this are connected later, e.g. USB audio, and are switched to */
static error_t start() {
    device_listener_add(audio_on_device_event, nullptr);
    return ERROR_NONE;
}

static error_t stop() {
    device_listener_remove(audio_on_device_event, nullptr);
    return ERROR_NONE;
}

static const ModuleSymbol audio_module_symbols[] = {
    DEFINE_MODULE_SYMBOL(audio_for_each_device),
    DEFINE_MODULE_SYMBOL(audio_get_default_device),
    DEFINE_MODULE_SYMBOL(audio_set_default_device),
    DEFINE_MODULE_SYMBOL(audio_get_switch_to_new_devices),
    DEFINE_MODULE_SYMBOL(audio_set_switch_to_new_devices),
    DEFINE_MODULE_SYMBOL(audio_get_active_device),
    DEFINE_MODULE_SYMBOL(audio_get_device_settings),
    DEFINE_MODULE_SYMBOL(audio_set_device_settings),
    DEFINE_MODULE_SYMBOL(audio_get_direction_enabled),
    DEFINE_MODULE_SYMBOL(audio_set_direction_enabled),
    DEFINE_MODULE_SYMBOL(audio_apply_settings),
    DEFINE_MODULE_SYMBOL(audio_apply_device_settings),
    MODULE_SYMBOL_TERMINATOR
};

Module audio_module = {
    .name = "audio",
    .start = start,
    .stop = stop,
    .drivers = nullptr,
    .symbols = audio_module_symbols,
    .internal = nullptr,
};

}
