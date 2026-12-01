#pragma once

#include <Tactility/PubSub.h>

#include <memory>

namespace tt::service::sound {

enum class SoundEvent {
    InputEnabledChanged,
    OutputEnabledChanged,
    InputVolumeChanged,
    OutputVolumeChanged,
    InputMuteChanged,
    OutputMuteChanged,
    /** The device that is used for input changed, e.g. when a USB headset was connected */
    InputDeviceChanged,
    OutputDeviceChanged
};

/** @return the audio pubsub that broadcasts SoundEvent objects */
std::shared_ptr<PubSub<SoundEvent>> getPubsub();

/** @return true when an AUDIO_STREAM_TYPE device is bound and ready */
bool isAvailable();

/** @return true if a codec supporting input (microphone) is bound, e.g. a device with a speaker but no mic returns false */
bool isInputAvailable();

/** @return true if a codec supporting output (speaker) is bound, e.g. a device with a mic but no speaker returns false */
bool isOutputAvailable();

bool isInputEnabled();
void setInputEnabled(bool enabled);

bool isOutputEnabled();
void setOutputEnabled(bool enabled);

float getInputVolume();
void setInputVolume(float percent);

float getOutputVolume();
void setOutputVolume(float percent);

bool isInputMuted();
void setInputMuted(bool muted);

bool isOutputMuted();
void setOutputMuted(bool muted);

} // namespace tt::service::sound
