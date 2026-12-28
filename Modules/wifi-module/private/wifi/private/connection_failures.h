// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/wifi.h>
#include <tactility/freertos/freertos.h>
#include <tactility/std/vector.hpp>

#include <cstddef>
#include <cstdint>

/**
 * The access points that recently failed to connect, so auto-connect tries others first and waits longer after every failure.
 * It isn't thread-safe.
 */
class ConnectionFailures {

    struct Entry {
        char ssid[33];
        uint8_t count;
        TickType_t time;
        TickType_t delay;
    };

    tt::std::vector<Entry> entries;

    void removeExpired(TickType_t now);

public:

    /** Counts a failed attempt. The delay is the longest for wrong credentials, as a retry is unlikely to succeed. */
    void add(const char* ssid, WifiStationConnectionError error, TickType_t now);

    void remove(const char* ssid);

    void clear() { entries.clear(); }

    /** @return how many times in a row the access point failed, or 0 when that was long ago */
    size_t getCount(const char* ssid, TickType_t now);

    /** @return whether auto-connect can try the access point */
    bool canConnect(const char* ssid, TickType_t now);
};
