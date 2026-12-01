#include <Tactility/service/sound/Sound.h>
#include <Tactility/service/sound/SoundService.h>
#include <Tactility/service/ServiceManifest.h>
#include <Tactility/service/ServiceRegistration.h>

namespace tt::service::sound {

extern const ServiceManifest manifest;

// The service is only registered when audio hardware is present (see InitServices.cpp);
// treat "not registered" as "no device bound" rather than asserting via findSoundService().
static std::shared_ptr<SoundService> tryFindSoundService() {
    return findServiceById<SoundService>(manifest.id);
}

std::shared_ptr<PubSub<SoundEvent>> getPubsub() {
    if (auto service = tryFindSoundService()) {
        return service->getPubsub();
    }
    // No audio hardware, service was never registered: hand back an inert pubsub
    // that nothing ever publishes to, so callers can subscribe/unsubscribe safely.
    static auto fallbackPubsub = std::make_shared<PubSub<SoundEvent>>();
    return fallbackPubsub;
}

bool isAvailable() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isAvailable();
}

bool isInputAvailable() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isInputAvailable();
}

bool isOutputAvailable() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isOutputAvailable();
}

bool isInputEnabled() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isInputEnabled();
}

void setInputEnabled(bool enabled) {
    if (auto service = tryFindSoundService()) {
        service->setInputEnabled(enabled);
    }
}

bool isOutputEnabled() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isOutputEnabled();
}

void setOutputEnabled(bool enabled) {
    if (auto service = tryFindSoundService()) {
        service->setOutputEnabled(enabled);
    }
}

float getInputVolume() {
    auto service = tryFindSoundService();
    return service != nullptr ? service->getInputVolume() : 0.0f;
}

void setInputVolume(float percent) {
    if (auto service = tryFindSoundService()) {
        service->setInputVolume(percent);
    }
}

float getOutputVolume() {
    auto service = tryFindSoundService();
    return service != nullptr ? service->getOutputVolume() : 0.0f;
}

void setOutputVolume(float percent) {
    if (auto service = tryFindSoundService()) {
        service->setOutputVolume(percent);
    }
}

bool isInputMuted() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isInputMuted();
}

void setInputMuted(bool muted) {
    if (auto service = tryFindSoundService()) {
        service->setInputMuted(muted);
    }
}

bool isOutputMuted() {
    auto service = tryFindSoundService();
    return service != nullptr && service->isOutputMuted();
}

void setOutputMuted(bool muted) {
    if (auto service = tryFindSoundService()) {
        service->setOutputMuted(muted);
    }
}

} // namespace tt::service::sound
