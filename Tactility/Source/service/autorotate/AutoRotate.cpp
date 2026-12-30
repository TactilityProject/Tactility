#include <Tactility/service/autorotate/AutoRotateService.h>
#include <Tactility/service/ServiceManifest.h>
#include <Tactility/service/ServiceRegistration.h>

#include <tactility/delay.h>
#include <tactility/drivers/imu.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>

#include <lvgl/lvgl.h>

namespace tt::service::autorotate {

constexpr auto* TAG = "AutoRotate";

using settings::display::Orientation;

void AutoRotateService::tick() {
    if (settingsReloadRequested.exchange(false, std::memory_order_acq_rel)) {
        settings::display::DisplaySettings reloaded;
        const error_t error = file_ops_run([](void* context) {
            *static_cast<settings::display::DisplaySettings*>(context) = settings::display::loadOrGetDefault();
        }, &reloaded);
        if (error != ERROR_NONE || !lvgl_try_lock(100)) {
            // Put the request back - a reloadSettings() call racing this exchange must not be lost.
            settingsReloadRequested.store(true, std::memory_order_release);
            return;
        }
        cachedDisplaySettings = reloaded;
        orientationMath.reset(settings::display::toLvglDisplayRotation(cachedDisplaySettings.orientation));
        lvgl_unlock();
    }

    if (!cachedDisplaySettings.autoRotateEnabled) {
        return;
    }

    ::Device* imu;
    if (device_get_first_active_by_type(&IMU_TYPE, &imu) != ERROR_NONE) {
        return;
    }

    ImuAccelData accel;
    error_t result = imu_read_accel(imu, &accel);
    device_put(imu);
    if (result != ERROR_NONE) {
        return;
    }

    if (!lvgl_try_lock(100)) {
        return; // Retry on next tick
    }

    lv_display_rotation_t rotation = orientationMath.update(accel.ax, accel.ay);
    Orientation orientation = settings::display::fromLvglDisplayRotation(rotation);
    if (orientation == cachedDisplaySettings.orientation) {
        lvgl_unlock();
        return;
    }

    lv_display_set_rotation(lv_display_get_default(), rotation);
    lvgl_unlock();

    cachedDisplaySettings.orientation = orientation;
    const error_t error = file_ops_queue([](void* context) {
        settings::display::saveOrientation(static_cast<Orientation>(reinterpret_cast<uintptr_t>(context)));
    }, reinterpret_cast<void*>(static_cast<uintptr_t>(orientation)), nullptr);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue saving the orientation: %s", error_to_string(error));
    }
}

bool AutoRotateService::onStart(ServiceContext& service) {
    cachedDisplaySettings = settings::display::loadOrGetDefault();
    if (lvgl_try_lock(100)) {
        orientationMath.reset(settings::display::toLvglDisplayRotation(cachedDisplaySettings.orientation));
        lvgl_unlock();
    } else {
        // Lock failed - defer the sync to tick()'s reload path instead of a mismatched baseline.
        settingsReloadRequested.store(true, std::memory_order_release);
    }

    timer = std::make_unique<WorkerTimer>(millis_to_ticks(TICK_INTERVAL_MS), [this]{ this->tick(); });
    timer->start();
    return true;
}

void AutoRotateService::onStop(ServiceContext& service) {
    if (timer) {
        timer->stop();
        timer = nullptr;
    }
}

void AutoRotateService::reloadSettings() {
    settingsReloadRequested.store(true, std::memory_order_release);
}

std::shared_ptr<AutoRotateService> findService() {
    return std::static_pointer_cast<AutoRotateService>(
        findServiceById("tactility.autorotate")
    );
}

extern const ServiceManifest manifest = {
    .id = "tactility.autorotate",
    .createService = create<AutoRotateService>
};

} // namespace tt::service::autorotate
