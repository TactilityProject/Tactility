#include <tactility/properties_file.h>
#include <Tactility/file/PropertiesFile.h>
#include <Tactility/settings/BootSettings.h>

#include <Tactility/DeprecatedPaths.h>
#include <tactility/string/Format.hpp>
#include <string>

namespace tt::settings {

constexpr auto* PROPERTIES_FILE_FORMAT = "%s/settings/boot.properties";
constexpr auto* PROPERTIES_KEY_LAUNCHER_APP_ID = "launcherAppId";
constexpr auto* PROPERTIES_KEY_AUTO_START_APP_ID = "autoStartAppId";

static std::string getPropertiesFilePath() {
    return tt::string::format(PROPERTIES_FILE_FORMAT, getDataPath().c_str());
}

bool loadBootSettings(BootSettings& properties) {
    const std::string path = getPropertiesFilePath();
    if (!properties_file_exists(path.c_str())) {
        return false;
    }

    if (!file::loadPropertiesFile(path, [&properties](auto& key, auto& value) {
        if (key == PROPERTIES_KEY_AUTO_START_APP_ID) {
            properties.autoStartAppId = value;
        } else if (key == PROPERTIES_KEY_LAUNCHER_APP_ID) {
            properties.launcherAppId = value;
        }
    })) {
        return false;
    }

    return true;
}

}
