#include "doctest.h"

#include <tactility/filesystem/file.h>
#include <tactility/properties_file.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace {

struct ScratchDirectory {
    std::filesystem::path path;

    ScratchDirectory() {
        char pattern[] = "/tmp/file_replace_test_XXXXXX";
        path = mkdtemp(pattern);
    }
    ~ScratchDirectory() { std::filesystem::remove_all(path); }

    std::string file(const char* name) const { return path / name; }
    size_t count() const { return std::distance(std::filesystem::directory_iterator(path), {}); }
};

void write(const std::string& path, const std::string& content) {
    std::ofstream(path, std::ios::binary) << content;
}

std::string read(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(stream), {} };
}

ino_t inode(const std::string& path) {
    struct stat info {};
    REQUIRE_EQ(stat(path.c_str(), &info), 0);
    return info.st_ino;
}

} // namespace

TEST_CASE("file_write_binary creates and replaces a file without leaving other files") {
    ScratchDirectory directory;
    const auto path = directory.file("data.bin");
    CHECK_EQ(file_write_binary(path.c_str(), "first", 5), ERROR_NONE);
    CHECK_EQ(read(path), "first");
    CHECK_EQ(file_write_binary(path.c_str(), "2", 1), ERROR_NONE);
    CHECK_EQ(read(path), "2");
    CHECK_EQ(file_write_binary(path.c_str(), nullptr, 0), ERROR_NONE);
    CHECK_EQ(read(path), "");
    CHECK_EQ(directory.count(), 1);
}

TEST_CASE("file_write_binary leaves the files of the user with similar names alone") {
    ScratchDirectory directory;
    write(directory.file("notes.txt.old"), "old");
    write(directory.file("notes.txt.tmp"), "tmp");
    CHECK_EQ(file_write_binary(directory.file("notes.txt").c_str(), "new", 3), ERROR_NONE);
    CHECK_EQ(read(directory.file("notes.txt.old")), "old");
    CHECK_EQ(read(directory.file("notes.txt.tmp")), "tmp");
}

TEST_CASE("file_write_binary keeps the previous contents when it can't write") {
    ScratchDirectory directory;
    const auto path = directory.file("data.bin");
    write(path, "first");
    // The new contents can't be written when their name is taken by a directory
    std::filesystem::create_directory(path + ".tt_new");
    CHECK_EQ(file_write_binary(path.c_str(), "second", 6), ERROR_RESOURCE);
    CHECK_EQ(read(path), "first");
}

TEST_CASE("file_replace_recover restores the previous file after an interrupted replacement") {
    ScratchDirectory directory;
    const auto path = directory.file("data.bin");
    CHECK_EQ(file_replace_recover(path.c_str()), ERROR_NOT_FOUND);
    write(path + ".tt_old", "previous");
    write(path + ".tt_new", "next");
    CHECK_EQ(file_replace_recover(path.c_str()), ERROR_NONE);
    CHECK_EQ(read(path), "previous");
    CHECK_FALSE(std::filesystem::exists(path + ".tt_old"));
}

TEST_CASE("file_replace_recover keeps the new file when only the cleanup was interrupted") {
    ScratchDirectory directory;
    const auto path = directory.file("data.bin");
    write(path, "next");
    write(path + ".tt_old", "previous");
    CHECK_EQ(file_replace_recover(path.c_str()), ERROR_NONE);
    CHECK_EQ(read(path), "next");
}

TEST_CASE("file_replace_recover_directory restores every interrupted file") {
    ScratchDirectory directory;
    write(directory.file("a.tt_old"), "a");
    write(directory.file("b.tt_old"), "b");
    write(directory.file("c"), "new");
    write(directory.file("c.tt_old"), "old");
    file_replace_recover_directory(directory.path.c_str());
    CHECK_EQ(read(directory.file("a")), "a");
    CHECK_EQ(read(directory.file("b")), "b");
    CHECK_EQ(read(directory.file("c")), "new");
}

TEST_CASE("file_replace_remove deletes the file for good") {
    ScratchDirectory directory;
    const auto path = directory.file("data.bin");
    CHECK_EQ(file_replace_remove(path.c_str()), ERROR_NOT_FOUND);
    write(path, "next");
    write(path + ".tt_old", "previous");
    CHECK_EQ(file_replace_remove(path.c_str()), ERROR_NONE);
    CHECK_EQ(file_replace_recover(path.c_str()), ERROR_NOT_FOUND);
    // Interrupted before the new file was in place
    write(path + ".tt_old", "previous");
    CHECK_EQ(file_replace_remove(path.c_str()), ERROR_NONE);
    CHECK_EQ(directory.count(), 0);
}

TEST_CASE("file_read_binary tells a missing file from one that can't be read") {
    ScratchDirectory directory;
    uint8_t buffer[8];
    size_t size = sizeof(buffer);
    CHECK_EQ(file_read_binary(directory.file("missing").c_str(), buffer, &size), ERROR_NOT_FOUND);
    if (geteuid() != 0) {
        const auto path = directory.file("secret");
        write(path, "x");
        REQUIRE_EQ(chmod(path.c_str(), 0), 0);
        size = sizeof(buffer);
        CHECK_EQ(file_read_binary(path.c_str(), buffer, &size), ERROR_RESOURCE);
    }
}

TEST_CASE("properties files are restored after an interrupted replacement") {
    ScratchDirectory directory;
    const auto path = directory.file("settings.properties");
    CHECK_FALSE(properties_file_exists(path.c_str()));
    SUBCASE("by properties_file_exists") {
        write(path + ".tt_old", "key=value\n");
        CHECK(properties_file_exists(path.c_str()));
        CHECK(std::filesystem::exists(path));
    }
    SUBCASE("by properties_file_open") {
        write(path + ".tt_old", "key=value\n");
        PropertiesFile* file = properties_file_open(path.c_str());
        REQUIRE(file != nullptr);
        CHECK(properties_file_has(file, "key"));
        properties_file_discard(file);
    }
}

TEST_CASE("properties_file_close only writes changes") {
    ScratchDirectory directory;
    const auto path = directory.file("settings.properties");
    write(path, "key=value\n");
    const ino_t original = inode(path);

    PropertiesFile* file = properties_file_open(path.c_str());
    REQUIRE(file != nullptr);
    properties_file_set(file, "key", "value");
    properties_file_remove(file, "missing");
    CHECK_EQ(properties_file_close(file), ERROR_NONE);
    CHECK_EQ(inode(path), original);

    file = properties_file_open(path.c_str());
    REQUIRE(file != nullptr);
    properties_file_set(file, "key", "other");
    CHECK_EQ(properties_file_close(file), ERROR_NONE);
    CHECK_EQ(read(path), "key=other\n");
}
