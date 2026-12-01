#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace tt::settings {

/** Called for each time zone, @return false to stop */
using TimeZoneVisitor = std::function<bool(const std::string& name, const std::string& code)>;

/**
 * Parses a line of timezones.csv like "Europe/Amsterdam","CET-1CEST,M3.5.0,M10.5.0/3"
 * @param[in] line the line, with or without its line ending
 * @return false when the line isn't an entry
 */
bool parseTimeZoneEntry(std::string_view line, std::string& outName, std::string& outCode);

/** @return the tzdata version from the first line of @a csv, which looks like "# version 2026e", or an empty string */
std::string getTimeZoneDatabaseVersion(std::string_view csv);

/** @return the tzdata version of the timezones.csv of the firmware */
std::string getTimeZoneDatabaseVersion();

/** Calls @a visitor for each time zone of @a csv, which has the format of timezones.csv, until it returns false */
void forEachTimeZone(std::string_view csv, const TimeZoneVisitor& visitor);

/** Calls @a visitor for each time zone of the timezones.csv of the firmware until it returns false */
void forEachTimeZone(const TimeZoneVisitor& visitor);

/** @return true when the time zone with @a name is in timezones.csv, and sets @a outCode to its code */
bool findTimeZoneCode(const std::string& name, std::string& outCode);

}
