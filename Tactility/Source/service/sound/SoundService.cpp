#include <Tactility/service/sound/SoundService.h>

#include <Tactility/service/ServiceManifest.h>
#include <Tactility/service/ServiceRegistration.h>

#include <sound/sound.h>

#include <tactility/device.h>
#include <tactility/drivers/audio_codec.h>
#include <tactility/drivers/audio_stream.h>
#include <tactility/drivers/hid.h>
#include <tactility/drivers/hid_consumer.h>
#include <tactility/log.h>

#include <algorithm>

namespace tt::service::sound {

constexpr auto* TAG = "SoundService";
constexpr float MEDIA_VOLUME_STEP_PERCENT = 5.0f;
extern const ServiceManifest manifest;

void SoundService::findStreamDevice() {
    streamDevice = nullptr;
    device_for_each_of_type(&AUDIO_STREAM_TYPE, &streamDevice, [](Device* device, void* context) -> bool {
        if (device_is_ready(device)) {
            *static_cast<Device**>(context) = device;
            return false;
        }
        return true;
    });
}

void SoundService::onDriverChangedCallback(Device* device, enum AudioCodecDirection direction, enum AudioStreamChange change, void* userData) {
    static_cast<SoundService*>(userData)->onDriverChanged(device, direction, change);
}

/** Saves the change, or applies the settings of the device that became active */
static void saveChange(Device* device, enum AudioCodecDirection direction, enum AudioStreamChange change) {
    if (change == AUDIO_STREAM_CHANGE_CODEC) {
        sound_apply_device_settings(direction);
        return;
    }
    if (change == AUDIO_STREAM_CHANGE_ENABLED) {
        bool enabled = true;
        if (audio_stream_get_enabled(device, direction, &enabled) == ERROR_NONE) {
            sound_set_direction_enabled(direction, enabled);
        }
        return;
    }
    Device* codec = nullptr;
    if (audio_stream_get_codec(device, direction, &codec) != ERROR_NONE || codec == nullptr) {
        return;
    }
    // Only the field that changed, as the other one can still be that of the previous device while its settings are applied
    SoundDeviceSettings settings;
    sound_get_device_settings(codec->name, direction, &settings);
    if (change == AUDIO_STREAM_CHANGE_VOLUME) {
        audio_stream_get_volume(device, direction, &settings.volume);
    } else {
        audio_stream_get_mute(device, direction, &settings.muted);
    }
    sound_set_device_settings(codec->name, direction, &settings);
    device_put(codec);
}

void SoundService::onDriverChanged(Device* device, enum AudioCodecDirection direction, enum AudioStreamChange change) {
    bool isInput = (direction == AUDIO_CODEC_DIR_INPUT);
    SoundEvent event;
    switch (change) {
        case AUDIO_STREAM_CHANGE_VOLUME:
            event = isInput ? SoundEvent::InputVolumeChanged : SoundEvent::OutputVolumeChanged;
            break;
        case AUDIO_STREAM_CHANGE_MUTE:
            event = isInput ? SoundEvent::InputMuteChanged : SoundEvent::OutputMuteChanged;
            break;
        case AUDIO_STREAM_CHANGE_CODEC:
            event = isInput ? SoundEvent::InputDeviceChanged : SoundEvent::OutputDeviceChanged;
            break;
        case AUDIO_STREAM_CHANGE_ENABLED:
        default:
            event = isInput ? SoundEvent::InputEnabledChanged : SoundEvent::OutputEnabledChanged;
            break;
    }

    // Called synchronously from the set*() caller's call stack, but AFTER it has already
    // released mutex (see setInputEnabled() etc.) -- pubsub->publish() below re-enters this
    // service (e.g. a subscriber's refresh() calling getOutputVolume()) on the same task,
    // which would deadlock on the non-recursive Mutex type if we were still holding it here.
    // The audio module queues the saving of the settings, which doesn't block.
    saveChange(device, direction, change);
    pubsub->publish(event);
}

void SoundService::onMediaKeyCallback(Device*, uint16_t usage, bool pressed, void* context) {
    if (!pressed) {
        return;
    }
    auto* service = static_cast<SoundService*>(context);
    // Started on the first media key to save memory. The callbacks never run at the same time.
    if (service->mediaKeyThread == nullptr) {
        service->mediaKeyThread = std::make_unique<DispatcherThread>("media_keys", 3072);
        service->mediaKeyThread->start();
    }
    service->mediaKeyThread->dispatch([service, usage] { service->onMediaKey(usage); });
}

void SoundService::onMediaKey(uint16_t usage) {
    switch (usage) {
        case HID_CONSUMER_USAGE_VOLUME_INCREMENT:
        case HID_CONSUMER_USAGE_VOLUME_DECREMENT: {
            float volume = getOutputVolume();
            volume += usage == HID_CONSUMER_USAGE_VOLUME_INCREMENT ? MEDIA_VOLUME_STEP_PERCENT : -MEDIA_VOLUME_STEP_PERCENT;
            setOutputVolume(std::clamp(volume, 0.0f, 100.0f));
            break;
        }
        case HID_CONSUMER_USAGE_PLAY_PAUSE:
            sound_request_play_pause();
            break;
        default:
            LOG_D(TAG, "Unhandled media key 0x%02X", usage);
            break;
    }
}

bool SoundService::onStart(ServiceContext& serviceContext) {
    findStreamDevice();

    if (streamDevice == nullptr) {
        LOG_W(TAG, "No audio stream device found; service is unavailable");
    } else {
        // Reads the settings file
        sound_apply_settings();
        audio_stream_set_change_callback(streamDevice, &onDriverChangedCallback, this);
    }

    // Media keys use the stream device, so they are handled once it is set up
    if (hid_consumer_key_callback_add(&onMediaKeyCallback, this) != ERROR_NONE) {
        LOG_W(TAG, "Failed to listen to media keys");
    }

    return true;
}

void SoundService::onStop(ServiceContext& serviceContext) {
    hid_consumer_key_callback_remove(&onMediaKeyCallback, this);
    if (mediaKeyThread != nullptr) {
        mediaKeyThread->stop();
        mediaKeyThread = nullptr;
    }
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        if (streamDevice != nullptr) {
            audio_stream_set_change_callback(streamDevice, nullptr, nullptr);
        }
        streamDevice = nullptr;
    }
}

