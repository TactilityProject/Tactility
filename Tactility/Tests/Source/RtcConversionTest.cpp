#include "doctest.h"

#include <Tactility/service/rtctime/RtcConversion.h>

#include <cstdlib>
#include <string>

using namespace tt::service::rtctime;

TEST_CASE("the RTC holds UTC in every time zone") {
    const char* previous = getenv("TZ");
    const std::string saved = previous != nullptr ? previous : "";
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();

    // 2024-10-27 00:30:00 and 01:30:00 UTC are both 02:30 in this time zone
    const RtcDateTime summer = toRtcDateTime(1729989000);
    CHECK_EQ(summer.year, 2024);
    CHECK_EQ(summer.month, 10);
    CHECK_EQ(summer.day, 27);
    CHECK_EQ(summer.hour, 0);
    CHECK_EQ(summer.minute, 30);
    CHECK_EQ(summer.second, 0);
    CHECK_EQ(toTimestamp(summer), 1729989000);
    CHECK_EQ(toTimestamp(toRtcDateTime(1729992600)), 1729992600);

    if (previous != nullptr) {
        setenv("TZ", saved.c_str(), 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
}

TEST_CASE("RTC dates convert to timestamps and back") {
    const RtcDateTime leapDay = { .year = 2024, .month = 2, .day = 29, .hour = 23, .minute = 59, .second = 59 };
    CHECK_EQ(toTimestamp(leapDay), 1709251199);
    CHECK_EQ(toTimestamp(toRtcDateTime(1709251199)), 1709251199);
    CHECK_EQ(toTimestamp(toRtcDateTime(1709251200)), 1709251200);
    CHECK_EQ(toRtcDateTime(1709251200).month, 3);
}
