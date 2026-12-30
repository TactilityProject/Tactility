#include "doctest.h"

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

#include <cstring>
#include <string>

namespace {

vterm_session_t* vterm = nullptr;

void write(const char* text) {
    vterm_write(vterm, 0, text, strlen(text));
}

uint32_t cell(int row, int col) {
    return vterm_get_direct_buffer(vterm)[row * VTERM_COLS + col].ch;
}

uint16_t attr(int row, int col) {
    return vterm_get_direct_buffer(vterm)[row * VTERM_COLS + col].attr;
}

std::string row(int index, int columns) {
    std::string result;
    for (int col = 0; col < columns; col++) {
        result += static_cast<char>(cell(index, col));
    }
    return result;
}

void cursor(int& col, int& row) {
    int visible = 0;
    vterm_get_cursor(vterm, 0, &col, &row, &visible);
}

struct Session {
    Session() {
        vterm = vterm_create();
        REQUIRE_NE(vterm, nullptr);
        vterm_set_size_override(vterm, 5, 10);
    }
    ~Session() {
        vterm_clear_size_override(vterm);
        vterm_destroy(vterm);
    }
};

std::string column0(int rows) {
    std::string result;
    for (int row = 0; row < rows; row++) {
        result += static_cast<char>(cell(row, 0));
    }
    return result;
}

} // namespace

TEST_CASE("vterm: a resize keeps the rows up to the cursor, and gives the others to the history") {
    Session session;
    static std::string history;
    history.clear();
    vterm_set_scroll_callback(vterm, [](void*) { history += static_cast<char>(cell(0, 0)); }, nullptr);
    write("1\r\n2\r\n3\r\n4\r\n5abc");

    vterm_resize(vterm, 3, 3);
    CHECK_EQ(column0(5), "345  ");
    CHECK_EQ(history, "12");
    int col = 0;
    int row_index = 0;
    cursor(col, row_index);
    CHECK_EQ(col, 2);
    CHECK_EQ(row_index, 2);

    // The hidden columns are there again, and the output continues at the new size
    vterm_resize(vterm, 5, 10);
    CHECK_EQ(row(2, 4), "5abc");
    write("\r\n6\r\n7\r\n8");
    CHECK_EQ(column0(5), "45678");
    CHECK_EQ(history, "123");
}

TEST_CASE("vterm: a resize while the alternate screen is shown keeps the cursor of the normal screen in view") {
    Session session;
    write("1\r\n2\r\n3\r\n4\r\n5");
    write("\x1B[?1049h\x1B[HA");
    vterm_resize(vterm, 3, 10);
    CHECK_EQ(column0(3), "A  ");
    write("\x1B[?1049l");
    CHECK_EQ(column0(3), "345");
    int col = 0;
    int row_index = 0;
    cursor(col, row_index);
    CHECK_EQ(row_index, 2);
}

TEST_CASE("vterm: a scroll region limits line feeds and inserted lines to its rows") {
    vterm = vterm_create();
    REQUIRE_NE(vterm, nullptr);
    vterm_set_size_override(vterm, 5, 10);

    write("\x1B[2J\x1B[H1\r\n2\r\n3\r\n4\r\n5");
    CHECK_EQ(column0(5), "12345");

    // Rows 2-4 (1-based) scroll, rows 1 and 5 stay put
    write("\x1B[2;4r");
    write("\x1B[4;1H\n");
    CHECK_EQ(column0(5), "134 5");

    write("\x1B[2;1H\x1B[L");
    CHECK_EQ(column0(5), "1 345");

    write("\x1B[2;1H\x1B[M");
    CHECK_EQ(column0(5), "134 5");

    // A full clear keeps the scroll region
    write("\x1B[2J\x1B[H1\r\n2\r\n3\r\n4\x1B[5;1H5");
    CHECK_EQ(column0(5), "12345");
    write("\x1B[4;1H\n");
    CHECK_EQ(column0(5), "134 5");

    // DECSTBM without parameters restores the whole screen as scroll region
    write("\x1B[r\x1B[5;1H\n");
    CHECK_EQ(column0(5), "34 5 ");

    vterm_clear_size_override(vterm);
    vterm_destroy(vterm);
}

TEST_CASE("vterm: an omitted scroll region top defaults to the first row") {
    vterm = vterm_create();
    REQUIRE_NE(vterm, nullptr);
    vterm_set_size_override(vterm, 5, 10);

    write("\x1B[2J\x1B[H1\r\n2\r\n3\r\n4\r\n5");
    write("\x1B[;4r\x1B[4;1H\n");
    CHECK_EQ(column0(5), "234 5");

    vterm_clear_size_override(vterm);
    vterm_destroy(vterm);
}

