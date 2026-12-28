#include <Tactility/network/NtpPrivate.h>

#include <tactility/kernel_worker.h>
#include <tactility/log.h>
#include <tactility/system_time.h>

#ifdef ESP_PLATFORM
#include <esp_netif_sntp.h>
#include <esp_sntp.h>
#include <sys/time.h>
#endif

namespace tt::network::ntp {

#ifdef ESP_PLATFORM

constexpr auto* TAG = "NTP";

static void publishTime(void* /*context*/) {
    // SNTP has set the clock already
    timeval now {};
    gettimeofday(&now, nullptr);
    const error_t error = system_time_set(static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to set the system time: %s", error_to_string(error));
    }
}

// Runs on the task of the network stack, on every sync. Listeners for the new time can use slow devices such as an RTC.
static void onTimeSynced(timeval* tv) {
    LOG_I(TAG, "Time synced (%ld)", (long)tv->tv_sec);
    if (kernel_worker_queue(publishTime, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue the time change");
    }
}

void init() {
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("time.cloudflare.com");
    config.sync_cb = onTimeSynced;
    esp_netif_sntp_init(&config);
}

#else

void init() {}

#endif

}
