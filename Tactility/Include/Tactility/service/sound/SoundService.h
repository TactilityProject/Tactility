#pragma once

#include <Tactility/DispatcherThread.h>
#include <Tactility/Mutex.h>
#include <Tactility/PubSub.h>
#include <Tactility/service/Service.h>
#include <Tactility/service/ServiceContext.h>
#include <Tactility/service/sound/Sound.h>

#include <tactility/drivers/audio_stream.h>

#include <memory>

struct Device;

namespace tt::service::sound {

class SoundService final : public Service {

    Mutex mutex;
    Device* streamDevice = nullptr;
    std::shared_ptr<PubSub<SoundEvent>> pubsub = std::make_shared<PubSub<SoundEvent>>();

    // Handles media keys of HID devices away from the task of their transport
    std::unique_ptr<DispatcherThread> mediaKeyThread;

    void findStreamDevice();
    void onMediaKey(uint16_t usage);
    static void onMediaKeyCallback(Device* device, uint16_t usage, bool pressed, void* context);
    void onDriverChanged(Device* device, enum AudioCodecDirection direction, enum AudioStreamChange change);
    static void onDriverChangedCallback(Device* device, enum AudioCodecDirection direction, enum AudioStreamChange change, void* userData);

public:

    bool onStart(ServiceContext& serviceContext) override;
    void onStop(ServiceContext& serviceContext) override;

    bool isAvailable() const;

    /** @return true if a codec supporting input (microphone) is bound for this device */
    bool isInputAvailable() const;
    /** @return true if a codec supporting output (speaker) is bound for this device */
    bool isOutputAvailable() const;

    bool isInputEnabled() const;
    void setInputEnabled(bool enabled);

    bool isOutputEnabled() const;
    void setOutputEnabled(bool enabled);

    float getInputVolume() const;
    void setInputVolume(float percent);

    float getOutputVolume() const;
    void setOutputVolume(float percent);

    bool isInputMuted() const;
    void setInputMuted(bool muted);

    bool isOutputMuted() const;
    void setOutputMuted(bool muted);

    std::shared_ptr<PubSub<SoundEvent>> getPubsub() const { return pubsub; }
};

std::shared_ptr<SoundService> findSoundService();

} // namespace tt::service::sound
