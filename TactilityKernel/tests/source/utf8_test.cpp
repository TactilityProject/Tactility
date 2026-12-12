#include "doctest.h"

#include <string>
#include <vector>

#include <tactility/utf8.h>

namespace {

struct Decoded {
    std::vector<uint32_t> codepoints;
    int invalid = 0;
};

Decoded decode(const std::string& text) {
    Decoded decoded;
    const char* position = text.data();
    const char* end = text.data() + text.size();
    while (position < end) {
        uint32_t codepoint;
        if (!utf8_next(&position, end, &codepoint)) {
            decoded.invalid++;
        }
        decoded.codepoints.push_back(codepoint);
    }
    return decoded;
}

} // namespace

TEST_CASE("utf8_next decodes sequences of every length") {
    const auto decoded = decode("a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
    CHECK_EQ(decoded.invalid, 0);
    CHECK_EQ(decoded.codepoints, std::vector<uint32_t> { 'a', 0xE9, 0x20AC, 0x1F600 });
}

TEST_CASE("utf8_next replaces an invalid lead byte and continues") {
    const auto decoded = decode("\x80" "b");
    CHECK_EQ(decoded.invalid, 1);
    CHECK_EQ(decoded.codepoints, std::vector<uint32_t> { UTF8_REPLACEMENT_CHARACTER, 'b' });
}

TEST_CASE("utf8_next resumes at a byte that interrupts a sequence") {
    const auto decoded = decode("\xE2\x82" "c");
    CHECK_EQ(decoded.invalid, 1);
    CHECK_EQ(decoded.codepoints, std::vector<uint32_t> { UTF8_REPLACEMENT_CHARACTER, 'c' });
}

TEST_CASE("utf8_next doesn't read past the end") {
    const std::string text = "\xE2\x82\xAC";
    const char* position = text.data();
    uint32_t codepoint = 0;
    CHECK_FALSE(utf8_next(&position, text.data() + 2, &codepoint));
    CHECK_EQ(codepoint, UTF8_REPLACEMENT_CHARACTER);
    CHECK_EQ(position, text.data() + 2);
}

TEST_CASE("utf8_next rejects overlong encodings, surrogates and codepoints beyond Unicode") {
    CHECK_EQ(decode("\xC0\xAF").invalid, 1);
    CHECK_EQ(decode("\xED\xA0\x80").invalid, 1);
    CHECK_EQ(decode("\xF4\x90\x80\x80").invalid, 1);
}
