
#define L10N_APP "i2cscanner"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/i2cscanner/I2cHelpers.h>
#include <Tactility/app/i2cscanner/I2cScannerPrivate.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/paths.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>
#include <tactility/preferences.h>

#include <string>
#include <vector>

#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/chip.h>

namespace tt::app::i2cscanner {

extern const ::AppManifest manifest;

namespace {

constexpr auto* TAG = "I2cScanner";

struct Context {
    uint32_t appInstanceId;

    // The members below are guarded by the LVGL lock
    ScanState scanState = ScanStateInitial;
    std::vector<std::string> portNames;
    int32_t selectedBus = 0;
    std::vector<uint8_t> scannedAddresses;
    /** Row and column sizes of the results grid, which must outlive the grid layout */
    std::vector<int32_t> gridRows;
    std::vector<int32_t> gridColumns;
    // Valid while the window is shown. The chips only exist when there are I2C interfaces.
    lv_obj_t* chipsRow = nullptr;
    lv_obj_t* scanListWidget = nullptr;

    TaskEventGroup* eventGroup = nullptr;
    /** Signaled when a chip was pressed, to scan the selected bus on the app's task */
    uint32_t scanBit = 0;

    WindowId window = 0;
    /** Signaled when the window is shown or hidden */
    uint32_t windowBit = 0;
};

#define PREFERENCES_BUS_INDEX_KEY "bus"

bool getPreferencesPath(std::string& outPath) {
    char root[128];
    if (app_paths_get_user_data_directory(manifest.id, root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    outPath = std::string(root) + "/i2c_scanner.properties";
    return true;
}

void setLastBusIndex(int32_t index) {
    std::string path;
    if (!getPreferencesPath(path)) {
        return;
    }
    Preferences* prefs = preferences_open(path.c_str());
    if (prefs == nullptr) {
        return;
    }
    preferences_put_int32(prefs, PREFERENCES_BUS_INDEX_KEY, index);
    preferences_close(prefs);
}

int32_t getLastBusIndex() {
    std::string path;
    if (!getPreferencesPath(path)) {
        return 0;
    }
    Preferences* prefs = preferences_open(path.c_str());
    if (prefs == nullptr) {
        return 0;
    }
    int32_t index = 0;
    preferences_opt_int32(prefs, PREFERENCES_BUS_INDEX_KEY, &index);
    preferences_close(prefs);
    return index;
}

/** The names of the devicetree devices on the bus at the given address, separated by commas */
std::string getDeviceNames(struct Device* port, uint8_t address) {
    struct Search {
        uint8_t address;
        std::string names;
    } search = { address, "" };
    device_for_each_child(port, &search, [](struct Device* child, void* context) {
        auto* search = static_cast<Search*>(context);
        if (child->address == search->address) {
            if (!search->names.empty()) {
                search->names += ", ";
            }
            search->names += child->name;
        }
        return true;
    });
    return search.names;
}

// A disturbed probe can report a device that isn't there, while a real device acknowledges every probe
constexpr int PROBE_COUNT = 3;

bool hasDeviceAt(struct Device* port, uint8_t address) {
    for (int i = 0; i < PROBE_COUNT; i++) {
        if (i2c_controller_has_device_at_address(port, address, 10 / portTICK_PERIOD_MS) != ERROR_NONE) {
            return false;
        }
    }
    return true;
}

/** Requires the LVGL lock */
void updateViews(Context* ctx) {
    if (ctx->scanListWidget == nullptr) {
        return;
    }

    // The bus can't change while it is scanned
    const bool scanning = ctx->scanState == ScanStateScanning;
    if (ctx->chipsRow != nullptr) {
        const uint32_t chip_count = lv_obj_get_child_count(ctx->chipsRow);
        for (uint32_t i = 0; i < chip_count; i++) {
            auto* chip = lv_obj_get_child(ctx->chipsRow, static_cast<int32_t>(i));
            lv_obj_set_state(chip, LV_STATE_CHECKED, static_cast<int32_t>(i) == ctx->selectedBus);
            lv_obj_set_state(chip, LV_STATE_DISABLED, scanning);
        }
    }

    lv_obj_clean(ctx->scanListWidget);
    if (ctx->scanState == ScanStateStopped) {
        lv_obj_set_hidden(ctx->scanListWidget, false);

        // A grid with the title in the first row, then an address and the devicetree device names per row
        const size_t count = ctx->scannedAddresses.size();
        ctx->gridColumns = { LV_GRID_CONTENT, LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST };
        ctx->gridRows.assign(count + 1, LV_GRID_CONTENT);
        ctx->gridRows.push_back(LV_GRID_TEMPLATE_LAST);
        lv_obj_set_grid_dsc_array(ctx->scanListWidget, ctx->gridColumns.data(), ctx->gridRows.data());

        auto* title = lv_label_create(ctx->scanListWidget);
        lv_obj_set_grid_cell(title, LV_GRID_ALIGN_START, 0, 2, LV_GRID_ALIGN_CENTER, 0, 1);
        if (count == 0) {
            lv_label_set_text(title, tr("No devices found"));
        } else {
            lv_label_set_text(title, i18n::format(count == 1 ? tr("{} device found") : tr("{} devices found"), { std::to_string(count) }).c_str());
        }
        Device* port = nullptr;
        if (static_cast<size_t>(ctx->selectedBus) < ctx->portNames.size()) {
            device_get_by_name(ctx->portNames[ctx->selectedBus].c_str(), &port);
        }
        for (size_t i = 0; i < count; i++) {
            const uint8_t address = ctx->scannedAddresses[i];
            const auto row = static_cast<int32_t>(i + 1);
            auto* address_label = lv_label_create(ctx->scanListWidget);
            lv_label_set_text(address_label, getAddressText(address).c_str());
            // Keys and encoders move through the addresses, which scrolls the results into view
            lv_obj_set_clickable(address_label, true);
            lv_obj_set_grid_cell(address_label, LV_GRID_ALIGN_START, 0, 1, LV_GRID_ALIGN_START, row, 1);

            auto* names_label = lv_label_create(ctx->scanListWidget);
            lv_label_set_long_mode(names_label, LV_LABEL_LONG_MODE_WRAP);
            lv_label_set_text(names_label, port != nullptr ? getDeviceNames(port, address).c_str() : "");
            lv_obj_set_grid_cell(names_label, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_START, row, 1);
        }
        if (port != nullptr) {
            device_put(port);
        }
    } else {
        lv_obj_set_hidden(ctx->scanListWidget, true);
    }
}

/** Handles the events of the app, also between the probes of a scan */
bool isCloseRequested(AppEventSubscription* subscription) {
    AppEvent event {};
    while (app_event_poll(subscription, &event) == ERROR_NONE) {
        if (event.type == APP_EVENT_CLOSE) {
            return true;
        }
    }
    return false;
}

// region Callbacks

void onChipPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* chip = lv_event_get_target_obj(event);
    ctx->selectedBus = static_cast<int32_t>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(chip)));
    task_event_group_signal(ctx->eventGroup, ctx->scanBit);
}

// endregion Callbacks

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    window_manager_toolbar_create(parent, ctx->appInstanceId, "I2C Scanner");

