#include "doctest.h"

#include <Tactility/CdnFile.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/settings/Language.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace tt;

TEST_CASE("parseLanguagePackGlyphs reads the number of characters") {
    CHECK_EQ(i18n::parseLanguagePackGlyphs("glyphs=3681\n"), 3681u);
    CHECK_EQ(i18n::parseLanguagePackGlyphs("# comment\r\nglyphs=12\r\n"), 12u);
    CHECK_EQ(i18n::parseLanguagePackGlyphs("glyphs=many\n"), 0u);
    CHECK_EQ(i18n::parseLanguagePackGlyphs(""), 0u);
}

TEST_CASE("parseLanguagePackDownload reads the size and the CRC32") {
    i18n::LanguagePackDownload download;
    REQUIRE(i18n::parseLanguagePackDownload(R"({ "size": 71680, "crc32": "21c44b86" })", download));
    CHECK_EQ(download.size, 71680u);
    CHECK_EQ(download.crc32, 0x21c44b86u);
    CHECK_FALSE(i18n::parseLanguagePackDownload(R"({ "size": 10 })", download));
    CHECK_FALSE(i18n::parseLanguagePackDownload(R"({ "size": 0.5, "crc32": "21c44b86" })", download));
    CHECK_FALSE(i18n::parseLanguagePackDownload(R"({ "size": 0, "crc32": "21c44b86" })", download));
    CHECK_FALSE(i18n::parseLanguagePackDownload(R"({ "size": 4294967296, "crc32": "21c44b86" })", download));
    CHECK_FALSE(i18n::parseLanguagePackDownload(R"({ "size": -1, "crc32": "21c44b86" })", download));
    CHECK_FALSE(i18n::parseLanguagePackDownload("not json", download));
}

TEST_CASE("isLanguagePackFor checks the locale and the pack id") {
    const std::string properties = "locale=nl-NL\npack_id=83ad40d7\n";
    CHECK(i18n::isLanguagePackFor(properties, "nl-NL", 0x83ad40d7));
    CHECK_FALSE(i18n::isLanguagePackFor(properties, "de-DE", 0x83ad40d7));
    CHECK_FALSE(i18n::isLanguagePackFor(properties, "nl-NL", 0x12345678));
    CHECK_FALSE(i18n::isLanguagePackFor("locale=nl-NL\n", "nl-NL", 0));
}

#ifdef TT_LANGUAGE_PACKS
TEST_CASE("The firmware knows the font of a pack and its Setup fonts") {
    i18n::LanguagePackInfo info;
    REQUIRE(i18n::getLanguagePackInfo("zh-CN", info));
    CHECK_EQ(info.font, "NotoSansSC.ttf");
    CHECK_GT(info.glyphs, 3500u);
    CHECK_NE(info.setupVersion, 0u);
    CHECK_NE(info.packId, 0u);
    CHECK_EQ(info.minFontSize, 14);
    // A pack without a font
    REQUIRE(i18n::getLanguagePackInfo("nl-NL", info));
    CHECK_FALSE(info.hasFont());
    CHECK_FALSE(i18n::getLanguagePackInfo("xx-XX", info));
}
#endif

TEST_CASE("updateCrc32 matches the IEEE CRC-32 and continues over chunks") {
    const auto* text = reinterpret_cast<const uint8_t*>("123456789");
    CHECK_EQ(cdn::updateCrc32(0, text, 9), 0xCBF43926u);
    CHECK_EQ(cdn::updateCrc32(cdn::updateCrc32(0, text, 4), text + 4, 5), 0xCBF43926u);
}

TEST_CASE("estimateLanguagePackFontCacheSize grows with the glyphs, the sizes and the bits per pixel") {
    const size_t base = i18n::estimateLanguagePackFontCacheSize(1000, { 14 }, 2);
    CHECK_GT(base, 1000u * 14 * 14 * 2 / 8);
    CHECK_GT(i18n::estimateLanguagePackFontCacheSize(2000, { 14 }, 2), base);
    CHECK_GT(i18n::estimateLanguagePackFontCacheSize(1000, { 14, 18 }, 2), base);
    CHECK_GT(i18n::estimateLanguagePackFontCacheSize(1000, { 14 }, 4), base);
}

TEST_CASE("Every language but English needs a language pack, and Chinese has a Latin name") {
    CHECK(settings::needsLanguagePack(settings::Language::zh_CN));
    CHECK(settings::needsLanguagePack(settings::Language::nl_NL));
    CHECK_FALSE(settings::needsLanguagePack(settings::Language::en_US));
    CHECK_FALSE(settings::needsLanguagePack(settings::Language::en_GB));
    CHECK_EQ(std::string(settings::getDisplayName(settings::Language::zh_CN, false)), "Chinese (Simplified)");
    CHECK_EQ(std::string(settings::getDisplayName(settings::Language::zh_CN, true)), "简体中文");
}

TEST_CASE("Languages are listed by name, then the ones the system fonts can't show by tag") {
    std::vector<settings::Language> languages;
    for (int i = 0; i < static_cast<int>(settings::Language::count); i++) {
        languages.push_back(static_cast<settings::Language>(i));
    }
    std::ranges::sort(languages, settings::isListedBefore);
    std::vector<std::string> tags;
    for (const auto language : languages) {
        tags.push_back(settings::toString(language));
    }
    const std::vector<std::string> expected = {
        "de-DE", "en-GB", "en-US", "es-ES", "fr-FR", "nl-NL", "pl-PL", "pt-BR", "tr-TR", "uk-UA", "ja-JP", "ko-KR", "zh-CN", "zh-TW"
    };
    CHECK_EQ(tags, expected);
}

