#include <Tactility/service/gpstime/GpsTimeSyncService.h>

#include <Tactility/service/ServiceManifest.h>
#include <Tactility/service/ServiceRegistration.h>
#include <Tactility/settings/Time.h>

#include <gps/gps.h>
#include <tactility/device.h>
#include <tactility/log.h>
#include <tactility/event.h>
#include <tactility/system_event.h>
#include <tactility/system_time.h>

#include <cstring>
#include <ctime>
#include <sys/time.h>

namespace tt::service::gpstime {

constexpr auto* TAG = "GpsTimeSync";
constexpr TickType_t TIMER_INTERVAL_TICKS = 2000 / portTICK_PERIOD_MS;

void GpsTimeSyncService::onLocationTime(int64_t timeMs) {
    if (done.exchange(true)) {
        return;
    }

    timeval now = {};
    gettimeofday(&now, nullptr);
    const int64_t systemTimeMs = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    if (!shouldApplyGpsTime(timeMs, systemTimeMs, system_time_is_synced())) {
        LOG_I(TAG, "System time is within %lld ms of GPS time", static_cast<long long>(MAX_DRIFT_MS));
        return;
    }

    const error_t error = system_time_set(timeMs);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to set the system time to %lld: %s", static_cast<long long>(timeMs), error_to_string(error));
        return;
    }
    LOG_I(TAG, "System time set from GPS (%lld)", static_cast<long long>(timeMs / 1000));
}

void GpsTimeSyncService::onTimer() {
    if (done) {
        // GPS only needs to run until the time was announced
        if (subscribed.exchange(false)) {
            location_unsubscribe(&subscription);
        }
        return;
    }
    // Fixes only come in while something is subscribed to the location, which needs location services to be enabled
    if (!subscribed && location_is_enabled() && location_subscribe_with_precision(&subscription, &eventGroup, "Time sync", LOCATION_PRECISION_APPROXIMATE) == ERROR_NONE) {
        subscribed = true;
    }
}

void GpsTimeSyncService::onLocationTimeTrampoline(const void*, const void* data, size_t, void* context) {
    LocationTimeEvent event;
    memcpy(&event, data, sizeof(event));
    static_cast<GpsTimeSyncService*>(context)->onLocationTime(event.time_ms);
}

bool GpsTimeSyncService::onStart(ServiceContext& /*serviceContext*/) {
    Device* gps = nullptr;
    if (!settings::isGpsTimeSyncAtBoot() || device_get_first_by_type(&GPS_TYPE, &gps) != ERROR_NONE) {
        return true;
    }
    device_put(gps);

    if (event_subscribe_callback(system_event_channel(KERNEL_EVENT_LOCATION_TIME), nullptr, &GpsTimeSyncService::onLocationTimeTrampoline, this, &locationTimeSubscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to listen for GPS time");
        return true;
    }

    task_event_group_construct(&eventGroup);
    eventGroupConstructed = true;
    // Subscribes now, or as soon as location services are enabled
    onTimer();
    timer = std::make_unique<Timer>(Timer::Type::Periodic, TIMER_INTERVAL_TICKS, [this] { onTimer(); });
    timer->start();
    return true;
}

void GpsTimeSyncService::onStop(ServiceContext& /*serviceContext*/) {
    if (timer) {
        timer->stop();
        timer = nullptr;
    }
    if (locationTimeSubscription != nullptr) {
        event_unsubscribe(locationTimeSubscription);
        locationTimeSubscription = nullptr;
    }
    if (subscribed.exchange(false)) {
        location_unsubscribe(&subscription);
    }
    if (eventGroupConstructed) {
        task_event_group_destruct(&eventGroup);
        eventGroupConstructed = false;
    }
}

extern const ServiceManifest manifest = {
    .id = "tactility.gpstime",
    .createService = create<GpsTimeSyncService>
};

} // namespace tt::service::gpstime
