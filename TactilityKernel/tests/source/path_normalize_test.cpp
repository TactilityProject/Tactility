#include "doctest.h"

#include <tactility/filesystem/path.h>
#include <tactility/paths.h>

#include <cstdio>
#include <string>

namespace {

std::string normalize(const std::string& path) {
    char buffer[FILE_MAX_PATH_STRING_LENGTH];
    snprintf(buffer, sizeof(buffer), "%s", path.c_str());
    path_normalize(buffer);
    return buffer;
}

} // namespace

TEST_CASE("path_normalize removes the parts that don't name a file") {
    CHECK_EQ(normalize("/"), "/");
    CHECK_EQ(normalize("//"), "/");
    CHECK_EQ(normalize("/."), "/");
    CHECK_EQ(normalize("/a//b/"), "/a/b");
    CHECK_EQ(normalize("/a/./b/../c"), "/a/c");
    CHECK_EQ(normalize("/a/b/../../c"), "/c");
    CHECK_EQ(normalize("/a/.."), "/");
    CHECK_EQ(normalize("/.."), "/");
    CHECK_EQ(normalize("/../../a"), "/a");
    CHECK_EQ(normalize("/.hidden/..a/b..."), "/.hidden/..a/b...");
}

TEST_CASE("path_normalize keeps every part of a deep path") {
    std::string path;
    while (path.size() + 2 < FILE_MAX_PATH_STRING_LENGTH) {
        path += "/d";
    }
    CHECK_EQ(normalize(path), path);
}