TEST_CASE("vterm: CHA moves the cursor to a column on the current row") {
    vterm = vterm_create();
    REQUIRE_NE(vterm, nullptr);
    vterm_set_size_override(vterm, 5, 10);

    write("\x1B[2J\x1B[3;2H\x1B[5G");
    int col = -1, row = -1, visible = 0;
    vterm_get_cursor(vterm, 0, &col, &row, &visible);
    CHECK_EQ(col, 4);
    CHECK_EQ(row, 2);

    vterm_clear_size_override(vterm);
    vterm_destroy(vterm);
}

TEST_CASE("vterm: UTF-8 is decoded into codepoints, also when split across writes") {
    // Characters outside the Basic Multilingual Plane are stored as U+FFFD
    Session session;
    write("\xC3\xA9\xE2\x94");
    write("\x80\xF0\x9F\x98\x80");
    CHECK_EQ(cell(0, 0), 0xE9u);
    CHECK_EQ(cell(0, 1), 0x2500u);
    CHECK_EQ(cell(0, 2), 0xFFFDu);
    int col = -1, row = -1;
    cursor(col, row);
    CHECK_EQ(col, 3);
}

TEST_CASE("vterm: invalid UTF-8 shows the replacement character") {
    Session session;
    // A lone continuation byte, an overlong encoding and a sequence cut short by ASCII
    write("\x80\xC0\xAF\xE2\x94x");
    CHECK_EQ(cell(0, 0), 0xFFFDu);
    CHECK_EQ(cell(0, 1), 0xFFFDu);
    CHECK_EQ(cell(0, 2), 0xFFFDu);
    CHECK_EQ(cell(0, 3), 0xFFFDu);
    CHECK_EQ(cell(0, 4), static_cast<uint32_t>('x'));
}

TEST_CASE("vterm: a non-ASCII character in the last column wraps like ASCII") {
    Session session;
    write("123456789\xC3\xA9\xC3\xA9");
    CHECK_EQ(cell(0, 9), 0xE9u);
    CHECK_EQ(cell(1, 0), 0xE9u);
}

TEST_CASE("vterm: OSC and DCS strings are not printed") {
    Session session;
    write("a\x1B]0;title\x07" "b\x1B]2;other\x1B\\c\x1BPq#0\x1B\\d");
    CHECK_EQ(row(0, 5), "abcd ");
}

TEST_CASE("vterm: charset designations and keypad modes are not printed") {
    Session session;
    write("\x1B(Ba\x1B)0b\x1B=c\x1B>d");
    CHECK_EQ(row(0, 5), "abcd ");
}

TEST_CASE("vterm: a control sequence ends at any final byte") {
    Session session;
    write("abc\x1B[H\x1B[@x\x1B[2~y");
    // ICH inserted a blank, then x replaced it. CSI 2 ~ is unknown and is consumed, so y replaces a.
    CHECK_EQ(row(0, 6), "xybc  ");
}

TEST_CASE("vterm: unsupported sequences with private prefixes or colons don't hang or print") {
    Session session;
    write("\x1B[>4;1m\x1B[38:2::1:2:3ma\x1B[2 qb");
    CHECK_EQ(row(0, 3), "ab ");
}

TEST_CASE("vterm: reverse video swaps the colours of printed characters") {
    Session session;
    write("\x1B[31;44m\x1B[7ma\x1B[27mb");
    CHECK_EQ(attr(0, 0), VTERM_ATTR(VTERM_BLUE, VTERM_RED));
    CHECK_EQ(attr(0, 1), VTERM_ATTR(VTERM_RED, VTERM_BLUE));
}

TEST_CASE("vterm: bold set by an earlier sequence brightens a colour") {
    Session session;
    write("\x1B[1m\x1B[31ma");
    CHECK_EQ(attr(0, 0), VTERM_ATTR(VTERM_RED | VTERM_BRIGHT, VTERM_BLACK));
}

TEST_CASE("vterm: ICH and DCH shift the rest of the row") {
    Session session;
    write("abcdefghij\x1B[1;3H\x1B[2@");
    CHECK_EQ(row(0, 10), "ab  cdefgh");
    write("\x1B[1;2H\x1B[3P");
    CHECK_EQ(row(0, 10), "acdefgh   ");
}

