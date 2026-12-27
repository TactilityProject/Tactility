// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Tree.h>

#include <src/core/lv_obj_class_private.h>

#include <cstdio>
#include <cstring>

namespace tt::app::automatron {

namespace {


const char* stripPrefix(const char* name) {
    if (name == nullptr) {
        return "unknown";
    }
    return strncmp(name, "lv_", 3) == 0 ? name + 3 : name;
}

/** @return whether the text only holds symbols of the Unicode private use area (U+E000 to U+F8FF), which icon fonts use */
bool isIcon(const char* text) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(text);
    while (*bytes != 0) {
        if (*bytes == ' ') {
            bytes++;
        } else if ((bytes[0] == 0xEE || (bytes[0] == 0xEF && bytes[1] >= 0x80 && bytes[1] <= 0xA3)) &&
            (bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80) {
            bytes += 3;
        } else {
            return false;
        }
    }
    return true;
}

bool intersect(lv_area_t& area, const lv_area_t& other) {
    area.x1 = LV_MAX(area.x1, other.x1);
    area.y1 = LV_MAX(area.y1, other.y1);
    area.x2 = LV_MIN(area.x2, other.x2);
    area.y2 = LV_MIN(area.y2, other.y2);
    return area.x1 <= area.x2 && area.y1 <= area.y2;
}

uint32_t hashBytes(uint32_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

}

void treeGetRoots(ObjectList& roots) {
    lv_obj_t* screen = lv_screen_active();
    if (screen != nullptr) {
        roots.push_back(screen);
    }
    lv_obj_t* top = lv_layer_top();
    if (top != nullptr) {
        roots.push_back(top);
    }
}

const char* treeTypeName(const lv_obj_t* object) {
    return stripPrefix(lv_obj_get_class(object)->name);
}

bool treeIsType(const lv_obj_t* object, const char* type) {
    for (const lv_obj_class_t* objectClass = lv_obj_get_class(object); objectClass != nullptr; objectClass = objectClass->base_class) {
        if (objectClass->name != nullptr && strcmp(stripPrefix(objectClass->name), type) == 0) {
            return true;
        }
    }
    return false;
}

const char* treeOwnText(lv_obj_t* object, std::string& buffer) {
    if (treeIsType(object, "label")) {
        return lv_label_get_text(object);
    }
    if (treeIsType(object, "textarea")) {
        return lv_textarea_get_text(object);
    }
    if (treeIsType(object, "checkbox")) {
        return lv_checkbox_get_text(object);
    }
    if (treeIsType(object, "dropdown")) {
        buffer.resize(strlen(lv_dropdown_get_options(object)) + 1);
        lv_dropdown_get_selected_str(object, buffer.data(), static_cast<uint32_t>(buffer.size()));
        return buffer.c_str();
    }
    return nullptr;
}

const char* treeText(lv_obj_t* object, std::string& buffer) {
    const char* text = treeOwnText(object, buffer);
    if (text != nullptr || !lv_obj_is_clickable(object)) {
        return text;
    }
    // Buttons and list items show their text in a child label, often after an icon
    const char* icon = nullptr;
    const uint32_t count = lv_obj_get_child_count(object);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(object, static_cast<int32_t>(i));
        text = treeOwnText(child, buffer);
        if (text == nullptr || text[0] == '\0') {
            continue;
        }
        if (!isIcon(text)) {
            return text;
        }
        if (icon == nullptr) {
            icon = text;
        }
    }
    return icon;
}

bool treeVisibleArea(lv_obj_t* object, lv_area_t* outArea) {
    lv_obj_get_coords(object, outArea);
    for (lv_obj_t* current = object; current != nullptr; current = lv_obj_get_parent(current)) {
        if (lv_obj_is_hidden(current)) {
            return false;
        }
        if (current != object) {
            lv_area_t parentArea;
            lv_obj_get_coords(current, &parentArea);
            if (!intersect(*outArea, parentArea)) {
                return false;
            }
        }
    }
    const lv_area_t display = {
        0,
        0,
        lv_display_get_horizontal_resolution(nullptr) - 1,
        lv_display_get_vertical_resolution(nullptr) - 1
    };
    return intersect(*outArea, display);
}

void treeFillInfo(lv_obj_t* object, ObjectInfo* info) {
    *info = {};
    snprintf(info->type, sizeof(info->type), "%s", treeTypeName(object));
    std::string buffer;
    const char* text = treeText(object, buffer);
    snprintf(info->text, sizeof(info->text), "%s", text != nullptr ? text : "");
    lv_area_t area;
    lv_obj_get_coords(object, &area);
    info->x = area.x1;
    info->y = area.y1;
    info->width = lv_area_get_width(&area);
    info->height = lv_area_get_height(&area);
    info->visible = treeVisibleArea(object, &area);
    info->clickable = lv_obj_is_clickable(object);
    info->checked = lv_obj_has_state(object, LV_STATE_CHECKED);
    info->disabled = lv_obj_has_state(object, LV_STATE_DISABLED);
    info->focused = lv_obj_has_state(object, LV_STATE_FOCUSED);
}

uint32_t treeSignature() {
    ObjectList roots;
    treeGetRoots(roots);
    uint32_t hash = 2166136261u;
    std::string buffer;
    for (lv_obj_t* root : roots) {
        treeWalk(root, [&](lv_obj_t* object) {
            lv_area_t area;
            if (!treeVisibleArea(object, &area)) {
                return true;
            }
            const lv_obj_class_t* objectClass = lv_obj_get_class(object);
            const lv_state_t state = lv_obj_get_state(object);
            hash = hashBytes(hash, &objectClass, sizeof(objectClass));
            hash = hashBytes(hash, &area, sizeof(area));
            // The visible area stays the same when an object scrolls that is larger than its parent
            lv_obj_get_coords(object, &area);
            hash = hashBytes(hash, &area, sizeof(area));
            hash = hashBytes(hash, &state, sizeof(state));
            const char* text = treeOwnText(object, buffer);
            if (text != nullptr) {
                hash = hashBytes(hash, text, strlen(text));
            }
            // Progress bars, sliders and arcs move without a change of their area or text
            int32_t value = 0;
            if (objectClass == &lv_bar_class || objectClass->base_class == &lv_bar_class) {
                value = lv_bar_get_value(object);
            } else if (objectClass == &lv_arc_class) {
                value = lv_arc_get_value(object);
            }
            hash = hashBytes(hash, &value, sizeof(value));
            return true;
        });
    }
    return hash;
}

namespace {

void dumpObject(lv_obj_t* object, int depth, void (*write)(const char*, void*), void* context) {
    ObjectInfo info;
    treeFillInfo(object, &info);
    char line[256];
    int length = snprintf(line, sizeof(line), "%*s%s", depth * 2, "", info.type);
    auto append = [&](const char* format, auto... values) {
        if (length >= 0 && static_cast<size_t>(length) < sizeof(line)) {
            length += snprintf(line + length, sizeof(line) - length, format, values...);
        }
    };
    if (info.text[0] != '\0') {
        append(" \"%s\"", info.text);
    }
    append(" (%d,%d %dx%d)", static_cast<int>(info.x), static_cast<int>(info.y), static_cast<int>(info.width), static_cast<int>(info.height));
    if (!info.visible) append(" hidden");
    if (info.clickable) append(" clickable");
    if (info.checked) append(" checked");
    if (info.disabled) append(" disabled");
    if (info.focused) append(" focused");
    append("\n");
    if (length >= 0 && static_cast<size_t>(length) >= sizeof(line)) {
        line[sizeof(line) - 2] = '\n';
    }
    write(line, context);

    const uint32_t count = lv_obj_get_child_count(object);
    for (uint32_t i = 0; i < count; i++) {
        dumpObject(lv_obj_get_child(object, static_cast<int32_t>(i)), depth + 1, write, context);
    }
}

}

void treeDump(lv_obj_t* root, void (*write)(const char* line, void* context), void* context) {
    dumpObject(root, 0, write, context);
}

} // namespace tt::app::automatron

#endif
