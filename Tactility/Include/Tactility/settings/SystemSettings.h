#pragma once

#include "Language.h"

#include <functional>
#include <string>

namespace tt::settings {

struct SystemSettings {
    Language language = Language::en_US;
    bool timeFormat24h = true;
    std::string dateFormat = std::string("DD/MM/YYYY"); // MM/DD/YYYY, DD/MM/YYYY, YYYY-MM-DD, YYYY/MM/DD
};

/** @return false when the saved settings can't be read. Without saved settings, it succeeds with the defaults. */
bool loadSystemSettings(SystemSettings& properties);

bool saveSystemSettings(const SystemSettings& properties);

/**
 * Loads the settings, lets @a update change them and saves them, without another load or save in between.
 * @param[in] update changes the settings. @return false to not save them
 * @return true when they were saved
 */
bool updateSystemSettings(const std::function<bool(SystemSettings& properties)>& update);

}
