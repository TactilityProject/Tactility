// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/hid.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace {

constexpr uint8_t ITEM_TYPE_MAIN = 0;
constexpr uint8_t ITEM_TYPE_GLOBAL = 1;
constexpr uint8_t ITEM_TYPE_LOCAL = 2;

constexpr uint8_t MAIN_INPUT = 0x8;
constexpr uint8_t MAIN_OUTPUT = 0x9;
constexpr uint8_t MAIN_COLLECTION = 0xA;
constexpr uint8_t MAIN_FEATURE = 0xB;
constexpr uint8_t MAIN_END_COLLECTION = 0xC;

constexpr uint8_t GLOBAL_USAGE_PAGE = 0x0;
constexpr uint8_t GLOBAL_LOGICAL_MIN = 0x1;
constexpr uint8_t GLOBAL_LOGICAL_MAX = 0x2;
constexpr uint8_t GLOBAL_REPORT_SIZE = 0x7;
constexpr uint8_t GLOBAL_REPORT_ID = 0x8;
constexpr uint8_t GLOBAL_REPORT_COUNT = 0x9;
constexpr uint8_t GLOBAL_PUSH = 0xA;
constexpr uint8_t GLOBAL_POP = 0xB;

constexpr uint8_t LOCAL_USAGE = 0x0;
constexpr uint8_t LOCAL_USAGE_MIN = 0x1;
constexpr uint8_t LOCAL_USAGE_MAX = 0x2;

constexpr uint32_t MAIN_FLAG_CONSTANT = 1 << 0;
constexpr uint32_t MAIN_FLAG_VARIABLE = 1 << 1;
constexpr uint32_t MAIN_FLAG_RELATIVE = 1 << 2;

constexpr size_t MAX_USAGES = 16;
constexpr size_t MAX_PUSH_DEPTH = 4;
constexpr size_t MAX_REPORTS = 32;

struct GlobalState {
    uint16_t usage_page = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    uint32_t logical_max_raw = 0;
    uint8_t report_size = 0;
    uint8_t report_id = 0;
    uint16_t report_count = 0;
};

struct LocalState {
    uint32_t usages[MAX_USAGES] = {};
    size_t usage_count = 0;
    // All listed usages, also the ones that didn't fit in usages
    uint16_t listed_count = 0;
    // The descriptor item of the first listed usage
    const uint8_t* first_item = nullptr;
    // The usage page that applies at first_item
    uint16_t first_item_page = 0;
    // The lowest and highest listed usage on the page of the first one
    uint16_t listed_min = 0;
    uint16_t listed_max = 0;
    uint32_t usage_min = 0;
    uint32_t usage_max = 0;
    bool has_min = false;
    bool has_max = false;
};

struct ReportOffset {
    HidReportType type;
    uint8_t report_id;
    uint32_t bits;
};

struct Parser {
    GlobalState global;
    GlobalState stack[MAX_PUSH_DEPTH];
    size_t stack_depth = 0;
    LocalState local;
    ReportOffset offsets[MAX_REPORTS] = {};
    size_t offset_count = 0;
    int depth = 0;
    uint32_t application = 0;
};

int32_t sign_extend(uint32_t value, uint8_t size) {
    switch (size) {
        case 1: return static_cast<int8_t>(value);
        case 2: return static_cast<int16_t>(value);
        default: return static_cast<int32_t>(value);
    }
}

/** Usages of 4 bytes hold their own usage page in the upper 16 bits */
uint32_t extended_usage(const Parser& parser, uint32_t value, uint8_t size) {
    return size == 4 ? value : HID_USAGE_ID(parser.global.usage_page, value);
}

void add_listed_usage(Parser& parser, const uint8_t* item, uint32_t usage) {
    auto& local = parser.local;
    const auto id = static_cast<uint16_t>(usage);
    if (local.usage_count < MAX_USAGES) {
        local.usages[local.usage_count++] = usage;
    }
    if (local.listed_count == 0) {
        local.first_item = item;
        local.first_item_page = parser.global.usage_page;
        local.listed_min = id;
        local.listed_max = id;
    } else if (id != 0 && (usage >> 16) == (local.usages[0] >> 16)) {
        local.listed_min = std::min(local.listed_min, id);
        local.listed_max = std::max(local.listed_max, id);
    }
    local.listed_count++;
}

