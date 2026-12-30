#include "doctest.h"

#include <Tactility/app/shell/LineEditor.h>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

#include <cstdio>
#include <fcntl.h>
#include <string>
#include <unistd.h>

/** Runs the function and passes what it writes to stdout to the terminal */
template<typename Function>
static void draw(vterm_session_t* terminal, Function function) {
    int fds[2];
    REQUIRE_EQ(pipe(fds), 0);
    fflush(stdout);
    const int original = dup(STDOUT_FILENO);
    dup2(fds[1], STDOUT_FILENO);
    close(fds[1]);
    function();
    dup2(original, STDOUT_FILENO);
    close(original);
    char buffer[1024];
    ssize_t length;
    while ((length = read(fds[0], buffer, sizeof(buffer))) > 0) {
        vterm_write(terminal, 0, buffer, static_cast<size_t>(length));
    }
    close(fds[0]);
}

static std::string getRow(vterm_session_t* terminal, int row, int columns) {
    std::string result;
    for (int column = 0; column < columns; column++) {
        const auto character = vterm_get_direct_buffer(terminal)[row * VTERM_COLS + column].ch;
        result += character == 0 ? ' ' : static_cast<char>(character);
    }
    return result.substr(0, result.find_last_not_of(' ') + 1);
}

TEST_CASE("line editor: the line is drawn once after the terminal is resized") {
    vterm_session_t* terminal = vterm_create();
    REQUIRE_NE(terminal, nullptr);
    vterm_resize(terminal, 6, 10);
    LineEditor editor;
    const auto type = [&editor](const char* text) {
        const char* line = nullptr;
        for (const char* c = text; *c != '\0'; c++) {
            editor.feed(*c, &line);
        }
    };
    editor.setTerminalColumns(10);
    draw(terminal, [&] {
        editor.begin("$ ");
        type("abcdefghijklm");
    });
    CHECK_EQ(getRow(terminal, 0, 10), "$ abcdefgh");
    CHECK_EQ(getRow(terminal, 1, 10), "ijklm");

    // Wider: the line fits on one row
    vterm_resize(terminal, 6, 20);
    draw(terminal, [&] {
        editor.resize(20);
        type("n\x7F");
    });
    CHECK_EQ(getRow(terminal, 0, 20), "$ abcdefghijklm");
    CHECK_EQ(getRow(terminal, 1, 20), "");

    // Narrower: it takes three rows
    vterm_resize(terminal, 6, 6);
    draw(terminal, [&] {
        editor.resize(6);
        type("n\x7F");
    });
    CHECK_EQ(getRow(terminal, 0, 6), "$ abcd");
    CHECK_EQ(getRow(terminal, 1, 6), "efghij");
    CHECK_EQ(getRow(terminal, 2, 6), "klm");
    CHECK_EQ(getRow(terminal, 3, 6), "");
    vterm_clear_size_override(terminal);
    vterm_destroy(terminal);
}
