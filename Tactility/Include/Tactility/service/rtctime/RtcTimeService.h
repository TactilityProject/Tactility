#pragma once

#include <Tactility/service/Service.h>

#include <memory>

#include <cstddef>

struct Device;
struct EventSubscription;

namespace tt::service::rtctime {

class RtcTimeService final : public Service {

    EventSubscription* timeChangedSubscription = nullptr;
    Device* rtcDevice = nullptr;

    Device* findRtcDevice();
    void onTimeChanged();
    static void onTimeChangedTrampoline(const void* source, const void* data, size_t size, void* context);

public:

    bool onStart(ServiceContext& serviceContext) override;
    void onStop(ServiceContext& serviceContext) override;

    bool isAvailable() const;
};

std::shared_ptr<RtcTimeService> findRtcTimeService();

} // namespace tt::service::rtctime
