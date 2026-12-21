#define L10N_APP "power"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/lvgl/Style.h>
#include <Tactility/Timer.h>
#include <Tactility/app/shutdown/Shutdown.h>

#include <app/event.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/power.h>
#include <tactility/time.h>

#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/toolbar.h>

#include <vector>

namespace tt::app::power {

#define TAG "power"

extern const ::AppManifest manifest;

namespace {

constexpr PowerSupplyProperty DISPLAYED_PROPERTIES[] = {
    POWER_SUPPLY_PROP_IS_CHARGING,
    POWER_SUPPLY_PROP_VOLTAGE,
    POWER_SUPPLY_PROP_CAPACITY,
    POWER_SUPPLY_PROP_CURRENT,
};

struct PropertyWidget {
    PowerSupplyProperty property;
    lv_obj_t* label;
};

struct DeviceEntry {
    // Referenced until the device stops or the widgets are destroyed, then it's nullptr
    ::Device* device = nullptr;
    lv_obj_t* enableSwitch = nullptr;
    lv_obj_t* quickChargeSwitch = nullptr;
    std::vector<PropertyWidget> propertyWidgets;
};

struct Context {
    uint32_t appInstanceId;
    std::unique_ptr<Timer> timer;
    std::vector<DeviceEntry> entries;
};


bool collectDevice(::Device* device, void* context) {
    auto* devices = static_cast<std::vector<::Device*>*>(context);
    if (power_supply_powers_system(device) && device_get(device) == ERROR_NONE) {
        devices->push_back(device);
    }
    return true;
}

void setPropertyLabelText(lv_obj_t* label, PowerSupplyProperty property, const PowerSupplyPropertyValue& value) {
    switch (property) {
        case POWER_SUPPLY_PROP_IS_CHARGING:
            lv_label_set_text(label, i18n::format(tr("Charging: {}"), { value.int_value ? tr("yes") : tr("no") }).c_str());
            break;
        case POWER_SUPPLY_PROP_VOLTAGE:
            lv_label_set_text(label, i18n::format(tr("Battery voltage: {} mV"), { std::to_string(value.int_value) }).c_str());
            break;
        case POWER_SUPPLY_PROP_CAPACITY:
            lv_label_set_text(label, i18n::format(tr("Charge level: {}%"), { std::to_string(value.int_value) }).c_str());
            break;
        case POWER_SUPPLY_PROP_CURRENT:
            lv_label_set_text(label, i18n::format(tr("Current: {} mA"), { std::to_string(value.int_value) }).c_str());
            break;
        case POWER_SUPPLY_PROP_SCOPE:
            break;
    }
}

/** Hides the label while the value isn't available, e.g. when no battery is connected */
void updatePropertyLabel(::Device* device, PowerSupplyProperty property, lv_obj_t* label) {
    PowerSupplyPropertyValue value;
    const bool available = power_supply_get_property(device, property, &value) == ERROR_NONE;
    if (available) {
        setPropertyLabelText(label, property, value);
    }
    lv_obj_set_hidden(label, !available);
}

/** Lets a device that stopped be removed. Its widgets stay, without values. */
void releaseDevice(DeviceEntry& entry) {
    device_put(entry.device);
    entry.device = nullptr;
    for (auto* widget : { entry.enableSwitch, entry.quickChargeSwitch }) {
        if (widget != nullptr) {
            lv_obj_add_state(widget, LV_STATE_DISABLED);
        }
    }
    for (auto& widget : entry.propertyWidgets) {
        lv_obj_set_hidden(widget.label, true);
    }
}

void updateUi(Context* ctx) {
    lvgl_lock();

    for (auto& entry : ctx->entries) {
        if (entry.device == nullptr) {
            continue;
        }
        if (!device_is_ready(entry.device)) {
            releaseDevice(entry);
            continue;
        }

        if (entry.enableSwitch != nullptr) {
            lv_obj_set_state(entry.enableSwitch, LV_STATE_CHECKED, power_supply_is_allowed_to_charge(entry.device));
        }

        if (entry.quickChargeSwitch != nullptr) {
            lv_obj_set_state(entry.quickChargeSwitch, LV_STATE_CHECKED, power_supply_is_quick_charge_enabled(entry.device));
        }

        for (auto& widget : entry.propertyWidgets) {
            updatePropertyLabel(entry.device, widget.property, widget.label);
        }
    }

    lvgl_unlock();
}

void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onPowerEnabledChanged(lv_event_t* event) {
    lv_event_code_t code = lv_event_get_code(event);
    auto* enable_switch = lv_event_get_target_obj(event);
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* device = static_cast<::Device*>(lv_obj_get_user_data(enable_switch));
    if (code == LV_EVENT_VALUE_CHANGED) {
        bool is_on = lv_obj_has_state(enable_switch, LV_STATE_CHECKED);

        if (power_supply_is_allowed_to_charge(device) != is_on) {
            power_supply_set_allowed_to_charge(device, is_on);
            updateUi(ctx);
        }
    }
}

void onQuickChargeChanged(lv_event_t* event) {
    lv_event_code_t code = lv_event_get_code(event);
    auto* qc_switch = lv_event_get_target_obj(event);
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* device = static_cast<::Device*>(lv_obj_get_user_data(qc_switch));
    if (code == LV_EVENT_VALUE_CHANGED) {
        bool is_on = lv_obj_has_state(qc_switch, LV_STATE_CHECKED);

        if (power_supply_is_quick_charge_enabled(device) != is_on) {
            power_supply_set_quick_charge_enabled(device, is_on);
            updateUi(ctx);
        }
    }
}

void onPowerOffPressed(lv_event_t* /*event*/) {
    shutdown::start(shutdown::MODE_POWER_OFF);
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Power"));
    // The global toolbar nav callback only knows how to stop old-model apps.
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);