uint32_t* find_offset(Parser& parser, HidReportType type, uint8_t report_id) {
    for (size_t i = 0; i < parser.offset_count; i++) {
        if (parser.offsets[i].type == type && parser.offsets[i].report_id == report_id) {
            return &parser.offsets[i].bits;
        }
    }
    if (parser.offset_count == MAX_REPORTS) {
        return nullptr;
    }
    parser.offsets[parser.offset_count] = { type, report_id, 0 };
    return &parser.offsets[parser.offset_count++].bits;
}

int32_t logical_max(const GlobalState& global) {
    // A positive range is often written with a maximum like 0xFF in one byte, which is unsigned
    if (global.logical_min >= 0) {
        return static_cast<int32_t>(global.logical_max_raw);
    }
    return global.logical_max;
}

void add_field(HidField* out, size_t max, size_t& count, const HidField& field) {
    if (count < max) {
        out[count] = field;
    }
    count++;
}

/** @return the usage from the list of an array field, or 0 when it's on another usage page than the field */
uint16_t get_listed_usage(const HidField& field, uint16_t index) {
    // The parser found this number of usages, so the list ends before the descriptor does
    const uint8_t* item = field.usage_items;
    uint16_t page = field.usage_items_page;
    while (true) {
        const uint8_t prefix = item[0];
        if (prefix == 0xFE) {
            item += 3 + item[1];
            continue;
        }
        const uint8_t size = (prefix & 0x03) == 3 ? 4 : (prefix & 0x03);
        const uint8_t type = (prefix >> 2) & 0x03;
        const uint8_t tag = prefix >> 4;
        const auto value = static_cast<uint16_t>((size > 0 ? item[1] : 0) | (size > 1 ? item[2] << 8 : 0));
        if (type == ITEM_TYPE_GLOBAL && tag == GLOBAL_USAGE_PAGE) {
            page = value;
        } else if (type == ITEM_TYPE_LOCAL && tag == LOCAL_USAGE && index-- == 0) {
            const uint16_t usage_page = size == 4 ? static_cast<uint16_t>(item[3] | (item[4] << 8)) : page;
            return usage_page == field.usage_page ? value : 0;
        }
        item += 1 + size;
    }
}

void parse_main_data(Parser& parser, HidReportType type, uint32_t flags, HidField* out, size_t max, size_t& count) {
    const auto& global = parser.global;
    const auto& local = parser.local;
    uint32_t* offset = find_offset(parser, type, global.report_id);
    if (offset == nullptr) {
        return;
    }
    const uint32_t start = *offset;
    *offset = start + static_cast<uint32_t>(global.report_size) * global.report_count;

    if ((flags & MAIN_FLAG_CONSTANT) != 0 || global.report_size == 0 || global.report_count == 0) {
        return;
    }

    HidField field = {};
    field.type = type;
    field.report_id = global.report_id;
    field.application = parser.application;
    field.bit_size = global.report_size;
    field.logical_min = global.logical_min;
    field.logical_max = logical_max(global);
    if ((flags & MAIN_FLAG_VARIABLE) != 0) field.flags |= HID_FIELD_FLAG_VARIABLE;
    if ((flags & MAIN_FLAG_RELATIVE) != 0) field.flags |= HID_FIELD_FLAG_RELATIVE;
    if (global.logical_min < 0) field.flags |= HID_FIELD_FLAG_SIGNED;

    const bool has_range = local.has_min || local.has_max;
    if ((flags & MAIN_FLAG_VARIABLE) != 0 && !has_range && local.usage_count > 0) {
        // One field per listed usage. Values past the last usage repeat it.
        for (uint16_t i = 0; i < global.report_count; i++) {
            const uint32_t bit_offset = start + static_cast<uint32_t>(i) * global.report_size;
            if (bit_offset > UINT16_MAX) {
                break;
            }
            uint32_t usage = local.usages[i < local.usage_count ? i : local.usage_count - 1];
            field.usage_page = static_cast<uint16_t>(usage >> 16);
            field.usage_min = static_cast<uint16_t>(usage);
            field.usage_max = field.usage_min;
            field.bit_offset = static_cast<uint16_t>(bit_offset);
            field.count = 1;
            add_field(out, max, count, field);
        }
        return;
    }

    // HidField can't hold the offset
    if (start > UINT16_MAX) {
        return;
    }

    uint32_t first;
    uint32_t last;
    if (has_range) {
        first = local.usage_min;
        last = local.has_max ? local.usage_max : local.usage_min;
    } else if (local.usage_count > 0) {
        first = local.usages[0];
        last = first;
    } else {
        first = HID_USAGE_ID(global.usage_page, 0);
        last = first;
    }
    field.usage_page = static_cast<uint16_t>(first >> 16);
    field.usage_min = static_cast<uint16_t>(first);
    field.usage_max = static_cast<uint16_t>(last);
    if (!has_range && local.listed_count > 0) {
        field.usage_items = local.first_item;
        field.usage_item_count = local.listed_count;
        field.usage_items_page = local.first_item_page;
        field.usage_min = local.listed_min;
        field.usage_max = local.listed_max;
    }
    field.bit_offset = static_cast<uint16_t>(start);
    field.count = global.report_count;
    add_field(out, max, count, field);
}

