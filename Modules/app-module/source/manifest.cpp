#include <app/manifest.h>
#include <app/private/package_manifest_parsing.h>
#include <stdlib.h>
#include <string.h>

extern "C" {

bool app_manifest_id_is_valid(const char* id) {
    auto size = strlen(id);
    return size >= 5 && size <= APP_MANIFEST_ID_LENGTH && app_package_manifest_validate_string(id, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.';
    });
}

bool app_manifest_name_is_valid(const char* name) {
    auto size = strlen(name);
    return size >= 2 && size <= APP_MANIFEST_NAME_LENGTH && app_package_manifest_validate_string(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == ' ' || c == '-';
    });
}

bool app_manifest_localised_name_is_valid(const char* name) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(name);
    const auto size = strlen(name);
    if (size == 0 || size > APP_MANIFEST_NAME_LENGTH) {
        return false;
    }
    size_t i = 0;
    while (i < size) {
        const unsigned char lead = bytes[i];
        size_t length;
        uint32_t code_point;
        if (lead < 0x80) {
            // Control characters would garble a label
            if (lead < 0x20 || lead == 0x7F) return false;
            i++;
            continue;
        } else if ((lead & 0xE0) == 0xC0) {
            length = 2;
            code_point = lead & 0x1F;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
            code_point = lead & 0x0F;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
            code_point = lead & 0x07;
        } else {
            return false;
        }
        if (i + length > size) return false;
        for (size_t j = 1; j < length; j++) {
            if ((bytes[i + j] & 0xC0) != 0x80) return false;
            code_point = (code_point << 6) | (bytes[i + j] & 0x3F);
        }
        // Overlong encodings, surrogates, code points beyond Unicode and C1 control characters
        constexpr uint32_t minimums[] = { 0, 0, 0x80, 0x800, 0x10000 };
        if (code_point < minimums[length] || (code_point >= 0xD800 && code_point <= 0xDFFF) || code_point > 0x10FFFF || code_point < 0xA0) {
            return false;
        }
        i += length;
    }
    return true;
}

bool app_manifest_stack_size_is_valid(const char* value) {
    // 10 digits is the maximum decimal width of uint32_t.
    auto size = strlen(value);
    return size > 0 && size <= 10 && app_package_manifest_validate_string(value, [](char c) {
        return std::isdigit(static_cast<unsigned char>(c)) != 0;
    });
}

}
