#include "doctest.h"

#include <Tactility/app/shell/Pager.h>

#include <tactility/filesystem/fs.h>
#include <tactility/paths.h>

extern "C" {
#include <Tactility/app/shell/shell/sh_port.h>
}

#include <string>
#include <utility>

namespace {

struct Keys {
    std::string keys;
    size_t next = 0;
};

int readKey(void* context) {
    auto* keys = static_cast<Keys*>(context);
    return keys->next < keys->keys.size() ? keys->keys[keys->next++] : -1;
}

/** @return what is shown, with "|" instead of each prompt, "$" instead of each prompt at the end and "^" when the screen is cleared */
std::string show(const std::string& text, int columns, int rows, const std::string& keys) {
    char temp[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_temp_path(temp, sizeof(temp)), ERROR_NONE);
    directory_make(temp, true);
    const std::string inputPath = std::string(temp) + "/pager_input";
    const std::string outputPath = std::string(temp) + "/pager_output";
    FILE* file = fopen(inputPath.c_str(), "wb");
    REQUIRE(file != nullptr);
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);

    const sh_redir_rt item = { .fd = 1, .op = SH_RD_OUT, .path = outputPath.c_str(), .dupfd = 0 };
    sh_redir_saved saved;
    REQUIRE_EQ(sh_redir_apply(&item, 1, &saved), 0);
    Keys context { keys };
    Pager pager(columns, rows, readKey, &context);
    file = fopen(inputPath.c_str(), "rb");
    pager.show(file);
    fclose(file);
    sh_redir_restore(&saved);

    std::string output;
    file = fopen(outputPath.c_str(), "rb");
    int character;
    while ((character = fgetc(file)) != EOF) {
        output += static_cast<char>(character);
    }
    fclose(file);
    const std::pair<std::string, std::string> replacements[] = {
        { "\x1B[7m--More--\x1B[0m\r\x1B[K", "|" },
        { "\x1B[7m--End--\x1B[0m\r\x1B[K", "$" },
        { "\x1B[H\x1B[J", "^" },
    };
    for (const auto& [sequence, replacement] : replacements) {
        size_t position;
        while ((position = output.find(sequence)) != std::string::npos) {
            output.replace(position, sequence.size(), replacement);
        }
    }
    remove(inputPath.c_str());
    remove(outputPath.c_str());
    return output;
}

} // namespace

TEST_CASE("pager: text that fits has no prompt") {
    CHECK_EQ(show("", 10, 4, ""), "");
    CHECK_EQ(show("1\n2\n3\n", 10, 4, ""), "1\n2\n3\n");
}

TEST_CASE("pager: space shows a page, Enter shows a row, and q quits") {
    const std::string text = "1\n2\n3\n4\n5\n6\n7\n8\n";
    CHECK_EQ(show(text, 10, 4, "  "), "1\n2\n3\n|4\n5\n6\n|7\n8\n");
    CHECK_EQ(show(text, 10, 4, "\r\n "), "1\n2\n3\n|4\n|5\n|6\n7\n8\n");
    CHECK_EQ(show(text, 10, 4, "x q"), "1\n2\n3\n|4\n5\n6\n|");
    CHECK_EQ(show(text, 10, 4, "\x03"), "1\n2\n3\n|");
    // The terminal closed
    CHECK_EQ(show(text, 10, 4, ""), "1\n2\n3\n|");
}

TEST_CASE("pager: f shows a page and d shows half a page") {
    const std::string text = "1\n2\n3\n4\n5\n6\n7\n8\n9\n";
    CHECK_EQ(show(text, 10, 5, "ff"), "1\n2\n3\n4\n|5\n6\n7\n8\n|9\n");
    CHECK_EQ(show(text, 10, 5, "ddd"), "1\n2\n3\n4\n|5\n6\n|7\n8\n|9\n");
    CHECK_EQ(show("1\n2\n3\n", 10, 2, "dd"), "1\n|2\n|3\n");
}

TEST_CASE("pager: alternative keys") {
    const std::string text = "1\n2\n3\n4\n5\n6\n7\n8\n9\n";
    // Down in both cursor key modes
    CHECK_EQ(show(text, 10, 5, "j\x1B[B\x1BOBq"), "1\n2\n3\n4\n|5\n|6\n|7\n|");
    CHECK_EQ(show(text, 10, 5, "\x06q"), "1\n2\n3\n4\n|5\n6\n7\n8\n|");
    CHECK_EQ(show(text, 10, 5, "\x1B[6~q"), "1\n2\n3\n4\n|5\n6\n7\n8\n|");
    CHECK_EQ(show(text, 10, 5, "\x04q"), "1\n2\n3\n4\n|5\n6\n|");
    // Other sequences do nothing, and Escape doesn't swallow the next key
    CHECK_EQ(show(text, 10, 5, "\x1B[5~\x1B[C\x1Bq"), "1\n2\n3\n4\n|");
    CHECK_NE(show(text, 10, 5, "hq").find("this help"), std::string::npos);
}

TEST_CASE("pager: going back, to the start and to the end") {
    const std::string text = "1\n2\n3\n4\n5\n6\n7\n";
    // There is nothing above the first page
    CHECK_EQ(show(text, 10, 4, "\x1B[Aq"), "1\n2\n3\n||");
    CHECK_EQ(show(text, 10, 4, "jj\x1B[A\x1BOAkq"), "1\n2\n3\n|4\n|5\n|^2\n3\n4\n|^1\n2\n3\n||");
    CHECK_EQ(show(text, 10, 4, "fgq"), "1\n2\n3\n|4\n5\n6\n|^1\n2\n3\n|");
    // The end waits for a key, and going forward from there quits
    CHECK_EQ(show(text, 10, 4, "Gkjj"), "1\n2\n3\n|^5\n6\n7\n$^4\n5\n6\n|7\n$");
    CHECK_EQ(show(text, 10, 4, "Ggq"), "1\n2\n3\n|^5\n6\n7\n$^1\n2\n3\n|");
    // The last line has no line end
    CHECK_EQ(show("1\n2\n3\n4", 10, 3, "Gkq"), "1\n2\n|^3\n4\n$^2\n3\n|");
}

TEST_CASE("pager: going back over lines that take several rows") {
    CHECK_EQ(show("abcdefghij\nx\n", 4, 3, "Gkkk"), "abcdefgh|^ij\nx\n$^efghij\n|^abcdefgh||");
    // The line starts before the part that is searched first
    const std::string line(300, 'a');
    CHECK_EQ(show("x\n" + line + "\ny\n", 100, 3, "Gkq"), "x\n" + line.substr(0, 100) + "|^" + line.substr(0, 100) + "\ny\n$^" + line.substr(0, 200) + "\n|");
}

TEST_CASE("pager: long lines take several rows") {
    CHECK_EQ(show("abcdefgh\nx\n", 4, 3, " "), "abcdefgh\n|x\n");
    CHECK_EQ(show("abcdefghij\n", 4, 3, " "), "abcdefgh|ij\n");
    // Characters of two columns, and one column with two bytes
    CHECK_EQ(show("時計時計時\n", 4, 3, " "), "時計時計|時\n");
    CHECK_EQ(show("éééé\né\né\n", 4, 3, " "), "éééé\né\n|é\n");
    // Colours take no columns
    CHECK_EQ(show("\x1B[31mabcd\x1B[0m\nx\ny\n", 4, 3, " "), "\x1B[31mabcd\x1B[0m\nx\n|y\n");
}
