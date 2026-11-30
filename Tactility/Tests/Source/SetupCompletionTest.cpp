#include "doctest.h"

#include <Tactility/app/setup/Setup.h>
#include <Tactility/app/setup/SetupPrivate.h>

#include <tactility/paths.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

using namespace tt::app::setup;

namespace {

struct SetupTest {
    std::filesystem::path root;
    std::string rootPath;

    SetupTest() : root(std::filesystem::temp_directory_path() / "tactility-setup-test") {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "tactility");
        rootPath = root.string();
        paths_set_root_path_override(rootPath.c_str());
    }

    ~SetupTest() {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(root);
    }

    void writeMarker(const std::string& content) const {
        std::ofstream file(root / "tactility" / ".setup_complete", std::ios::binary);
        file << content;
    }

    std::string readMarker() const {
        std::ifstream file(root / "tactility" / ".setup_complete", std::ios::binary);
        std::stringstream content;
        content << file.rdbuf();
        return content.str();
    }
};

bool contains(const tt::std::vector<const char*>& ids, const char* id) {
    for (const char* entry : ids) {
        if (strcmp(entry, id) == 0) return true;
    }
    return false;
}

}

TEST_CASE("Setup without a marker shows every step") {
    SetupTest test;
    tt::std::vector<const char*> pending;
    CHECK_FALSE(loadPendingSteps(pending));
    CHECK(contains(pending, "wifi"));
    CHECK(contains(pending, "timezone"));
    CHECK_FALSE(isCompleted());
}

TEST_CASE("Legacy marker of version 5 is migrated without showing the setup") {
    SetupTest test;
    test.writeMarker("5");
    CHECK(isCompleted());
    const auto marker = test.readMarker();
    CHECK_NE(marker.find("wifi=5\n"), std::string::npos);
    CHECK_NE(marker.find("timezone=5\n"), std::string::npos);
    CHECK(isCompleted());
}

TEST_CASE("Legacy marker of an older version shows every step as an update") {
    SetupTest test;
    test.writeMarker("4");
    tt::std::vector<const char*> pending;
    CHECK(loadPendingSteps(pending));
    CHECK(contains(pending, "wifi"));
    CHECK(contains(pending, "location"));
    CHECK_EQ(test.readMarker(), "4");
}

TEST_CASE("Only steps with a newer version are shown") {
    SetupTest test;
    test.writeMarker("wifi=5\nlocation=4\n");
    tt::std::vector<const char*> pending;
    CHECK(loadPendingSteps(pending));
    CHECK_FALSE(contains(pending, "wifi"));
    CHECK(contains(pending, "location"));
    CHECK(contains(pending, "timezone"));
    markCompleted();
    CHECK(isCompleted());
}
