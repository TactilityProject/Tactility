#include "doctest.h"

#include <tactility/filesystem/file.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

struct ScratchDirectory {
    std::filesystem::path path;

    ScratchDirectory() {
        char pattern[] = "/tmp/file_move_test_XXXXXX";
        path = mkdtemp(pattern);
        std::filesystem::create_directories(path / "music/album");
        std::ofstream(path / "music/album/song") << "song";
    }
    ~ScratchDirectory() { std::filesystem::remove_all(path); }

    std::string file(const char* name) const { return path / name; }
};

} // namespace

TEST_CASE("path_is_inside finds a directory at any depth") {
    ScratchDirectory directory;
    const auto music = directory.file("music");
    CHECK(path_is_inside(music.c_str(), music.c_str()));
    CHECK(path_is_inside(directory.file("music/album").c_str(), music.c_str()));
    CHECK(path_is_inside(directory.file("music/missing/deeper").c_str(), music.c_str()));
    CHECK(path_is_inside(music.c_str(), "/"));
    CHECK_FALSE(path_is_inside(directory.path.c_str(), music.c_str()));
    CHECK_FALSE(path_is_inside(directory.file("music2").c_str(), music.c_str()));
    CHECK_FALSE(path_is_inside(directory.file("missing/file").c_str(), directory.file("missing").c_str()));
}

TEST_CASE("file_move refuses to move a directory into itself") {
    ScratchDirectory directory;
    const auto music = directory.file("music");
    CHECK_EQ(file_move(music.c_str(), directory.file("music/music").c_str(), true), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(file_move(music.c_str(), directory.file("music/album/music").c_str(), true), ERROR_INVALID_ARGUMENT);
    CHECK(std::filesystem::exists(directory.file("music/album/song")));
}

TEST_CASE("file_move renames a directory") {
    ScratchDirectory directory;
    const auto music = directory.file("music");
    CHECK_EQ(file_move(music.c_str(), music.c_str(), true), ERROR_NONE);
    CHECK_EQ(file_move(music.c_str(), directory.file("music2").c_str(), false), ERROR_NONE);
    CHECK(std::filesystem::exists(directory.file("music2/album/song")));
}

TEST_CASE("file_copy keeps files that have the name of its temporary file") {
    ScratchDirectory directory;
    const auto target = directory.file("target");
    const auto similar = directory.file("target.tt_copy");
    std::ofstream(target) << "target";
    std::ofstream(similar) << "similar";
    const auto read = [](const std::string& path) {
        std::ifstream file(path);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    CHECK_EQ(file_copy(similar.c_str(), target.c_str(), true), ERROR_NONE);
    CHECK_EQ(read(target), "similar");
    CHECK_EQ(read(similar), "similar");
    CHECK_EQ(file_copy(directory.file("music/album/song").c_str(), target.c_str(), true), ERROR_NONE);
    CHECK_EQ(read(target), "song");
    CHECK_EQ(read(similar), "similar");
    CHECK_FALSE(std::filesystem::exists(directory.file("target.tt_copy1")));
    std::filesystem::permissions(target, std::filesystem::perms(0750));
    CHECK_EQ(file_copy(similar.c_str(), target.c_str(), true), ERROR_NONE);
    CHECK_EQ(std::filesystem::status(target).permissions(), std::filesystem::perms(0750));
    CHECK_EQ(file_copy(directory.file("missing").c_str(), target.c_str(), true), ERROR_NOT_FOUND);
    CHECK_FALSE(std::filesystem::exists(directory.file("target.tt_copy1")));
}
