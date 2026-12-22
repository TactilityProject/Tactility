#include <Tactility/settings/LastKnownTime.h>

#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <tactility/paths.h>
#include <tactility/preferences.h>
#include <tactility/event.h>
#include <tactility/system_event.h>
#include <tactility/system_time.h>

#include <ctime>
#include <string>
#include <sys/time.h>

namespace tt::settings {

#ifdef ESP_PLATFORM

constexpr auto* TAG = "LastKnownTime";
constexpr auto* SYNC_TIME_KEY = "syncTime";

static bool getPreferencesPath(std::string& outPath) {
    char root[128];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    outPath = std::string(root) + "/settings/ntp.properties";
    return true;
}

static void storeLastKnownTime(void* /*context*/) {
    const time_t now = ::time(nullptr);

    std::string path;
    if (!getPreferencesPath(path)) {
        return;
    }
    Preferences* preferences = preferences_open(path.c_str());
    if (preferences == nullptr) {
        return;
    }
    preferences_put_int64(preferences, SYNC_TIME_KEY, now);
    preferences_close(preferences);
    LOG_I(TAG, "Stored time %ld", static_cast<long>(now));
}

static void restoreLastKnownTime() {
    std::string path;
    if (!getPreferencesPath(path)) {
        return;
    }
    Preferences* preferences = preferences_open(path.c_str());
    if (preferences == nullptr) {
        return;
    }
    int64_t storedTime = 0;
    if (preferences_opt_int64(preferences, SYNC_TIME_KEY, &storedTime) && storedTime > ::time(nullptr)) {
        LOG_I(TAG, "Restoring last known time to %ld", static_cast<long>(storedTime));
        const timeval time = { .tv_sec = static_cast<time_t>(storedTime), .tv_usec = 0 };
        settimeofday(&time, nullptr);
    }
    preferences_close(preferences);
}

// Runs on the thread that emitted the event, which may be the LVGL thread
static void onTimeChanged(const void*, const void*, size_t, void*) {
    // An RTC can be behind the stored time, which must not be replaced by it
    if (!system_time_is_synced()) {
        return;
    }
    if (file_ops_queue(storeLastKnownTime, nullptr, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue storing the time");
    }
}

void initLastKnownTime() {
    restoreLastKnownTime();
    // Never removed
    static EventSubscription* subscription = nullptr;
    if (event_subscribe_callback(system_event_channel(KERNEL_EVENT_TIME_CHANGED), nullptr, onTimeChanged, nullptr, &subscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to listen for time changes");
    }
}

#else

// The clock of the simulator is the clock of the host
void initLastKnownTime() {}

#endif

}
