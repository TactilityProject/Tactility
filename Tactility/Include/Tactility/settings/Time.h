#pragma once

#include <string>

namespace tt::settings {

/**
 * Set the timezone. It's saved with its code from timezones.csv, which is looked up again at boot after a firmware
 * update changed the tzdata version of timezones.csv.
 * @param[in] name the name from timezones.csv, e.g. "Europe/Amsterdam"
 */
void setTimeZone(const std::string& name);

/**
 * Get the name of the timezone, or an empty string when none is set
 */
std::string getTimeZoneName();

/** @return true when a timezone has been explicitly set (as opposed to the default) */
bool hasTimeZone();

/**
 * Get the saved code of the timezone, or an empty string when none is set
 */
std::string getTimeZoneCode();

/** @return true when clocks should be shown as a 24 hours one instead of 12 hours */
bool isTimeFormat24Hour();

/** Set whether clocks should be shown as a 24 hours instead of 12 hours
 * @param[in] show24Hour
 */
void setTimeFormat24Hour(bool show24Hour);

/** @return true when the clock should be set from GPS once after boot. */
bool isGpsTimeSyncAtBoot();

void setGpsTimeSyncAtBoot(bool enabled);

}