TEST_CASE("vterm: VPA moves to a row and REP repeats the last character") {
    Session session;
    write("\x1B[1;3H\x1B[4d=\x1B[3b");
    CHECK_EQ(row(3, 6), "  ====");
}

TEST_CASE("vterm: SU and SD scroll without moving the cursor") {
    Session session;
    write("1\r\n2\r\n3\r\n4\r\n5\x1B[3;2H\x1B[2S");
    CHECK_EQ(column0(5), "345  ");
    int col = -1, row = -1;
    cursor(col, row);
    CHECK_EQ(row, 2);
    CHECK_EQ(col, 1);
    write("\x1B[T");
    CHECK_EQ(column0(5), " 345 ");
}

TEST_CASE("vterm: DECSC and DECRC save and restore the cursor and colours") {
    Session session;
    write("\x1B[2;3H\x1B[32m\x1B" "7\x1B[5;5H\x1B[0m\x1B" "8a");
    CHECK_EQ(cell(1, 2), static_cast<uint32_t>('a'));
    CHECK_EQ(attr(1, 2), VTERM_ATTR(VTERM_GREEN, VTERM_BLACK));
    write("\x1B[4;4H\x1B[s\x1B[H\x1B[ub");
    CHECK_EQ(cell(3, 3), static_cast<uint32_t>('b'));
}

TEST_CASE("vterm: the alternate screen keeps the normal screen and cursor") {
    Session session;
    write("normal\x1B[2;2H\x1B[?1049h");
    CHECK_EQ(row(0, 6), "      ");
    write("\x1B[Halt");
    CHECK_EQ(row(0, 6), "alt   ");
    write("\x1B[?1049lx");
    CHECK_EQ(row(0, 6), "normal");
    CHECK_EQ(cell(1, 1), static_cast<uint32_t>('x'));
}

TEST_CASE("vterm: without autowrap, the last column is overwritten") {
    Session session;
    write("\x1B[?7l1234567890ab");
    CHECK_EQ(row(0, 10), "123456789b");
    CHECK_EQ(cell(1, 0), static_cast<uint32_t>(' '));
}

TEST_CASE("vterm: ED 2 clears the screen without moving the cursor") {
    Session session;
    write("abc\x1B[2J");
    CHECK_EQ(row(0, 3), "   ");
    int col = -1, row = -1;
    cursor(col, row);
    CHECK_EQ(col, 3);
}

TEST_CASE("vterm: backspace moves left without erasing") {
    Session session;
    write("abc\b\bX");
    CHECK_EQ(row(0, 3), "aXc");
}

TEST_CASE("vterm: 256 colour indices are kept") {
    Session session;
    write("\x1B[38;5;208;48;5;17ma\x1B[38:5:240mb");
    CHECK_EQ(attr(0, 0), VTERM_ATTR(208, 17));
    CHECK_EQ(attr(0, 1), VTERM_ATTR(240, 17));
}

TEST_CASE("vterm: truecolor is mapped to the closest of the 256 colours") {
    Session session;
    // Pure red is cube index 196, a mid grey is on the grey ramp
    write("\x1B[38;2;255;0;0;48;2;128;128;128ma");
    CHECK_EQ(attr(0, 0), VTERM_ATTR(196, 244));
    // The colon forms, with and without a colour space
    write("\x1B[38:2::0:0:255mb\x1B[38:2:0:255:0mc");
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 1)), 21);
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 2)), 46);
}

TEST_CASE("vterm: bold doesn't change a 256 colour foreground") {
    Session session;
    write("\x1B[38;5;100m\x1B[1ma");
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 0)), 100);
}

TEST_CASE("vterm: the palette has the xterm cube and greys") {
    Session session;
    CHECK_EQ(vterm_palette_colour(vterm, 196), 0xF800);
    CHECK_EQ(vterm_palette_colour(vterm, 231), 0xFFFF);
    CHECK_EQ(vterm_palette_colour(vterm, 232), 0x0841);
    CHECK_EQ(vterm_palette_colour(vterm, VTERM_RED), vterm_get_palette(vterm)[VTERM_RED]);
}

namespace {

std::string input() {
    std::string result;
    int c;
    while ((c = vterm_getchar(vterm, 0, 0)) >= 0) {
        result += static_cast<char>(c);
    }
    return result;
}

} // namespace