    std::vector<::Device*> devices;
    device_for_each_of_type(&POWER_SUPPLY_TYPE, &devices, collectDevice);

    if (devices.empty()) {
        return;
    }

    lv_obj_t* wrapper = lv_obj_create(parent);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_style_border_width(wrapper, 0, 0);
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);

    ctx->entries.reserve(devices.size());

    const bool power_off_supported = power_is_supported(POWER_ACTION_POWER_OFF);
    for (size_t i = 0; i < devices.size(); i++) {
        ::Device* device = devices[i];

        DeviceEntry entry;
        entry.device = device;

        lv_obj_t* header = lv_label_create(wrapper);
        lv_label_set_text(header, device->name);

        lv_obj_t* card = lvgl_card_create(wrapper);
        lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

        if (power_supply_supports_charge_control(device)) {
            lv_obj_t* switch_container = lv_obj_create(card);
            lv_obj_set_width(switch_container, LV_PCT(100));
            lv_obj_set_height(switch_container, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(switch_container, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(switch_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_scrollable(switch_container, false);
            lv_obj_set_style_pad_all(switch_container, 0, 0);
            lv_obj_set_style_pad_gap(switch_container, 0, 0);
            lvgl::obj_set_style_bg_invisible(switch_container);

            lv_obj_t* label = lv_label_create(switch_container);
            lv_label_set_text(label, tr("Charging enabled"));
            lv_obj_set_flex_grow(label, 1);

            lv_obj_t* enable_switch = lv_switch_create(switch_container);
            lv_obj_set_user_data(enable_switch, device);
            lv_obj_add_event_cb(enable_switch, onPowerEnabledChanged, LV_EVENT_VALUE_CHANGED, ctx);
            lv_obj_set_state(enable_switch, LV_STATE_CHECKED, power_supply_is_allowed_to_charge(device));
            entry.enableSwitch = enable_switch;
        }

        if (power_supply_supports_quick_charge(device)) {
            lv_obj_t* qc_container = lv_obj_create(card);
            lv_obj_set_width(qc_container, LV_PCT(100));
            lv_obj_set_height(qc_container, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(qc_container, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(qc_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_scrollable(qc_container, false);
            lv_obj_set_style_pad_all(qc_container, 0, 0);
            lv_obj_set_style_pad_gap(qc_container, 0, 0);
            lvgl::obj_set_style_bg_invisible(qc_container);

            lv_obj_t* label = lv_label_create(qc_container);
            lv_label_set_text(label, tr("Quick charge"));
            lv_obj_set_flex_grow(label, 1);

            lv_obj_t* qc_switch = lv_switch_create(qc_container);
            lv_obj_set_user_data(qc_switch, device);
            lv_obj_add_event_cb(qc_switch, onQuickChargeChanged, LV_EVENT_VALUE_CHANGED, ctx);
            lv_obj_set_state(qc_switch, LV_STATE_CHECKED, power_supply_is_quick_charge_enabled(device));
            entry.quickChargeSwitch = qc_switch;
        }

        if (i == 0 && power_off_supported) {
            lv_obj_t* power_off_container = lv_obj_create(card);
            lv_obj_set_width(power_off_container, LV_PCT(100));
            lv_obj_set_height(power_off_container, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(power_off_container, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(power_off_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_scrollable(power_off_container, false);
            lv_obj_set_style_pad_all(power_off_container, 0, 0);
            lv_obj_set_style_pad_gap(power_off_container, 0, 0);
            lvgl::obj_set_style_bg_invisible(power_off_container);

            lv_obj_t* label = lv_label_create(power_off_container);
            lv_label_set_text(label, tr("Device power"));
            lv_obj_set_flex_grow(label, 1);

            lv_obj_t* power_off_button = lv_button_create(power_off_container);
            lv_label_set_text(lv_label_create(power_off_button), tr("Power off"));
            lv_obj_add_event_cb(power_off_button, onPowerOffPressed, LV_EVENT_SHORT_CLICKED, nullptr);
        }

        for (auto property : DISPLAYED_PROPERTIES) {
            if (power_supply_supports_property(device, property)) {
                lv_obj_t* label = lv_label_create(card);
                updatePropertyLabel(device, property, label);
                entry.propertyWidgets.push_back({ property, label });
            }
        }

        ctx->entries.push_back(entry);
    }
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    for (const auto& entry : ctx->entries) {
        if (entry.device != nullptr) {
            device_put(entry.device);
        }
    }
    ctx->entries.clear();
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    ctx.appInstanceId = appInstanceId;

    // Runs for this app instance's whole lifetime, mirroring GpsSettings/SystemInfo - there's no
    // push notification for power-supply property changes, so this is the only way this screen
    // finds out about them.
    ctx.timer = std::make_unique<Timer>(Timer::Type::Periodic, millis_to_ticks(1000), [&ctx] {
        updateUi(&ctx);
    });

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);
    ctx.timer->start();

    bool shouldClose = false;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            switch (event.type) {
                case APP_EVENT_CLOSE:
                    shouldClose = true;
                    break;
                default:
                    break;
            }
            if (shouldClose) break;
        }
    }

    ctx.timer->stop();
    window_manager_remove(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.power",
    .name = "Power",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {}
};

} // namespace
