#include "doctest.h"

#include <Tactility/lvgl/FontFiles.h>

#include <cstring>
#include <string>

using namespace tt;

TEST_CASE("The system TTFs are remote assets that are named by their content") {
    for (const char* path : { lvgl::SYSTEM_FONT_TEXT, lvgl::SYSTEM_FONT_MONO, lvgl::SYSTEM_FONT_EMOJI, lvgl::SYSTEM_FONT_ICONS }) {
        CAPTURE(path);
        const RemoteAsset* asset = lvgl::findSystemFontFile(path);
        REQUIRE(asset != nullptr);
        CHECK_GT(asset->size, 0u);
        char crc[16];
        snprintf(crc, sizeof(crc), "-%08x.ttf", static_cast<unsigned>(asset->crc32));
        const std::string name = asset->remote_name;
        REQUIRE_GT(name.size(), strlen(crc));
        CHECK_EQ(name.substr(name.size() - strlen(crc)), crc);
    }
}

TEST_CASE("The system font files are the remote assets in the fonts folder") {
    CHECK_EQ(lvgl::getSystemFontFileCount(), 4u);
    for (size_t i = 0; i < lvgl::getSystemFontFileCount(); i++) {
        CHECK_EQ(std::string(lvgl::getSystemFontFile(i).path).rfind("fonts/", 0), 0u);
    }
    CHECK(lvgl::findSystemFontFile("fonts/Missing.ttf") == nullptr);
}

TEST_CASE("A downloaded system font is stored under its remote name") {
    const RemoteAsset* asset = lvgl::findSystemFontFile(lvgl::SYSTEM_FONT_TEXT);
    REQUIRE(asset != nullptr);
    const auto path = lvgl::getSystemFontFilePath(*asset);
    CHECK_NE(path.find("/system/fonts/"), std::string::npos);
    CHECK_EQ(path.substr(path.size() - strlen(asset->remote_name)), asset->remote_name);
}
