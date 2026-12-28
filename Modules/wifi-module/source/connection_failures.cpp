// SPDX-License-Identifier: Apache-2.0
#include <wifi/private/connection_failures.h>

#include <tactility/time.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr size_t ENTRY_LIMIT = 16;
constexpr uint32_t EXPIRY_MS = 60 * 60 * 1000;

constexpr uint32_t RETRY_DELAY_MS = 10 * 1000;
constexpr uint32_t RETRY_DELAY_LIMIT_MS = 5 * 60 * 1000;
constexpr uint32_t CREDENTIALS_DELAY_MS = 60 * 1000;
constexpr uint32_t CREDENTIALS_DELAY_LIMIT_MS = 10 * 60 * 1000;

uint32_t get_delay_ms(WifiStationConnectionError error, uint32_t failure_count) {
    const bool wrong_credentials = error == WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS;
    // The first failure can be a coincidence, e.g. when the access point is starting
    if (!wrong_credentials && failure_count == 1) {
        return 0;
    }
    uint32_t delay = wrong_credentials ? CREDENTIALS_DELAY_MS : RETRY_DELAY_MS;
    const uint32_t limit = wrong_credentials ? CREDENTIALS_DELAY_LIMIT_MS : RETRY_DELAY_LIMIT_MS;
    for (uint32_t i = wrong_credentials ? 1 : 2; i < failure_count && delay < limit; i++) {
        delay *= 2;
    }
    return ::std::min(delay, limit);
}

} // namespace

void ConnectionFailures::removeExpired(TickType_t now) {
    ::std::erase_if(entries, [now](const Entry& entry) { return now - entry.time >= millis_to_ticks(EXPIRY_MS); });
}

void ConnectionFailures::add(const char* ssid, WifiStationConnectionError error, TickType_t now) {
    removeExpired(now);
    Entry entry {};
    strncpy(entry.ssid, ssid, sizeof(entry.ssid) - 1);
    entry.count = static_cast<uint8_t>(::std::min<size_t>(getCount(ssid, now) + 1, UINT8_MAX));
    entry.time = now;
    entry.delay = millis_to_ticks(get_delay_ms(error, entry.count));

    // The oldest failure is the first one
    remove(ssid);
    if (entries.size() == ENTRY_LIMIT) {
        entries.erase(entries.begin());
    }
    entries.push_back(entry);
}

void ConnectionFailures::remove(const char* ssid) {
    ::std::erase_if(entries, [ssid](const Entry& entry) { return strcmp(entry.ssid, ssid) == 0; });
}

size_t ConnectionFailures::getCount(const char* ssid, TickType_t now) {
    removeExpired(now);
    for (const auto& entry : entries) {
        if (strcmp(entry.ssid, ssid) == 0) {
            return entry.count;
        }
    }
    return 0;
}

bool ConnectionFailures::canConnect(const char* ssid, TickType_t now) {
    removeExpired(now);
    for (const auto& entry : entries) {
        if (strcmp(entry.ssid, ssid) == 0) {
            return now - entry.time >= entry.delay;
        }
    }
    return true;
}
