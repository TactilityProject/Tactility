// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdio>
#include <string>

/**
 * A file next to its target path, which is removed unless commit() renamed it onto the target path.
 * Files that exist at the same time for the same target have different names.
 */
class HttpTempFile {
    std::string targetPath;
    std::string tempPath;
    FILE* file = nullptr;
    /** The next file of the list with all existing files */
    HttpTempFile* next = nullptr;

public:
    explicit HttpTempFile(const std::string& targetPath);
    ~HttpTempFile();

    HttpTempFile(const HttpTempFile&) = delete;
    HttpTempFile& operator=(const HttpTempFile&) = delete;

    bool isOpen() const { return file != nullptr; }

    const std::string& getPath() const { return tempPath; }

    bool write(const char* data, size_t size) { return fwrite(data, 1, size, file) == size; }

    /** Closes the file and replaces the target path with it */
    bool commit();
};