bool SoundService::isAvailable() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    return streamDevice != nullptr;
}

bool SoundService::isInputAvailable() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool supported = false;
    if (streamDevice != nullptr) {
        audio_stream_is_supported(streamDevice, AUDIO_CODEC_DIR_INPUT, &supported);
    }
    return supported;
}

bool SoundService::isOutputAvailable() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool supported = false;
    if (streamDevice != nullptr) {
        audio_stream_is_supported(streamDevice, AUDIO_CODEC_DIR_OUTPUT, &supported);
    }
    return supported;
}

bool SoundService::isInputEnabled() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool enabled = false;
    if (streamDevice != nullptr) {
        audio_stream_get_enabled(streamDevice, AUDIO_CODEC_DIR_INPUT, &enabled);
    }
    return enabled;
}

void SoundService::setInputEnabled(bool enabled) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // Must not hold mutex here: this can synchronously trigger onDriverChanged() ->
    // pubsub->publish(), which re-enters this service (e.g. a subscriber's refresh()
    // calling isInputEnabled()) on the SAME task/call-stack. mutex is a non-recursive
    // FreeRTOS mutex, so holding it across this call deadlocks that re-entrant call.
    audio_stream_set_enabled(device, AUDIO_CODEC_DIR_INPUT, enabled);
}

bool SoundService::isOutputEnabled() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool enabled = false;
    if (streamDevice != nullptr) {
        audio_stream_get_enabled(streamDevice, AUDIO_CODEC_DIR_OUTPUT, &enabled);
    }
    return enabled;
}

void SoundService::setOutputEnabled(bool enabled) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // See setInputEnabled() for why mutex must be released before this call.
    audio_stream_set_enabled(device, AUDIO_CODEC_DIR_OUTPUT, enabled);
}

float SoundService::getInputVolume() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    float volume = 0.0f;
    if (streamDevice != nullptr) {
        audio_stream_get_volume(streamDevice, AUDIO_CODEC_DIR_INPUT, &volume);
    }
    return volume;
}

void SoundService::setInputVolume(float percent) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // See setInputEnabled() for why mutex must be released before this call.
    audio_stream_set_volume(device, AUDIO_CODEC_DIR_INPUT, percent);
}

float SoundService::getOutputVolume() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    float volume = 0.0f;
    if (streamDevice != nullptr) {
        audio_stream_get_volume(streamDevice, AUDIO_CODEC_DIR_OUTPUT, &volume);
    }
    return volume;
}

void SoundService::setOutputVolume(float percent) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // See setInputEnabled() for why mutex must be released before this call.
    audio_stream_set_volume(device, AUDIO_CODEC_DIR_OUTPUT, percent);
}

bool SoundService::isInputMuted() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool muted = false;
    if (streamDevice != nullptr) {
        audio_stream_get_mute(streamDevice, AUDIO_CODEC_DIR_INPUT, &muted);
    }
    return muted;
}

void SoundService::setInputMuted(bool muted) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // See setInputEnabled() for why mutex must be released before this call.
    audio_stream_set_mute(device, AUDIO_CODEC_DIR_INPUT, muted);
}

bool SoundService::isOutputMuted() const {
    auto lock = mutex.asScopedLock();
    lock.lock();
    bool muted = false;
    if (streamDevice != nullptr) {
        audio_stream_get_mute(streamDevice, AUDIO_CODEC_DIR_OUTPUT, &muted);
    }
    return muted;
}

void SoundService::setOutputMuted(bool muted) {
    Device* device;
    {
        auto lock = mutex.asScopedLock();
        lock.lock();
        device = streamDevice;
    }
    if (device == nullptr) {
        return;
    }
    // See setInputEnabled() for why mutex must be released before this call.
    audio_stream_set_mute(device, AUDIO_CODEC_DIR_OUTPUT, muted);
}

// Precondition: SoundService must already be registered and started. Audio.cpp's wrapper
// functions do NOT use this (they must tolerate the service never having been registered
// on devices without audio hardware) - this is for callers that require the service to exist.
std::shared_ptr<SoundService> findSoundService() {
    auto service = findServiceById(manifest.id);
    assert(service != nullptr);
    return std::static_pointer_cast<SoundService>(service);
}

extern const ServiceManifest manifest = {
    .id = "tactility.sound",
    .createService = create<SoundService>
};

} // namespace tt::service::sound