TEST_CASE("vterm: the DEC line drawing set draws box characters") {
    Session session;
    write("\x1B(0lqk\x1B(Bq");
    CHECK_EQ(cell(0, 0), 0x250Cu);
    CHECK_EQ(cell(0, 1), 0x2500u);
    CHECK_EQ(cell(0, 2), 0x2510u);
    CHECK_EQ(cell(0, 3), static_cast<uint32_t>('q'));
}

TEST_CASE("vterm: SO and SI switch to and from a G1 line drawing set") {
    Session session;
    write("\x1B)0x\x0Ex\x0Fx");
    CHECK_EQ(cell(0, 0), static_cast<uint32_t>('x'));
    CHECK_EQ(cell(0, 1), 0x2502u);
    CHECK_EQ(cell(0, 2), static_cast<uint32_t>('x'));
}

TEST_CASE("vterm: device attributes are reported") {
    Session session;
    input();
    write("\x1B[c");
    CHECK_EQ(input(), "\x1B[?62;22c");
    write("\x1B[>c");
    CHECK_EQ(input(), "\x1B[>1;10;0c");
}

TEST_CASE("vterm: DECCKM selects application cursor keys") {
    Session session;
    CHECK_FALSE(vterm_get_application_cursor_keys(vterm, 0));
    write("\x1B[?1h");
    CHECK(vterm_get_application_cursor_keys(vterm, 0));
    write("\x1B[?1l");
    CHECK_FALSE(vterm_get_application_cursor_keys(vterm, 0));
}

TEST_CASE("vterm: intensity doesn't change an explicit palette index") {
    Session session;
    write("\x1B[38;5;9m\x1B[22ma\x1B[38;5;1m\x1B[1mb\x1B[0;31m\x1B[1mc\x1B[22md");
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 0)), 9);
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 1)), 1);
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 2)), VTERM_RED | VTERM_BRIGHT);
    CHECK_EQ(VTERM_ATTR_FG(attr(0, 3)), VTERM_RED);
}

TEST_CASE("vterm: DECSC on the alternate screen doesn't change where 1049 returns to") {
    Session session;
    write("\x1B[2;3H\x1B[?1049h\x1B[4;5H\x1B" "7\x1B[?1049lx");
    CHECK_EQ(cell(1, 2), static_cast<uint32_t>('x'));
}

TEST_CASE("vterm: SGR and REP keep a pending wrap") {
    Session session;
    write("123456789A\x1B[31mB");
    CHECK_EQ(cell(0, 9), static_cast<uint32_t>('A'));
    CHECK_EQ(cell(1, 0), static_cast<uint32_t>('B'));
    write("\x1B[3;1H123456789C\x1B[1b");
    CHECK_EQ(cell(2, 9), static_cast<uint32_t>('C'));
    CHECK_EQ(cell(3, 0), static_cast<uint32_t>('C'));
}

TEST_CASE("vterm: sessions are independent") {
    vterm_session_t* first = vterm_create();
    vterm_session_t* second = vterm_create();
    REQUIRE_NE(first, nullptr);
    REQUIRE_NE(second, nullptr);
    vterm_take_dirty(first);
    vterm_take_dirty(second);

    vterm_write(first, 0, "a", 1);
    CHECK(vterm_take_dirty(first));
    CHECK_FALSE(vterm_take_dirty(second));
    CHECK_EQ(vterm_get_direct_buffer(first)[0].ch, 'a');
    CHECK_EQ(vterm_get_direct_buffer(second)[0].ch, ' ');

    vterm_send_input(first, 0, 'x');
    CHECK_EQ(vterm_getchar(second, 0, 0), -1);
    CHECK_EQ(vterm_getchar(first, 0, 0), 'x');

    uint16_t palette[16] = {};
    const uint16_t red = vterm_palette_colour(second, VTERM_RED);
    vterm_set_palette(first, palette);
    CHECK_EQ(vterm_palette_colour(first, VTERM_RED), 0);
    CHECK_EQ(vterm_palette_colour(second, VTERM_RED), red);

    vterm_destroy(first);
    vterm_write(second, 0, "b", 1);
    CHECK_EQ(vterm_get_direct_buffer(second)[0].ch, 'b');
    vterm_destroy(second);
}

TEST_CASE("vterm: a full row still wraps after only the height changed") {
    Session session;
    write("0123456789");
    vterm_resize(vterm, 4, 10);
    write("a");
    CHECK_EQ(row(0, 10), "0123456789");
    CHECK_EQ(cell(1, 0), 'a');
}
