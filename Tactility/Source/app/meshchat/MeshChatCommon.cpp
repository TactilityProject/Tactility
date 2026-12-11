#define L10N_APP "mesh"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/meshchat/MeshChatCommon.h>

#include <app/manager.h>
#include <app/manifest.h>
#include <app/start.h>

#include <lvgl/widgets/card.h>
#include <lvgl/widgets/statusline.h>

#include <tactility/log.h>

namespace tt::app::meshchat {

constexpr auto* TAG = "MeshChat";

/** The padding of the content area that holds the cards */
#define CONTENT_PADDING LV_DPX(4)

void startApp(const char* id, int argc, const char* const argv[]) {
    AppStartContext context;
    if (app_start_context_from_id(id, &context) != ERROR_NONE) {
        LOG_E(TAG, "Failed to find %s", id);
        return;
    }
    app_start_context_set_arguments_ext(&context, argc, argv);
    AppInstanceId instanceId = 0;
    if (app_start_with_context(&context, &instanceId) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s", id);
    }
}

namespace {

/** The Maps app (TactilityApps): it opens at --lat, --lon and --zoom, with a pin there */
constexpr auto* MAPS_APP_ID = "tactility.maps";
constexpr auto* MAPS_ZOOM = "16";
/** Coordinates in a text need this many decimals, so that other numbers aren't taken for them */
constexpr int MIN_COORDINATE_DECIMALS = 3;

bool isDigit(char c) { return c >= '0' && c <= '9'; }

/**
 * Reads a decimal number at text: an optional minus, 1-3 digits, a dot and at least minDecimals
 * decimals (0: the dot and decimals are optional).
 * @return the length read, 0 when there isn't such a number
 */
size_t readDecimal(const char* text, int minDecimals, double& value) {
    size_t i = 0;
    const bool negative = text[i] == '-';
    if (negative) {
        i++;
    }
    const size_t integerStart = i;
    while (isDigit(text[i]) && i - integerStart < 4) {
        i++;
    }
    const size_t integerDigits = i - integerStart;
    if (integerDigits == 0 || integerDigits > 3 || isDigit(text[i])) {
        return 0;
    }
    int decimals = 0;
    if (text[i] == '.') {
        i++;
        while (isDigit(text[i])) {
            i++;
            decimals++;
        }
        if (decimals == 0) {
            i--;   // a dot that ends a sentence
        }
    }
    if (decimals < minDecimals) {
        return 0;
    }
    value = strtod(::std::string(text, i).c_str(), nullptr);
    return i;
}

bool isValidCoordinate(double latitude, double longitude) {
    return latitude >= -90.0 && latitude <= 90.0 && longitude >= -180.0 && longitude <= 180.0;
}

/** Reads "<lat>, <lon>" at text, with any spaces around the comma */
size_t readCoordinates(const char* text, int minDecimals, double& latitude, double& longitude) {
    size_t i = readDecimal(text, minDecimals, latitude);
    if (i == 0) {
        return 0;
    }
    while (text[i] == ' ') {
        i++;
    }
    if (text[i] != ',') {
        return 0;
    }
    i++;
    while (text[i] == ' ') {
        i++;
    }
    const size_t length = readDecimal(text + i, minDecimals, longitude);
    if (length == 0 || !isValidCoordinate(latitude, longitude)) {
        return 0;
    }
    return i + length;
}

} // namespace

bool findChatLocation(const char* text, ChatLocation& location) {
    if (text == nullptr) {
        return false;
    }
    location = {};
    if (strncmp(text, "m:", 2) == 0) {
        const size_t length = readCoordinates(text + 2, 0, location.latitude, location.longitude);
        const char* rest = text + 2 + length;
        if (length > 0 && (*rest == '|' || *rest == '\0')) {
            if (*rest == '|') {
                const char* end = strchr(rest + 1, '|');
                location.label.assign(rest + 1, end != nullptr ? static_cast<size_t>(end - rest - 1) : strlen(rest + 1));
            }
            location.isPin = true;
            return true;
        }
    }
    for (size_t i = 0; text[i] != '\0'; i++) {
        // A number starts here, not in the middle of a word or another number
        const char previous = i > 0 ? text[i - 1] : ' ';
        if (isDigit(previous) || previous == '.' || previous == '-' || ((previous | 0x20) >= 'a' && (previous | 0x20) <= 'z')) {
            continue;
        }
        if (readCoordinates(text + i, MIN_COORDINATE_DECIMALS, location.latitude, location.longitude) > 0) {
            return true;
        }
    }
    return false;
}

::std::string formatCoordinates(double latitude, double longitude) {
    char text[40];
    snprintf(text, sizeof(text), "%.5f, %.5f", latitude, longitude);
    return text;
}

::std::string formatChatLocationPin(double latitude, double longitude, const char* label) {
    char text[48];
    snprintf(text, sizeof(text), "m:%.5f,%.5f|", latitude, longitude);
    ::std::string pin = text;
    // The separator can't be in the label
    for (const char* c = label; c != nullptr && *c != '\0'; c++) {
        pin += *c == '|' ? '/' : *c;
    }
    pin += "|";
    return pin;
}

bool isMapsInstalled() {
    AppManifest manifest {};
    return app_manager_find_manifest(MAPS_APP_ID, &manifest) == ERROR_NONE;
}

void showOnMap(double latitude, double longitude) {
    char lat[24];
    char lon[24];
    snprintf(lat, sizeof(lat), "%.7f", latitude);
    snprintf(lon, sizeof(lon), "%.7f", longitude);
    const char* const argv[] = { "--lat", lat, "--lon", lon, "--zoom", MAPS_ZOOM };
    startApp(MAPS_APP_ID, sizeof(argv) / sizeof(argv[0]), argv);
}

static const char* getNetworkLabel(const char* id) {
    if (strcmp(id, "meshcore") == 0) return "MeshCore";
    if (strcmp(id, "meshtastic") == 0) return "Meshtastic";
    return id;
}

NetworkInfo loadNetworkInfo() {
    NetworkInfo info;
    // A backend and a radio stay selected while mesh is off
    if (mesh_get_state() != MESH_STATE_ON) {
        return info;
    }
    info.running = true;
    char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
    if (mesh_get_backend(id, sizeof(id)) != ERROR_NONE) {
        return info;
    }
    char radio[MESH_NAME_MAX_LENGTH + 1];
    if (mesh_get_radio(radio, sizeof(radio)) != ERROR_NONE) {
        return info;
    }
    const size_t count = mesh_get_radio_count();
    for (size_t i = 0; i < count; i++) {
        char name[MESH_NAME_MAX_LENGTH + 1];
        MeshRadioKind kind;
        if (mesh_get_radio_name(i, name, sizeof(name)) == ERROR_NONE && strcmp(name, radio) == 0 && mesh_get_radio_kind(i, &kind) == ERROR_NONE) {
            char preset[MESH_NAME_MAX_LENGTH + 1] = {};
            // Only Meshtastic shows its preset, such as LongFast. MeshCore's is a region.
            if (strcmp(id, "meshtastic") == 0 && mesh_get_preset(id, preset, sizeof(preset)) == ERROR_NONE && preset[0] != '\0' && strcmp(preset, "Default") != 0) {
                snprintf(info.network, sizeof(info.network), "%s (%s)", getNetworkLabel(id), preset);
            } else {
                snprintf(info.network, sizeof(info.network), "%s", getNetworkLabel(id));
            }
            snprintf(info.modulation, sizeof(info.modulation), "%s", kind == MESH_RADIO_LORA ? "LoRa" : "ESP-NOW");
            break;
        }
    }
    return info;
}

lv_obj_t* createNetworkHeader(lv_obj_t* parent) {
    auto* header = lvgl_statusline_create(parent);
    // Lines up with the cards: the content's padding plus the card's margin, which is the theme's container padding
    auto* probe = lv_obj_create(parent);
    const int32_t cardMargin = lv_obj_get_style_pad_left(probe, LV_PART_MAIN);
    lv_obj_delete(probe);
    lv_obj_set_style_pad_hor(header, CONTENT_PADDING + cardMargin, LV_STATE_DEFAULT);
    return header;
}

void updateNetworkHeader(lv_obj_t* header, const NetworkInfo& info) {
    lv_obj_set_hidden(header, info.running && info.network[0] == '\0');
    if (info.running) {
        lvgl_statusline_set_level(header, LVGL_STATUSLINE_LEVEL_OK);
        lvgl_statusline_set_text(header, (::std::string(info.network) + " · " + info.modulation).c_str());
    } else {
        lvgl_statusline_set_level(header, LVGL_STATUSLINE_LEVEL_WARNING);
        lvgl_statusline_set_text(header, tr("Mesh is off"));
    }
}

lv_obj_t* createContent(lv_obj_t* parent) {
    auto* content = lv_obj_create(parent);
    // The theme's container padding is the margin of the cards, read before it is overridden below
    lv_obj_set_user_data(content, reinterpret_cast<void*>(static_cast<intptr_t>(lv_obj_get_style_pad_left(content, LV_PART_MAIN))));
    lv_obj_set_width(content, LV_PCT(100));
    lv_obj_set_flex_grow(content, 1);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(content, CONTENT_PADDING, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(content, CONTENT_PADDING, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(content, 0, LV_STATE_DEFAULT);
    return content;
}

lv_obj_t* createCard(lv_obj_t* parent) {
    auto* card = lvgl_card_create(parent);
    // A percentage width ignores the margin, so the width is the available width without the margins
    const auto margin = static_cast<int32_t>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(parent)));
    lv_obj_update_layout(parent);
    lv_obj_set_size(card, lv_obj_get_content_width(parent) - 2 * margin, LV_SIZE_CONTENT);
    lv_obj_set_style_margin_all(card, margin, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(card, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(card, 0, LV_STATE_DEFAULT);
    return card;
}


}