TEST_CASE("parseLanguagePackMinFontSize reads the smallest size, 0 when it's missing or invalid") {
    CHECK_EQ(i18n::parseLanguagePackMinFontSize("min_font_size=14\n"), 14);
    CHECK_EQ(i18n::parseLanguagePackMinFontSize("font=a.ttf\n"), 0);
    CHECK_EQ(i18n::parseLanguagePackMinFontSize("min_font_size=1x\n"), 0);
}

TEST_CASE("getLanguageFontSizes raises the sizes to the smallest size and leaves out duplicates") {
    const uint16_t small = tt::lvgl::getTextFontSize(14, FONT_SIZE_SMALL);
    REQUIRE_LT(small, 14);
    CHECK_EQ(tt::lvgl::getLanguageFontSizes(14, 14, false), std::vector<uint16_t> { 14 });
    CHECK_EQ(tt::lvgl::getLanguageFontSizes(14, 0, false), std::vector<uint16_t> { small, 14 });
    CHECK_EQ(tt::lvgl::getLanguageFontSizes(14, 14, true).size(), 2u);
}

TEST_CASE("parseLanguagePackLargeFont is true unless it's turned off") {
    CHECK(i18n::parseLanguagePackLargeFont("glyphs=1\n"));
    CHECK(i18n::parseLanguagePackLargeFont("glyphs=1\nlarge_font=true\n"));
    CHECK_FALSE(i18n::parseLanguagePackLargeFont("glyphs=1\nlarge_font=false\n"));
}

#ifdef TT_LANGUAGE_PACKS
TEST_CASE("The Chinese packs have no large font") {
    i18n::LanguagePackInfo info;
    REQUIRE(i18n::getLanguagePackInfo("zh-TW", info));
    CHECK_FALSE(info.largeFont);
    CHECK_GT(info.glyphs, 5400u);
    CHECK_EQ(info.font, "NotoSansTC.ttf");
    REQUIRE(i18n::getLanguagePackInfo("zh-CN", info));
    CHECK_FALSE(info.largeFont);
}
#endif

#ifdef TT_LANGUAGE_PACKS
TEST_CASE("The Japanese and Korean packs have a font of their own and no large font") {
    i18n::LanguagePackInfo info;
    REQUIRE(i18n::getLanguagePackInfo("ja-JP", info));
    CHECK_EQ(info.font, "NotoSansJP.ttf");
    CHECK_GT(info.glyphs, 3000u);
    CHECK_FALSE(info.largeFont);
    CHECK_EQ(info.minFontSize, 14);
    REQUIRE(i18n::getLanguagePackInfo("ko-KR", info));
    CHECK_EQ(info.font, "NotoSansKR.ttf");
    CHECK_GT(info.glyphs, 2350u);
    CHECK_FALSE(info.largeFont);
}
#endif

TEST_CASE("Japanese and Korean tags resolve, also without a region") {
    settings::Language language = settings::Language::en_US;
    CHECK(settings::fromString("ja-JP", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::ja_JP));
    language = settings::Language::en_US;
    CHECK(settings::fromString("ja", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::ja_JP));
    CHECK(settings::fromString("ko-KR", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::ko_KR));
    language = settings::Language::en_US;
    CHECK(settings::fromString("ko", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::ko_KR));
    CHECK_EQ(settings::toString(settings::Language::ja_JP), "ja-JP");
    CHECK_EQ(settings::toString(settings::Language::ko_KR), "ko-KR");
}

TEST_CASE("Turkish tags resolve, also without a region") {
    settings::Language language = settings::Language::en_US;
    CHECK(settings::fromString("tr-TR", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::tr_TR));
    language = settings::Language::en_US;
    CHECK(settings::fromString("tr", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::tr_TR));
    CHECK_EQ(settings::toString(settings::Language::tr_TR), "tr-TR");
}

TEST_CASE("Ukrainian tags resolve, also without a region") {
    settings::Language language = settings::Language::en_US;
    CHECK(settings::fromString("uk-UA", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::uk_UA));
    language = settings::Language::en_US;
    CHECK(settings::fromString("uk", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::uk_UA));
    CHECK_EQ(settings::toString(settings::Language::uk_UA), "uk-UA");
}

TEST_CASE("Chinese tags resolve to their script") {
    settings::Language traditional = settings::Language::en_US;
    CHECK(settings::fromString("zh-TW", traditional));
    CHECK(static_cast<int>(traditional) == static_cast<int>(settings::Language::zh_TW));
    traditional = settings::Language::en_US;
    CHECK(settings::fromString("zh-HK", traditional));
    CHECK(static_cast<int>(traditional) == static_cast<int>(settings::Language::zh_TW));
}

TEST_CASE("Chinese tags resolve to Simplified Chinese, except Traditional ones") {
    settings::Language language = settings::Language::en_US;
    CHECK(settings::fromString("zh-CN", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::zh_CN));
    CHECK(settings::fromString("zh-Hans", language));
    CHECK(static_cast<int>(language) == static_cast<int>(settings::Language::zh_CN));
    language = settings::Language::en_US;
    CHECK_FALSE(settings::fromString("zh", language));
}