size_t parse(Parser& parser, const uint8_t* descriptor, size_t length, HidField* out_fields, size_t max_fields) {
    size_t count = 0;
    size_t i = 0;

    while (i < length) {
        const uint8_t* item = descriptor + i;
        const uint8_t prefix = descriptor[i++];
        if (prefix == 0xFE) {
            // Long item: data size, tag, data
            if (i + 1 >= length) break;
            i += 2 + descriptor[i];
            continue;
        }
        const uint8_t size = (prefix & 0x03) == 3 ? 4 : (prefix & 0x03);
        const uint8_t type = (prefix >> 2) & 0x03;
        const uint8_t tag = (prefix >> 4) & 0x0F;
        if (i + size > length) break;
        uint32_t value = 0;
        for (uint8_t b = 0; b < size; b++) {
            value |= static_cast<uint32_t>(descriptor[i++]) << (8 * b);
        }

        if (type == ITEM_TYPE_MAIN) {
            switch (tag) {
                case MAIN_INPUT:
                    parse_main_data(parser, HID_REPORT_INPUT, value, out_fields, max_fields, count);
                    break;
                case MAIN_OUTPUT:
                    parse_main_data(parser, HID_REPORT_OUTPUT, value, out_fields, max_fields, count);
                    break;
                case MAIN_FEATURE:
                    parse_main_data(parser, HID_REPORT_FEATURE, value, out_fields, max_fields, count);
                    break;
                case MAIN_COLLECTION:
                    if (parser.depth == 0) {
                        parser.application = parser.local.usage_count > 0 ? parser.local.usages[0] : HID_USAGE_ID(parser.global.usage_page, 0);
                    }
                    parser.depth++;
                    break;
                case MAIN_END_COLLECTION:
                    if (parser.depth > 0) parser.depth--;
                    if (parser.depth == 0) parser.application = 0;
                    break;
                default:
                    break;
            }
            parser.local = {};
        } else if (type == ITEM_TYPE_GLOBAL) {
            auto& global = parser.global;
            switch (tag) {
                case GLOBAL_USAGE_PAGE: global.usage_page = static_cast<uint16_t>(value); break;
                case GLOBAL_LOGICAL_MIN: global.logical_min = sign_extend(value, size); break;
                case GLOBAL_LOGICAL_MAX:
                    global.logical_max = sign_extend(value, size);
                    global.logical_max_raw = value;
                    break;
                case GLOBAL_REPORT_SIZE: global.report_size = static_cast<uint8_t>(value); break;
                case GLOBAL_REPORT_ID: global.report_id = static_cast<uint8_t>(value); break;
                case GLOBAL_REPORT_COUNT: global.report_count = static_cast<uint16_t>(value); break;
                case GLOBAL_PUSH:
                    if (parser.stack_depth < MAX_PUSH_DEPTH) parser.stack[parser.stack_depth++] = global;
                    break;
                case GLOBAL_POP:
                    if (parser.stack_depth > 0) global = parser.stack[--parser.stack_depth];
                    break;
                default:
                    break;
            }
        } else if (type == ITEM_TYPE_LOCAL) {
            auto& local = parser.local;
            switch (tag) {
                case LOCAL_USAGE:
                    add_listed_usage(parser, item, extended_usage(parser, value, size));
                    break;
                case LOCAL_USAGE_MIN:
                    local.usage_min = extended_usage(parser, value, size);
                    local.has_min = true;
                    break;
                case LOCAL_USAGE_MAX:
                    local.usage_max = extended_usage(parser, value, size);
                    local.has_max = true;
                    break;
                default:
                    break;
            }
        }
    }
    return count;
}

} // namespace

