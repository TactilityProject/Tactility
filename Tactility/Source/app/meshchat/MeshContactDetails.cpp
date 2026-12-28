#define L10N_APP "mesh"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/meshchat/MeshChatCommon.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <mesh/mesh.h>

#include <tactility/check.h>
#include <tactility/log.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/time.h>

#include <lvgl/lvgl.h>
#include <lvgl/widgets/list.h>
#include <lvgl/widgets/toolbar.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <string>

namespace tt::app::meshchat {

extern const ::AppManifest contactDetailsManifest;

namespace {

constexpr auto* TAG = "MeshContactDetails";
constexpr size_t CONTACT_LIMIT = 64;
constexpr size_t NODE_LIMIT = 128;

struct Context {
    uint32_t appInstanceId;
    WindowId window = 0;
    MeshAddress address {};
    TaskEventGroup* eventGroup = nullptr;
    /** Signaled by the request button */
    uint32_t requestBit = 0;
    /** Signaled by the "Show on map" button */
    uint32_t mapBit = 0;
    /** Signaled by the sharing switches, which stored the permissions in sharingRequest first */
    uint32_t sharingBit = 0;
    ::std::atomic<uint32_t> sharingRequest { 0 };
    /** One line per fact. Filled by the app's task, shown by updateWidgets(). */
    tt::std::vector<tt::std::string> lines;
    /** Whether the network supports telemetry, and the lines that describe the contact's telemetry */
    bool telemetrySupported = false;
    tt::std::vector<tt::std::string> telemetryLines;
    /** The contact's last known location, in degrees times 10^7, when it has one and Maps is installed */
    bool canShowOnMap = false;
    int32_t latitude = 0;
    int32_t longitude = 0;
    /** The location of the "Show on map" button that is shown, which stays valid until the widgets are made again */
    int32_t shownLatitude = 0;
    int32_t shownLongitude = 0;
    /** The location of the last press of the button, taken by the app's task. Changed under the LVGL lock. */
    bool mapPending = false;
    int32_t pendingLatitude = 0;
    int32_t pendingLongitude = 0;
    /** What this node shares with the contact, and whether sharing is enabled at all */
    uint32_t sharing = 0;
    bool sharingEnabled = false;
    // Valid while the window is shown
    lv_obj_t* content = nullptr;
};

::std::string formatElapsed(uint64_t seconds) {
    using i18n::format;
    if (seconds < 60) {
        return format(tr("{} s ago"), { ::std::to_string(seconds) });
    }
    if (seconds < 3600) {
        return format(tr("{} min ago"), { ::std::to_string(seconds / 60) });
    }
    return format(tr("{} h ago"), { ::std::to_string(seconds / 3600) });
}

::std::string formatAge(uint64_t thenMs) {
    const uint64_t nowMs = get_micros_since_boot() / 1000;
    return formatElapsed(nowMs > thenMs ? (nowMs - thenMs) / 1000 : 0);
}

/** The hashes like "a1,b2,c3" */
::std::string formatPath(const MeshContactPath& path) {
    ::std::string text;
    char hex[3];
    for (size_t hop = 0; hop < path.hop_count; hop++) {
        if (hop > 0) {
            text += ",";
        }
        for (size_t i = 0; i < path.hash_size; i++) {
            snprintf(hex, sizeof(hex), "%02x", path.hops[hop * path.hash_size + i]);
            text += hex;
        }
    }
    return text;
}

/** Queries the service thread, so it's called without the LVGL lock */
void buildLines(Context* ctx, tt::std::vector<tt::std::string>& lines) {
    using i18n::format;
    auto add = [&lines](const ::std::string& line) { lines.push_back(line.c_str()); };

    tt::std::vector<MeshContact> contacts(CONTACT_LIMIT);
    size_t contactCount = 0;
    if (mesh_get_contacts(contacts.data(), CONTACT_LIMIT, &contactCount) != ERROR_NONE) {
        add(getNotReadyText());
        return;
    }
    const MeshContact* contact = nullptr;
    for (size_t i = 0; i < contactCount; i++) {
        if (contacts[i].address.length == ctx->address.length && memcmp(contacts[i].address.bytes, ctx->address.bytes, ctx->address.length) == 0) {
            contact = &contacts[i];
        }
    }
    add(format(tr("Name: {}"), { contact != nullptr ? contact->name : "?" }));
    add(format(tr("Public key: {}"), { addressToHex(ctx->address) }));

    MeshContactPath path {};
    const error_t pathResult = mesh_get_contact_path(&ctx->address, &path);
    if (pathResult == ERROR_NONE) {
        add(format(path.manual ? tr("Path (set by you): {}") : tr("Path (learned): {}"), { formatPath(path) }));
    } else if (pathResult == ERROR_NOT_FOUND) {
        add(tr("Path: none, messages are flooded"));
    }

    tt::std::vector<MeshNode> nodes(NODE_LIMIT);
    size_t nodeCount = 0;
    if (mesh_get_nodes(nodes.data(), NODE_LIMIT, &nodeCount) != ERROR_NONE) {
        nodeCount = 0;
    }
    const MeshNode* node = nullptr;
    for (size_t i = 0; i < nodeCount; i++) {
        if (nodes[i].address.length == ctx->address.length && memcmp(nodes[i].address.bytes, ctx->address.bytes, ctx->address.length) == 0) {
            node = &nodes[i];
        }
    }
    if (node != nullptr && node->last_advert_ms != 0) {
        add(format(tr("Last advert heard: {}"), { formatAge(node->last_advert_ms) }));
    } else {
        add(tr("Last advert heard: not since start"));
    }
    if (node != nullptr) {
        add(format(tr("Last heard: {}"), { formatAge(node->last_heard_ms) }));
        const ::std::string rssi = ::std::to_string(static_cast<int>(::std::lround(node->rssi)));
        if (::std::isnan(node->snr)) {
            add(format(tr("Signal: {} dBm"), { rssi }));
        } else {
            add(format(tr("Signal: {} dBm, {} dB"), { rssi, ::std::to_string(static_cast<int>(::std::lround(node->snr))) }));
        }
    }
}

/** @a value divided by 10^@a decimals, as text. Integer math, because printing floats needs a lot of stack. */
::std::string formatDecimal(int64_t value, int decimals) {
    int64_t divisor = 1;
    for (int i = 0; i < decimals; i++) {
        divisor *= 10;
    }
    const int64_t magnitude = ::std::llabs(value);
    char text[32];
    snprintf(text, sizeof(text), "%s%lld.%0*lld", value < 0 ? "-" : "", static_cast<long long>(magnitude / divisor), decimals,
        static_cast<long long>(magnitude % divisor));
    return text;
}

/** Status is the state of the last request, which comes first */
void buildTelemetryLines(Context* ctx, const char* status, tt::std::vector<tt::std::string>& lines, MeshTelemetry& telemetry) {
    using i18n::format;
    auto add = [&lines](const ::std::string& line) { lines.push_back(line.c_str()); };
    if (status != nullptr) {
        add(status);
    }
    if (mesh_get_telemetry(&ctx->address, &telemetry) != ERROR_NONE) {
        telemetry.fields = 0;
        if (status == nullptr) {
            add(tr("No telemetry received yet"));
        }
        return;
    }
    const int64_t now = static_cast<int64_t>(time(nullptr));
    if (telemetry.received_time != 0 && now >= telemetry.received_time) {
        add(format(tr("Received: {}"), { formatElapsed(static_cast<uint64_t>(now - telemetry.received_time)) }));
    }
    if (telemetry.fields & MESH_TELEMETRY_LOCATION) {
        add(format(tr("Location: {}, {}"), { formatDecimal(telemetry.latitude / 100, 5), formatDecimal(telemetry.longitude / 100, 5) }));
    }
    if (telemetry.fields & MESH_TELEMETRY_ALTITUDE) {
        add(format(tr("Altitude: {} m"), { ::std::to_string(telemetry.altitude) }));
    }
    const bool hasLevel = (telemetry.fields & MESH_TELEMETRY_BATTERY_LEVEL) != 0;
    const bool hasVoltage = (telemetry.fields & MESH_TELEMETRY_BATTERY_VOLTAGE) != 0;
    const ::std::string voltage = formatDecimal(telemetry.battery_millivolts / 10, 2);
    if (hasLevel && hasVoltage) {
        add(format(tr("Battery: {}%, {} V"), { ::std::to_string(telemetry.battery_level), voltage }));
    } else if (hasLevel) {
        add(format(tr("Battery: {}%"), { ::std::to_string(telemetry.battery_level) }));
    } else if (hasVoltage) {
        add(format(tr("Battery: {} V"), { voltage }));
    }
    if (telemetry.fields & MESH_TELEMETRY_TEMPERATURE) {
        add(format(tr("Temperature: {} °C"), { formatDecimal(telemetry.temperature, 1) }));
    }
    if (telemetry.fields & MESH_TELEMETRY_HUMIDITY) {
        add(format(tr("Humidity: {}%"), { formatDecimal(telemetry.humidity, 1) }));
    }
    if (telemetry.fields & MESH_TELEMETRY_PRESSURE) {
        add(format(tr("Pressure: {} hPa"), { formatDecimal(telemetry.pressure / 10, 1) }));
    }
}

/** The lines are built first, as the window can be rebuilt on another thread while this one reads the service */
void loadLines(Context* ctx, const char* telemetryStatus = nullptr) {
    tt::std::vector<tt::std::string> lines;
    buildLines(ctx, lines);
    const bool telemetrySupported = mesh_supports(MESH_FEATURE_TELEMETRY);
    tt::std::vector<tt::std::string> telemetryLines;
    MeshTelemetry telemetry {};
    if (telemetrySupported) {
        buildTelemetryLines(ctx, telemetryStatus, telemetryLines, telemetry);
    }
    // Only offered when Maps is installed, which can be any time
    const bool canShowOnMap = (telemetry.fields & MESH_TELEMETRY_LOCATION) != 0 && isMapsInstalled();
    // Reads the stored choices once, so it's done here and not on the LVGL thread
    const uint32_t sharing = mesh_get_contact_telemetry_sharing(&ctx->address);
    const bool sharingEnabled = mesh_is_telemetry_sharing_enabled();
    lvgl_lock();
    ctx->lines = ::std::move(lines);
    ctx->telemetrySupported = telemetrySupported;
    ctx->telemetryLines = ::std::move(telemetryLines);
    ctx->canShowOnMap = canShowOnMap;
    ctx->latitude = telemetry.latitude;
    ctx->longitude = telemetry.longitude;
    ctx->sharing = sharing;
    ctx->sharingEnabled = sharingEnabled;
    lvgl_unlock();
}

void onRequestPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    // Requesting waits for the service thread, which the app's own thread does
    task_event_group_signal(ctx->eventGroup, ctx->requestBit);
}

void onShowOnMapPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingLatitude = ctx->shownLatitude;
    ctx->pendingLongitude = ctx->shownLongitude;
    ctx->mapPending = true;
    task_event_group_signal(ctx->eventGroup, ctx->mapBit);
}

