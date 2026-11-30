#include <Tactility/settings/TimeZones.h>

#include <generated_assets.h>

namespace tt::settings {

bool parseTimeZoneEntry(std::string_view line, std::string& outName, std::string& outCode) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    // "name","code"
    constexpr std::string_view SEPARATOR = "\",\"";
    if (line.size() < 2 + SEPARATOR.size() || line.front() != '"' || line.back() != '"') {
        return false;
    }
    const std::string_view content = line.substr(1, line.size() - 2);
    const size_t separator = content.find(SEPARATOR);
    if (separator == std::string_view::npos || separator == 0 || separator + SEPARATOR.size() == content.size()) {
        return false;
    }
    outName = content.substr(0, separator);
    outCode = content.substr(separator + SEPARATOR.size());
    return true;
}

static std::string_view getFirmwareCsv() {
    return { reinterpret_cast<const char*>(asset_timezones_csv), asset_timezones_csv_size };
}

std::string getTimeZoneDatabaseVersion(std::string_view csv) {
    constexpr std::string_view PREFIX = "# version ";
    if (!csv.starts_with(PREFIX)) {
        return {};
    }
    std::string_view line = csv.substr(PREFIX.size(), csv.find('\n') - PREFIX.size());
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    return std::string(line);
}

std::string getTimeZoneDatabaseVersion() {
    return getTimeZoneDatabaseVersion(getFirmwareCsv());
}

void forEachTimeZone(std::string_view csv, const TimeZoneVisitor& visitor) {
    std::string name;
    std::string code;
    size_t start = 0;
    while (start < csv.size()) {
        size_t end = csv.find('\n', start);
        end = end == std::string_view::npos ? csv.size() : end + 1;
        if (parseTimeZoneEntry(csv.substr(start, end - start), name, code) && !visitor(name, code)) {
            break;
        }
        start = end;
    }
}

void forEachTimeZone(const TimeZoneVisitor& visitor) {
    forEachTimeZone(getFirmwareCsv(), visitor);
}

bool findTimeZoneCode(const std::string& name, std::string& outCode) {
    bool found = false;
    forEachTimeZone([&name, &outCode, &found](const std::string& entryName, const std::string& entryCode) {
        if (entryName == name) {
            outCode = entryCode;
            found = true;
        }
        return !found;
    });
    return found;
}

}