extern "C" {

size_t hid_descriptor_parse(const uint8_t* descriptor, size_t length, HidField* out_fields, size_t max_fields) {
    Parser parser;
    return parse(parser, descriptor, length, out_fields, max_fields);
}

size_t hid_descriptor_get_report_length(const uint8_t* descriptor, size_t length, HidReportType type, uint8_t report_id) {
    Parser parser;
    parse(parser, descriptor, length, nullptr, 0);
    for (size_t i = 0; i < parser.offset_count; i++) {
        if (parser.offsets[i].type == type && parser.offsets[i].report_id == report_id) {
            return (parser.offsets[i].bits + 7) / 8;
        }
    }
    return 0;
}

bool hid_descriptor_uses_report_ids(const uint8_t* descriptor, size_t length) {
    size_t i = 0;
    while (i < length) {
        const uint8_t prefix = descriptor[i++];
        if (prefix == 0xFE) {
            if (i + 1 >= length) break;
            i += 2 + descriptor[i];
            continue;
        }
        // Global item Report ID
        if ((prefix & 0xFC) == 0x84) {
            return true;
        }
        i += (prefix & 0x03) == 3 ? 4 : (prefix & 0x03);
    }
    return false;
}

int32_t hid_field_get_value(const HidField* field, const uint8_t* report, size_t length, uint16_t index) {
    const uint32_t bit_start = field->bit_offset + static_cast<uint32_t>(index) * field->bit_size;
    const uint8_t bits = field->bit_size > 32 ? 32 : field->bit_size;
    if (index >= field->count || bits == 0 || (bit_start + bits + 7) / 8 > length) {
        return 0;
    }
    uint32_t value = 0;
    for (uint8_t b = 0; b < bits; b++) {
        const uint32_t bit = bit_start + b;
        if ((report[bit / 8] >> (bit % 8)) & 1) {
            value |= 1U << b;
        }
    }
    if ((field->flags & HID_FIELD_FLAG_SIGNED) != 0 && bits < 32 && (value & (1U << (bits - 1))) != 0) {
        value |= ~((1U << bits) - 1);
    }
    return static_cast<int32_t>(value);
}

uint16_t hid_field_get_usage(const HidField* field, uint16_t index, int32_t value) {
    if ((field->flags & HID_FIELD_FLAG_VARIABLE) != 0) {
        const uint32_t usage = static_cast<uint32_t>(field->usage_min) + index;
        return static_cast<uint16_t>(usage > field->usage_max ? field->usage_max : usage);
    }
    if (value < field->logical_min || value > field->logical_max) {
        return 0;
    }
    const uint32_t position = static_cast<uint32_t>(value - field->logical_min);
    if (field->usage_items != nullptr) {
        return position < field->usage_item_count ? get_listed_usage(*field, static_cast<uint16_t>(position)) : 0;
    }
    const uint32_t usage = static_cast<uint32_t>(field->usage_min) + position;
    return usage > field->usage_max ? 0 : static_cast<uint16_t>(usage);
}

} // extern "C"