/** The switch is part of the row's button, which toggles it, so keys don't toggle it by moving the focus */
void onSharingRowPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* row = lv_event_get_current_target_obj(event);
    const auto permission = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row)));
    uint32_t sharing = ctx->sharing ^ permission;
    // The location is only shared together with the telemetry
    if ((sharing & MESH_TELEMETRY_PERMISSION_BASE) == 0) {
        sharing = 0;
    }
    ctx->sharing = sharing;
    ctx->sharingRequest = sharing;
    // Storing the choice is a file operation, which the app's own thread does
    task_event_group_signal(ctx->eventGroup, ctx->sharingBit);
}

/** Requires the LVGL lock */
void addSharingRow(Context* ctx, lv_obj_t* card, const char* title, uint32_t permission, bool enabled) {
    auto* row = lvgl_list_add_button(card, nullptr, title);
    lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<uintptr_t>(permission)));
    lv_obj_add_event_cb(row, onSharingRowPressed, LV_EVENT_SHORT_CLICKED, ctx);
    lv_obj_set_state(row, LV_STATE_DISABLED, !enabled);
    if (auto* label = lv_obj_get_child(row, -1)) {
        lv_obj_set_flex_grow(label, 1);
    }
    auto* toggle = lv_switch_create(row);
    lv_obj_set_clickable(toggle, false);
    if (lv_obj_get_group(toggle) != nullptr) {
        lv_group_remove_obj(toggle);
    }
    lv_obj_set_state(toggle, LV_STATE_CHECKED, (ctx->sharing & permission) != 0);
    lv_obj_set_state(toggle, LV_STATE_DISABLED, !enabled);
}

