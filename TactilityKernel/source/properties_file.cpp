// SPDX-License-Identifier: Apache-2.0
#include <tactility/properties_file.h>
#include <tactility/filesystem/file.h>
#include <tactility/log.h>
#include <tactility/std/map.hpp>
#include <tactility/std/string.hpp>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

constexpr auto* TAG = "properties_file";

namespace {

tt::std::string trim(const tt::std::string& value, const char* chars) {
    size_t start = value.find_first_not_of(chars);
    if (start == tt::std::string::npos) {
        return "";
    }
    size_t end = value.find_last_not_of(chars);
    return value.substr(start, end - start + 1);
}

bool split_key_value(const tt::std::string& line, tt::std::string& key, tt::std::string& value) {
    size_t index = line.find('=');
    if (index == tt::std::string::npos) {
        return false;
    }
    key = line.substr(0, index);
    value = line.substr(index + 1);
    return true;
}

} // namespace

// Definition of the opaque handle declared in tactility/properties_file.h - C callers only
// ever see it through a PropertiesFile* pointer, never its members.
struct PropertiesFile {
    struct Entry {
        tt::std::string value;
        /** The length of the "[section]" line that the key starts with, or 0 */
        size_t section_length;
    };

    tt::std::string path;
    tt::std::map<tt::std::string, Entry> entries;
    bool changed = false;
};

namespace {

// Missing file is not an error - a fresh instance just starts out empty and gets created on
// close(). Mirrors Tactility's loadPropertiesFile(): "#"-prefixed and blank lines are skipped;
// a "[section]" line becomes a literal prefix (verbatim, brackets included) prepended to every
// subsequent key, until the next "[section]" line replaces it.
// @return false if the file exists but a genuine I/O error interrupted opening or reading it
// (fgetc()'s EOF return doesn't by itself distinguish clean end-of-file from a read error -
// ferror() after the loop does); true otherwise, including for a missing file (ENOENT).
bool load_from_file(PropertiesFile* file) {
    const error_t recovered = file_replace_recover(file->path.c_str());
    if (recovered != ERROR_NONE) {
        if (recovered == ERROR_NOT_FOUND) {
            return true;
        }
        LOG_E(TAG, "Failed to open %s", file->path.c_str());
        return false;
    }

    FILE* handle = std::fopen(file->path.c_str(), "r");
    if (handle == nullptr) {
        const int open_error = errno;
        if (open_error == ENOENT) {
            return true;
        }
        LOG_E(TAG, "Failed to open %s", file->path.c_str());
        return false;
    }

    tt::std::string key_prefix;
    tt::std::string raw_line;
    uint32_t line_number = 0;

    auto flush_line = [&]() {
        line_number++;
        tt::std::string trimmed_line = trim(raw_line, " \t\r\n");
        raw_line.clear();

        if (trimmed_line.empty() || trimmed_line.starts_with("#")) {
            return;
        }
        if (trimmed_line.starts_with("[")) {
            key_prefix = trimmed_line;
            return;
        }

        tt::std::string key, value;
        if (!split_key_value(trimmed_line, key, value)) {
            LOG_E(TAG, "Failed to parse line %u of %s (skipped)", line_number, file->path.c_str());
            return;
        }
        file->entries[key_prefix + trim(key, " \t")] = { trim(value, " \t"), key_prefix.size() };
    };

    int c;
    while ((c = std::fgetc(handle)) != EOF) {
        if (c == '\n') {
            flush_line();
        } else {
            raw_line += static_cast<char>(c);
        }
    }
    flush_line();

    bool read_ok = std::ferror(handle) == 0;
    std::fclose(handle);

    if (!read_ok) {
        LOG_E(TAG, "Failed to read %s", file->path.c_str());
    }
    return read_ok;
}

bool save_to_file(const PropertiesFile* file) {
    // Sorted, so the entries without a section come before the first section line
    tt::std::map<tt::std::string, tt::std::string> sections;
    for (const auto& [key, entry] : file->entries) {
        sections[key.substr(0, entry.section_length)].append(key, entry.section_length).append("=").append(entry.value).append("\n");
    }
    tt::std::string contents;
    for (const auto& [section, lines] : sections) {
        if (!section.empty()) {
            contents.append(section).append("\n");
        }
        contents.append(lines);
    }
    return file_write_binary(file->path.c_str(), contents.data(), contents.size()) == ERROR_NONE;
}

} // namespace

extern "C" {

bool properties_file_exists(const char* path) {
    return file_replace_recover(path) == ERROR_NONE && file_exists(path);
}

PropertiesFile* properties_file_open(const char* path) {
    auto* file = new (std::nothrow) PropertiesFile();
    if (file == nullptr) {
        return nullptr;
    }
    file->path = path;
    if (!load_from_file(file)) {
        delete file;
        return nullptr;
    }
    return file;
}

error_t properties_file_close(PropertiesFile* file) {
    const bool saved = !file->changed || save_to_file(file);
    delete file;
    return saved ? ERROR_NONE : ERROR_RESOURCE;
}

void properties_file_discard(PropertiesFile* file) {
    delete file;
}

bool properties_file_has(const PropertiesFile* file, const char* key) {
    return file->entries.contains(key);
}

error_t properties_file_get(const PropertiesFile* file, const char* key, char* out_value, size_t out_value_size) {
    auto entry = file->entries.find(key);
    if (entry == file->entries.end()) {
        return ERROR_NOT_FOUND;
    }
    const tt::std::string& value = entry->second.value;
    if (value.size() + 1 > out_value_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    std::memcpy(out_value, value.c_str(), value.size() + 1);
    return ERROR_NONE;
}

void properties_file_set(PropertiesFile* file, const char* key, const char* text) {
    tt::std::string value = text;
    for (char& character : value) {
        if (character == '\n' || character == '\r') {
            character = ' ';
        }
    }
    const auto entry = file->entries.find(key);
    if (entry == file->entries.end()) {
        const char* section_end = key[0] == '[' ? std::strchr(key, ']') : nullptr;
        const size_t section_length = section_end != nullptr ? section_end - key + 1 : 0;
        file->entries[key] = { value, section_length };
        file->changed = true;
    } else if (entry->second.value != value) {
        entry->second.value = value;
        file->changed = true;
    }
}

void properties_file_remove(PropertiesFile* file, const char* key) {
    if (file->entries.erase(key) > 0) {
        file->changed = true;
    }
}

void properties_file_for_each(const PropertiesFile* file, PropertiesFileVisitorFn visitor, void* context) {
    for (const auto& [key, entry] : file->entries) {
        visitor(key.c_str(), entry.value.c_str(), context);
    }
}

} // extern "C"
