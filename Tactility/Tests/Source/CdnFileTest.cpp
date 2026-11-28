#include "doctest.h"

#include <Tactility/CdnFile.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace tt;

namespace {

void writeText(const std::filesystem::path& path, const std::string& content) {
    std::ofstream file(path, std::ios::binary);
    file << content;
}

std::string readText(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}

uint32_t crcOf(const std::string& content) {
    return cdn::updateCrc32(0, reinterpret_cast<const uint8_t*>(content.data()), content.size());
}

}

TEST_CASE("copyVerified replaces the target, and keeps it when the copy is damaged") {
    const auto root = std::filesystem::temp_directory_path() / "tactility_cdn_file_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto source = root / "source.bin";
    const auto target = root / "target.bin";
    writeText(target, "old");
    writeText(source, "new content");

    // A CRC that doesn't match keeps the file that was there
    CHECK_EQ(cdn::copyVerified(source.string(), target.string(), 11, crcOf("other")), ERROR_NOT_SUPPORTED);
    CHECK_EQ(readText(target), "old");

    CHECK_EQ(cdn::copyVerified(source.string(), target.string(), 11, crcOf("new content")), ERROR_NONE);
    CHECK_EQ(readText(target), "new content");
    // Neither the partial file nor the backup of the old one stays
    CHECK_FALSE(std::filesystem::exists(root / "target.bin.part"));
    CHECK_FALSE(std::filesystem::exists(root / "target.bin.old"));
    std::filesystem::remove_all(root);
}