void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

/** Requires the LVGL lock */
void updateWidgets(Context* ctx) {
    const int32_t scrollY = lv_obj_get_scroll_y(ctx->content);
    lv_obj_clean(ctx->content);
    auto* list = createCard(ctx->content);
    for (const auto& line : ctx->lines) {
        lvgl_list_add_text(list, line.c_str());
    }
    lvgl_list_hide_last_divider(list);

    if (ctx->telemetrySupported) {
        auto* telemetry = createCard(ctx->content);
        for (const auto& line : ctx->telemetryLines) {
            lvgl_list_add_text(telemetry, line.c_str());
        }
        if (ctx->canShowOnMap) {
            ctx->shownLatitude = ctx->latitude;
            ctx->shownLongitude = ctx->longitude;
            auto* map = lvgl_list_add_button(telemetry, LV_SYMBOL_GPS, tr("Show on map"));
            lv_obj_add_event_cb(map, onShowOnMapPressed, LV_EVENT_SHORT_CLICKED, ctx);
        }
        auto* request = lvgl_list_add_button(telemetry, LV_SYMBOL_REFRESH, tr("Request telemetry"));
        lv_obj_add_event_cb(request, onRequestPressed, LV_EVENT_SHORT_CLICKED, ctx);
        lvgl_list_hide_last_divider(telemetry);

        auto* sharing = createCard(ctx->content);
        addSharingRow(ctx, sharing, tr("Share my telemetry"), MESH_TELEMETRY_PERMISSION_BASE, true);
        addSharingRow(ctx, sharing, tr("Share my location"), MESH_TELEMETRY_PERMISSION_LOCATION, (ctx->sharing & MESH_TELEMETRY_PERMISSION_BASE) != 0);
        if (!ctx->sharingEnabled) {
            lvgl_list_add_text(sharing, tr("Sharing is turned off in the mesh settings"));
        }
        lvgl_list_hide_last_divider(sharing);
    }
    lv_obj_update_layout(ctx->content);
    lv_obj_scroll_to_y(ctx->content, scrollY, LV_ANIM_OFF);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Details"));
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_LEFT, onBackPressed, ctx);

    ctx->content = createContent(parent);
    updateWidgets(ctx);
}

