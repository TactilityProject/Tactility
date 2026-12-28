#pragma once

#include <tactility/drivers/rtc.h>

#include <chrono>
#include <ctime>

namespace tt::service::rtctime {

/** @param[in] dt a valid date and time in UTC */
inline time_t toTimestamp(const RtcDateTime& dt) {
    using namespace ::std::chrono;
    const sys_days days = year(dt.year) / month(dt.month) / day(dt.day);
    const seconds time = days.time_since_epoch() + hours(dt.hour) + minutes(dt.minute) + seconds(dt.second);
    return static_cast<time_t>(time.count());
}

/** @return the date and time in UTC */
inline RtcDateTime toRtcDateTime(time_t timestamp) {
    using namespace ::std::chrono;
    const sys_seconds time { seconds(timestamp) };
    const sys_days days = floor<::std::chrono::days>(time);
    const year_month_day date(days);
    const hh_mm_ss clock(time - days);
    return {
        .year = static_cast<uint16_t>(static_cast<int>(date.year())),
        .month = static_cast<uint8_t>(static_cast<unsigned>(date.month())),
        .day = static_cast<uint8_t>(static_cast<unsigned>(date.day())),
        .hour = static_cast<uint8_t>(clock.hours().count()),
        .minute = static_cast<uint8_t>(clock.minutes().count()),
        .second = static_cast<uint8_t>(clock.seconds().count())
    };
}

}
