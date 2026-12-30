// SPDX-License-Identifier: Apache-2.0
#include <http/private/temp_file.h>

#include <tactility/MutexGuard.hpp>
#include <tactility/OwnedMutex.hpp>
#include <tactility/filesystem/file.h>

static tt::OwnedMutex files_mutex;
static HttpTempFile* first_file = nullptr;

HttpTempFile::HttpTempFile(const std::string& targetPath) : targetPath(targetPath), tempPath(targetPath + ".tmp") {
    tt::MutexGuard lock(files_mutex);
    int number = 1;
    for (const HttpTempFile* other = first_file; other != nullptr;) {
        if (other->tempPath == tempPath) {
            tempPath = targetPath + "." + std::to_string(++number) + ".tmp";
            other = first_file;
        } else {
            other = other->next;
        }
    }
    next = first_file;
    first_file = this;
    file = fopen(tempPath.c_str(), "wb");
}

HttpTempFile::~HttpTempFile() {
    if (file != nullptr) {
        fclose(file);
        remove(tempPath.c_str());
    }
    tt::MutexGuard lock(files_mutex);
    HttpTempFile** link = &first_file;
    while (*link != this) {
        link = &(*link)->next;
    }
    *link = next;
}

bool HttpTempFile::commit() {
    const bool closed = fclose(file) == 0;
    file = nullptr;
    if (!closed || file_replace(tempPath.c_str(), targetPath.c_str()) != ERROR_NONE) {
        remove(tempPath.c_str());
        return false;
    }
    return true;
}
