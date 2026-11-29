// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <cstring>
#include <string>

// Resolves an AppManifestBinding::binary filename (without extension) to its installed path
// under this fixed, predictable location, mirroring what each platform's own loader
// (app_posix_loader_service.cpp / app_esp32_loader_service.cpp) already resolves a plain
// ".so"/".elf" AppLocation::location straight through unchanged - so setting location.location
// to this exact path means neither loader needs to guess which of a package's several binaries
// an AppManifest refers to.
inline std::string app_resolve_binary_path(const std::string& install_dir, const std::string& binary) {
#ifdef ESP_PLATFORM
    return install_dir + "/bin/" CONFIG_IDF_TARGET "/" + binary + ".elf";
#else
    return install_dir + "/bin/" TACTILITY_POSIX_PLATFORM "/" + binary + ".so";
#endif
}

/**
 * @return the file extension after the last dot in the file name, or nullptr for a plain name.
 * The pointer stays inside @a binary, so it is valid for as long as the argument is.
 */
inline const char* app_binary_file_extension(const char* binary) {
    if (binary == nullptr) {
        return nullptr;
    }
    const char* slash = std::strrchr(binary, '/');
    const char* dot = std::strrchr(binary, '.');
    if (dot == nullptr || (slash != nullptr && dot < slash)) {
        return nullptr;
    }
    return dot + 1;
}

inline const char* app_binary_file_extension(const std::string& binary) {
    return app_binary_file_extension(binary.c_str());
}

inline bool app_binary_is_file(const char* binary) {
    return app_binary_file_extension(binary) != nullptr;
}

inline bool app_binary_is_file(const std::string& binary) {
    return app_binary_file_extension(binary.c_str()) != nullptr;
}

/** Resolves an extension-based app's file inside its install directory. */
inline std::string app_resolve_file_path(const std::string& install_dir, const std::string& binary) {
    return install_dir + "/" + binary;
}


