#include "doctest.h"

#include <coreutils/command_support.h>

#include <tactility/paths.h>

#include <cstdlib>
#include <filesystem>
#include <string>

TEST_CASE("resolvePathArg rejects an empty path") {
    // "rm -r" would otherwise remove the current directory
    char path[FILE_MAX_PATH_STRING_LENGTH];
    CHECK_FALSE(resolvePathArg("test", "", path, sizeof(path)));
}

TEST_CASE("resolvePathArg resolves the current directory and relative parts") {
    // Without an app instance, the current directory is the root
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE(resolvePathArg("test", ".", path, sizeof(path)));
    CHECK_EQ(std::string(path), "/");
    REQUIRE(resolvePathArg("test", "/a/./b/../c/", path, sizeof(path)));
    CHECK_EQ(std::string(path), "/a/c");
}

TEST_CASE("resolvePathArg keeps every part of a deep path") {
    // "rm -r" would otherwise remove a parent directory
    std::string deep;
    for (int i = 0; i < 40; i++) {
        deep += "/d";
    }
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE(resolvePathArg("test", deep.c_str(), path, sizeof(path)));
    CHECK_EQ(std::string(path), deep);
}

TEST_CASE("buildTarget appends the name of the source to a directory") {
    char pattern[] = "/tmp/coreutils_test_XXXXXX";
    const std::string root = mkdtemp(pattern);
    const std::string music = root + "/music";
    std::filesystem::create_directories(music);
    std::filesystem::create_directories(root + "/other");

    char target[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE(buildTarget("test", music.c_str(), (root + "/other").c_str(), target, sizeof(target)));
    CHECK_EQ(std::string(target), root + "/other/music");
    REQUIRE(buildTarget("test", music.c_str(), (root + "/new").c_str(), target, sizeof(target)));
    CHECK_EQ(std::string(target), root + "/new");
    // The directory itself isn't a directory to move it into
    REQUIRE(buildTarget("test", music.c_str(), music.c_str(), target, sizeof(target)));
    CHECK_EQ(std::string(target), music);
    CHECK_FALSE(buildTarget("test", music.c_str(), "", target, sizeof(target)));

    std::filesystem::remove_all(root);
}

TEST_CASE("isProtectedDirectory protects the root and the current directory") {
    // Without an app instance, the current directory is the root
    CHECK(isProtectedDirectory("/"));
    CHECK_FALSE(isProtectedDirectory("/tmp/coreutils_test_missing"));
}

TEST_CASE("isProtectedDirectory doesn't protect a link to a protected directory") {
    char pattern[] = "/tmp/coreutils_test_XXXXXX";
    const std::string root = mkdtemp(pattern);
    const std::string link = root + "/link";
    std::filesystem::create_directory_symlink("/", link);
    CHECK_FALSE(isProtectedDirectory(link.c_str()));
    std::filesystem::remove_all(root);
}
