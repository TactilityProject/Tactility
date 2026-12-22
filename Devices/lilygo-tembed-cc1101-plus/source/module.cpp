#include <tactility/error.h>
#include <tactility/event.h>
#include <tactility/log.h>
#include <tactility/module.h>
#include <tactility/device.h>
#include <tactility/drivers/led_strip.h>
#include <tactility/system_event.h>
#include <Tactility/settings/LedStripSettings.h>

constexpr auto* TAG = "tembed-cc1101-plus";

extern "C" {

static EventSubscription* boot_completed_subscription = nullptr;

static void on_boot_completed(const void*, const void*, size_t, void*) {
    Device* device = nullptr;
    if (device_get_first_by_type(&LED_STRIP_TYPE, &device) != ERROR_NONE) {
        LOG_W(TAG, "No LED strip found during boot restore");
        return;
    }

    const auto settings = tt::settings::ledstrip::loadOrGetDefault(device->name);
    const error_t result = tt::settings::ledstrip::apply(device, settings);
    if (result != ERROR_NONE) {
        LOG_E(TAG, "Failed to restore LED strip %s: %d", device->name, result);
    } else {
        LOG_I(TAG, "Restored LED strip %s", device->name);
    }
    device_put(device);
}

static error_t start() {
    return event_subscribe_callback(system_event_channel(KERNEL_EVENT_BOOT_COMPLETED), nullptr, on_boot_completed, nullptr, &boot_completed_subscription);
}

static error_t stop() {
    return event_unsubscribe(boot_completed_subscription);
}

Module lilygo_tembed_cc1101_plus_module = {
    .name = "lilygo-tembed-cc1101-plus",
    .start = start,
    .stop = stop,
    .drivers = nullptr,
    .symbols = nullptr,
    .internal = nullptr
};

}
