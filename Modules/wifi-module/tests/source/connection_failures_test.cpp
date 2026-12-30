#include "doctest.h"

#include <wifi/private/connection_failures.h>

#include <tactility/time.h>

#include <string>

static TickType_t seconds(uint32_t value) {
    return millis_to_ticks(value * 1000);
}

TEST_CASE("the first failure allows a retry, and the delay grows with the next ones") {
    ConnectionFailures failures;
    CHECK(failures.canConnect("a", 0));
    CHECK_EQ(failures.getCount("a", 0), 0);

    TickType_t now = 100;
    failures.add("a", WIFI_STATION_CONNECTION_ERROR_TIMEOUT, now);
    CHECK_EQ(failures.getCount("a", now), 1);
    CHECK(failures.canConnect("a", now));

    for (const uint32_t delay : { 10, 20, 40, 80, 160, 300, 300 }) {
        failures.add("a", WIFI_STATION_CONNECTION_ERROR_TARGET_NOT_FOUND, now);
        CHECK_FALSE(failures.canConnect("a", now + seconds(delay) - 1));
        CHECK(failures.canConnect("a", now + seconds(delay)));
        now += seconds(delay);
    }
    CHECK(failures.canConnect("b", now));
}

TEST_CASE("wrong credentials are delayed right away") {
    ConnectionFailures failures;
    TickType_t now = 0;
    for (const uint32_t delay : { 60, 120, 240, 480, 600, 600 }) {
        failures.add("a", WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS, now);
        CHECK_FALSE(failures.canConnect("a", now + seconds(delay) - 1));
        CHECK(failures.canConnect("a", now + seconds(delay)));
        now += seconds(delay);
    }
}

TEST_CASE("failures are forgotten after a success, an hour or a clear") {
    ConnectionFailures failures;
    failures.add("a", WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS, 0);
    failures.add("b", WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS, 0);
    failures.remove("a");
    CHECK(failures.canConnect("a", 0));
    CHECK_EQ(failures.getCount("b", 0), 1);
    CHECK_EQ(failures.getCount("b", seconds(3600)), 0);
    failures.add("b", WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS, seconds(3600));
    CHECK_EQ(failures.getCount("b", seconds(3600)), 1);
    failures.clear();
    CHECK(failures.canConnect("b", seconds(3600)));
}

TEST_CASE("the time can overflow") {
    ConnectionFailures failures;
    const TickType_t now = portMAX_DELAY - 10;
    failures.add("a", WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS, now);
    CHECK_FALSE(failures.canConnect("a", now + seconds(59)));
    CHECK(failures.canConnect("a", now + seconds(60)));
}

TEST_CASE("the oldest failure makes place for a new one") {
    ConnectionFailures failures;
    for (int i = 0; i < 17; i++) {
        failures.add(std::to_string(i).c_str(), WIFI_STATION_CONNECTION_ERROR_TIMEOUT, i);
    }
    CHECK_EQ(failures.getCount("0", 17), 0);
    CHECK_EQ(failures.getCount("1", 17), 1);
    CHECK_EQ(failures.getCount("16", 17), 1);
}
