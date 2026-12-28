#include "doctest.h"

#include <http/private/temp_file.h>

#include <tactility/filesystem/file.h>

#include <memory>
#include <string>

namespace {

const std::string TARGET = "/tmp/tactility_http_temp_file_test.bin";

std::string readTarget() {
    char buffer[16] = {};
    FILE* file = fopen(TARGET.c_str(), "rb");
    REQUIRE_NE(file, nullptr);
    const size_t size = fread(buffer, 1, sizeof(buffer), file);
    fclose(file);
    return std::string(buffer, size);
}

}

TEST_CASE("temporary files for the same target don't share a file") {
    remove(TARGET.c_str());
    auto cancelled = std::make_unique<HttpTempFile>(TARGET);
    HttpTempFile current(TARGET);
    REQUIRE(cancelled->isOpen());
    REQUIRE(current.isOpen());
    CHECK_NE(cancelled->getPath(), current.getPath());

    CHECK(cancelled->write("old", 3));
    CHECK(current.write("new data", 8));
    cancelled.reset();
    CHECK(file_exists(current.getPath().c_str()));
    CHECK(current.commit());
    CHECK_EQ(readTarget(), "new data");
    CHECK_FALSE(file_exists(current.getPath().c_str()));
    remove(TARGET.c_str());
}

TEST_CASE("a temporary file is removed when it isn't committed, and its name is used again") {
    remove(TARGET.c_str());
    std::string path;
    {
        HttpTempFile file(TARGET);
        path = file.getPath();
        CHECK(file_exists(path.c_str()));
    }
    CHECK_FALSE(file_exists(path.c_str()));
    CHECK_FALSE(file_exists(TARGET.c_str()));
    CHECK_EQ(HttpTempFile(TARGET).getPath(), path);
}
