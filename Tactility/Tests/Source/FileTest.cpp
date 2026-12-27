#include "doctest.h"
#include <Tactility/file/File.h>

#include "TestFile.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <fstream>

using namespace tt;

TEST_CASE("findOrCreateDirectory can create a directory tree without prefix") {
    CHECK_EQ(file::findOrCreateDirectory("test1/test1", 0777), true);
    CHECK_EQ(file::deleteRecursively("test1"), true);
}

TEST_CASE("findOrCreateDirectory can create a directory tree with prefix") {
    CHECK_EQ(file::findOrCreateDirectory("/tmp/test2", 0777), true);
    CHECK_EQ(file::deleteRecursively("/tmp/test2"), true);
}

TEST_CASE("deleteRecursively removes special entries") {
    CHECK_EQ(file::findOrCreateDirectory("/tmp/test3/sub", 0777), true);
    REQUIRE_EQ(mkfifo("/tmp/test3/sub/fifo", 0600), 0);

    const int socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE_GE(socket_fd, 0);
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, "/tmp/test3/socket");
    REQUIRE_EQ(bind(socket_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    close(socket_fd);

    // Directly, and as part of a directory
    CHECK_EQ(file::deleteRecursively("/tmp/test3/socket"), true);
    CHECK_EQ(file::deleteRecursively("/tmp/test3"), true);
    struct stat info;
    CHECK_NE(stat("/tmp/test3", &info), 0);
}

TEST_CASE("deleteRecursively removes a link to a directory without touching the target") {
    CHECK_EQ(file::findOrCreateDirectory("/tmp/test4/outside", 0777), true);
    CHECK_EQ(file::findOrCreateDirectory("/tmp/test4/tree", 0777), true);
    {
        std::ofstream("/tmp/test4/outside/keep.txt") << "keep";
    }
    REQUIRE_EQ(symlink("/tmp/test4/outside", "/tmp/test4/tree/link"), 0);

    CHECK_EQ(file::deleteRecursively("/tmp/test4/tree"), true);

    struct stat info;
    CHECK_NE(stat("/tmp/test4/tree", &info), 0);
    CHECK_EQ(stat("/tmp/test4/outside/keep.txt", &info), 0);
    CHECK_EQ(file::deleteRecursively("/tmp/test4"), true);
}

TEST_CASE("readBinary and readString read a file") {
    const TestFile file("/tmp/tactility_read_test");
    file.writeData("text");
    size_t size = 0;
    const auto data = file::readBinary(file.getPath(), size);
    REQUIRE(data != nullptr);
    CHECK_EQ(size, 4);
    CHECK_EQ(memcmp(data.get(), "text", 4), 0);

    file.writeData("");
    CHECK(file::readBinary(file.getPath(), size) != nullptr);
    CHECK_EQ(size, 0);
    size_t textSize = 0;
    const auto text = file::readString(file.getPath(), &textSize);
    CHECK_EQ(textSize, size);
    REQUIRE(text != nullptr);
    CHECK_EQ(text[0], '\0');
}

TEST_CASE("readBinary fails for a file that doesn't fit in the memory") {
    const TestFile file("/tmp/tactility_large_test");
    file.writeData("");
    // A sparse file of 8 TiB. The limit of ext4 is 16 TiB.
    REQUIRE_EQ(truncate(file.getPath(), 1L << 43), 0);
    size_t size = 0;
    CHECK(file::readBinary(file.getPath(), size) == nullptr);
    CHECK(file::readString(file.getPath()) == nullptr);
}