    auto* main_wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(main_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(main_wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(main_wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(main_wrapper, 1);

    const auto& port_names = ctx->portNames;
    if (port_names.empty()) {
        lv_obj_set_flex_align(main_wrapper, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        auto* label = lv_label_create(main_wrapper);
        lv_obj_set_width(label, LV_PCT(100));
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, LV_STATE_DEFAULT);
        lv_label_set_text(label, tr("I2C interface not available"));
        return;
    }

    // Also shown for a single bus, as pressing a chip scans its bus again. Centered while the chips fit, and scrollable when they don't.
    lv_obj_set_flex_align(main_wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    auto* chips_row = lv_obj_create(main_wrapper);
    lv_obj_set_size(chips_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(chips_row, LV_PCT(100), LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(chips_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_scroll_dir(chips_row, LV_DIR_HOR);
    lv_obj_set_style_border_width(chips_row, 0, LV_STATE_DEFAULT);
    // The chips' margins leave room for their focus rings and space them apart
    lv_obj_set_style_pad_all(chips_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(chips_row, 0, LV_STATE_DEFAULT);
    for (size_t i = 0; i < port_names.size(); i++) {
        auto* chip = lvgl_chip_create(chips_row);
        lv_label_set_text(lv_label_create(chip), port_names[i].c_str());
        lv_obj_set_user_data(chip, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(chip, onChipPressed, LV_EVENT_SHORT_CLICKED, ctx);
    }
    lvgl_grid_navigation_add(chips_row);
    ctx->chipsRow = chips_row;

    auto* scan_list = lvgl_card_create(main_wrapper);
    lv_obj_set_size(scan_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_layout(scan_list, LV_LAYOUT_GRID);
    lvgl_grid_navigation_add(scan_list);
    lv_obj_set_hidden(scan_list, true);
    ctx->scanListWidget = scan_list;

    updateViews(ctx);
}

void updateWindow(Context* ctx) {
    WindowContent content {};
    if (window_manager_begin(ctx->window, &content)) {
        if (content.is_new) {
            createWidgets(content.root, ctx);
        } else {
            updateViews(ctx);
        }
        window_manager_end(ctx->window);
    }
}

/**
 * Scans the selected bus on the app's task.
 * @return false when the app must close
 */
bool scan(Context* ctx, AppEventSubscription* subscription) {
    lvgl_lock();
    const int32_t bus = ctx->selectedBus;
    const std::string port_name = static_cast<size_t>(bus) < ctx->portNames.size() ? ctx->portNames[bus] : "";
    ctx->scanState = ScanStateScanning;
    ctx->scannedAddresses.clear();
    lvgl_unlock();
    updateWindow(ctx);

    setLastBusIndex(bus);

    std::vector<uint8_t> addresses;
    bool close = false;
    Device* port = nullptr;
    if (device_get_by_name(port_name.c_str(), &port) != ERROR_NONE) {
        LOG_E(TAG, "Failed to get I2C port");
    } else {
        if (device_is_ready(port)) {
            for (uint8_t address = 1; address < 128 && !close; ++address) {
                if (hasDeviceAt(port, address)) {
                    LOG_I(TAG, "Found device at address 0x%02X", address);
                    addresses.push_back(address);
                }
                close = isCloseRequested(subscription);
                // The window can be shown again during the scan
                uint32_t flags = 0;
                if (task_event_group_wait(ctx->eventGroup, ctx->windowBit, false, &flags, 0) == ERROR_NONE) {
                    updateWindow(ctx);
                }
            }
        } else {
            LOG_E(TAG, "I2C port not started");
        }
        device_put(port);
    }

    lvgl_lock();
    ctx->scanState = ScanStateStopped;
    ctx->scannedAddresses = std::move(addresses);
    lvgl_unlock();
    updateWindow(ctx);
    return !close;
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx;
    ctx.appInstanceId = appInstanceId;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    check(task_event_group_claim_bit(&event_group, &ctx.scanBit) == ERROR_NONE);
    ctx.eventGroup = &event_group;

    ctx.portNames = getPortNames();
    const int32_t last_bus = getLastBusIndex();
    if (last_bus >= 0 && static_cast<size_t>(last_bus) < ctx.portNames.size()) {
        ctx.selectedBus = last_bus;
    }

    EventSubscription* windowEvents = nullptr;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &ctx.window, &windowEvents) != ERROR_NONE;
    if (!shouldClose) {
        ctx.windowBit = event_subscription_get_bit(windowEvents);
    }

    if (!ctx.portNames.empty()) {
        task_event_group_signal(&event_group, ctx.scanBit);
    }

    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);

        shouldClose = isCloseRequested(&sub);
        if (!shouldClose) {
            updateWindow(&ctx);
            if ((flags & ctx.scanBit) != 0) {
                shouldClose = !scan(&ctx, &sub);
            }
        }
    }

    window_manager_close(ctx.window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&event_group, ctx.scanBit);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.i2cscanner",
    .name = "I2C Scanner",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_SINGLE_INSTANCE,
    .stack = {},
    .menu_category = APP_MENU_CATEGORY_ELECTRONICS
};

uint32_t start() {
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_with_context(&context, &instanceId);
    return instanceId;
}

} // namespace