/**
 * Starts an update of the widgets, or builds them when they don't exist yet, which shows the current state.
 * @return true when the caller has to update the widgets and call window_manager_end()
 */
bool beginUpdate(Context* ctx) {
    WindowContent content {};
    if (!window_manager_begin(ctx->window, &content)) {
        return false;
    }
    if (content.is_new) {
        createWidgets(content.root, ctx);
        window_manager_end(ctx->window);
        return false;
    }
    return true;
}

/** Builds the widgets when the window is shown and has none yet */
void buildWindow(Context* ctx) {
    if (beginUpdate(ctx)) {
        window_manager_end(ctx->window);
    }
}

int32_t appMain(int argc, char* argv[]) {
    Context ctx {};
    ctx.appInstanceId = app_scheduler_current_app_id();
    if (argc < 1 || !hexToAddress(argv[0], &ctx.address)) {
        return 1;
    }

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    ctx.eventGroup = &eventGroup;
    check(task_event_group_claim_bit(&eventGroup, &ctx.requestBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx.sharingBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx.mapBit) == ERROR_NONE);

    AppEventSubscription appEvents {};
    check(app_event_subscribe(&appEvents, &eventGroup) == ERROR_NONE);
    MeshEventSubscription meshEvents {};
    check(mesh_event_subscribe(&meshEvents, &eventGroup) == ERROR_NONE);

    loadLines(&ctx);
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(ctx.appInstanceId, &eventGroup, &ctx.window, nullptr) != ERROR_NONE;

    // Shown above the telemetry until it arrives
    ::std::string telemetryStatus;
    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&eventGroup, &flags, portMAX_DELAY);
        buildWindow(&ctx);

        bool changed = false;
        if (flags & ctx.requestBit) {
            const error_t error = mesh_request_telemetry(&ctx.address);
            if (error == ERROR_NONE) {
                telemetryStatus = tr("Requested, waiting for an answer");
            } else if (error == ERROR_INVALID_STATE) {
                telemetryStatus = getNotReadyText();
            } else {
                telemetryStatus = tr("Couldn't send the request");
            }
            changed = true;
        }
        if (flags & ctx.mapBit) {
            lvgl_lock();
            const bool pending = ctx.mapPending;
            const int32_t latitude = ctx.pendingLatitude;
            const int32_t longitude = ctx.pendingLongitude;
            ctx.mapPending = false;
            lvgl_unlock();
            if (pending) {
                showOnMap(latitude / 1e7, longitude / 1e7);
            }
        }
        if (flags & ctx.sharingBit) {
            if (mesh_set_contact_telemetry_sharing(&ctx.address, ctx.sharingRequest) != ERROR_NONE) {
                LOG_E(TAG, "Failed to store what is shared with the contact");
            }
            changed = true;
        }
        MeshEvent meshEvent {};
        while (mesh_event_poll(&meshEvents, &meshEvent) == ERROR_NONE) {
            changed |= meshEvent.type == MESH_EVENT_NODE || meshEvent.type == MESH_EVENT_CONTACT || meshEvent.type == MESH_EVENT_STATE;
            if (meshEvent.type == MESH_EVENT_TELEMETRY && meshEvent.frame.from.length == ctx.address.length &&
                memcmp(meshEvent.frame.from.bytes, ctx.address.bytes, ctx.address.length) == 0) {
                telemetryStatus.clear();
                changed = true;
            }
        }

        AppEvent event {};
        while (app_event_poll(&appEvents, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }

        if (changed && !shouldClose) {
            loadLines(&ctx, telemetryStatus.empty() ? nullptr : telemetryStatus.c_str());
            if (beginUpdate(&ctx)) {
                updateWidgets(&ctx);
                window_manager_end(ctx.window);
            }
        }
    }

    window_manager_close(ctx.window);
    check(mesh_event_unsubscribe(&meshEvents) == ERROR_NONE);
    check(app_event_unsubscribe(&appEvents) == ERROR_NONE);
    task_event_group_destruct(&eventGroup);
    return 0;
}

} // namespace

extern const ::AppManifest contactDetailsManifest = {
    .id = CONTACT_DETAILS_APP_ID,
    .name = "Mesh Contact Details",
    .category = APP_CATEGORY_USER,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace tt::app::meshchat
