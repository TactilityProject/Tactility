#include "doctest.h"

#include <Tactility/settings/TerminalSettings.h>

using namespace tt::settings::terminal;

TEST_CASE("terminal settings are saved and loaded") {
    const uint32_t revision = getRevision();

    TerminalSettings settings = getDefault();
    settings.fontSize = 18;
    settings.foreground = 0x07E0;
    settings.background = 0x0010;
    settings.cursorStyle = CursorStyle::Underline;
    settings.cursorBlink = false;
    settings.scrollbackLines = 2000;
    REQUIRE(save(settings));
    CHECK_NE(getRevision(), revision);
    CHECK_EQ(get().fontSize, 18);

    TerminalSettings loaded;
    REQUIRE(load(loaded));
    CHECK_EQ(loaded.fontSize, 18);
    CHECK_EQ(loaded.foreground, 0x07E0);
    CHECK_EQ(loaded.background, 0x0010);
    CHECK(loaded.cursorStyle == CursorStyle::Underline);
    CHECK_FALSE(loaded.cursorBlink);
    CHECK_EQ(loaded.scrollbackLines, 2000);

    REQUIRE(save(getDefault()));
}
