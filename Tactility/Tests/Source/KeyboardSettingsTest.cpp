#include "doctest.h"

#include <Tactility/DeprecatedPaths.h>
#include <Tactility/file/File.h>
#include <Tactility/settings/KeyboardSettings.h>

using namespace tt;
using namespace tt::settings::keyboard;

TEST_CASE("keyboard settings are saved and loaded") {
    const KeyboardSettings settings { .backlightEnabled = false, .backlightBrightness = 255, .backlightTimeoutEnabled = false, .backlightTimeoutMs = UINT32_MAX };
    REQUIRE(save(settings));
    KeyboardSettings loaded;
    REQUIRE(load(loaded));
    CHECK_FALSE(loaded.backlightEnabled);
    CHECK_EQ(loaded.backlightBrightness, 255);
    CHECK_FALSE(loaded.backlightTimeoutEnabled);
    CHECK_EQ(loaded.backlightTimeoutMs, UINT32_MAX);
}

TEST_CASE("invalid numbers in the keyboard settings give the defaults") {
    REQUIRE(save(getDefault()));
    const std::string path = getDataPath() + "/settings/keyboard.properties";
    for (const char* value : { "", "abc", "-1", "12x", "99999999999" }) {
        CAPTURE(value);
        REQUIRE(file::writeString(path, std::string("backlightBrightness=") + value + "\nbacklightTimeoutMs=" + value + "\n"));
        KeyboardSettings loaded;
        REQUIRE(load(loaded));
        CHECK_EQ(loaded.backlightBrightness, 127);
        CHECK_EQ(loaded.backlightTimeoutMs, 60000);
    }
    REQUIRE(file::writeString(path, "backlightBrightness=256\n"));
    KeyboardSettings loaded;
    REQUIRE(load(loaded));
    CHECK_EQ(loaded.backlightBrightness, 127);
    REQUIRE(save(getDefault()));
}
