#define L10N_APP "power"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/lvgl/Style.h>
#include <Tactility/app/shutdown/Shutdown.h>
#include <Tactility/hal/usb/UsbHost.h>
#include <Tactility/settings/PowerSettings.h>

#include <app/event.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/power.h>

#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>

#include <vector>

namespace tt::app::power {

#define TAG "power"

extern const ::AppManifest manifest;

namespace {

// There are no events for changed properties
constexpr TickType_t REFRESH_INTERVAL = pdMS_TO_TICKS(1000);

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
    // Referenced until the device stops or the window is hidden, then it's nullptr
    ::Device* device = nullptr;
    lv_obj_t* enableSwitch = nullptr;
    lv_obj_t* quickChargeSwitch = nullptr;
    lv_obj_t* powerOutputSwitch = nullptr;
    std::vector<PropertyWidget> propertyWidgets;
};

struct Context {
    uint32_t appInstanceId;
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
    for (auto* widget : { entry.enableSwitch, entry.quickChargeSwitch, entry.powerOutputSwitch }) {
        if (widget != nullptr) {
            lv_obj_add_state(widget, LV_STATE_DISABLED);
        }
    }
    for (auto& widget : entry.propertyWidgets) {
        lv_obj_set_hidden(widget.label, true);
    }
}

/** Must be called while the widgets exist */
void updateUi(Context* ctx) {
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

        if (entry.powerOutputSwitch != nullptr) {
            lv_obj_set_state(entry.powerOutputSwitch, LV_STATE_CHECKED, power_supply_is_power_output_enabled(entry.device));
        }

        for (auto& widget : entry.propertyWidgets) {
            updatePropertyLabel(entry.device, widget.property, widget.label);
        }
    }
}

void onPowerEnabledChanged(lv_event_t* event) {
    lv_event_code_t code = lv_event_get_code(event);
    auto* enable_switch = lv_event_get_target_obj(event);
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* device = static_cast<::Device*>(lv_obj_get_user_data(enable_switch));
    if (code == LV_EVENT_VALUE_CHANGED) {
        bool is_on = lv_obj_has_state(enable_switch, LV_STATE_CHECKED);

        if (power_supply_is_allowed_to_charge(device) != is_on) {
            if (power_supply_set_allowed_to_charge(device, is_on) == ERROR_NONE) {
                settings::power::saveDevice(device);
            }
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
            if (power_supply_set_quick_charge_enabled(device, is_on) == ERROR_NONE) {
                settings::power::saveDevice(device);
            }
            updateUi(ctx);
        }
    }
}

void onPowerOutputChanged(lv_event_t* event) {
    lv_event_code_t code = lv_event_get_code(event);
    auto* output_switch = lv_event_get_target_obj(event);
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* device = static_cast<::Device*>(lv_obj_get_user_data(output_switch));
    if (code == LV_EVENT_VALUE_CHANGED) {
        bool is_on = lv_obj_has_state(output_switch, LV_STATE_CHECKED);

        if (power_supply_is_power_output_enabled(device) != is_on) {
            const bool usb_host_was_enabled = hal::usbhost::isEnabled();
            if (hal::usbhost::suspend()) {
                if (power_supply_set_power_output_enabled(device, is_on) == ERROR_NONE) {
                    settings::power::saveDevice(device);
                }
                if (usb_host_was_enabled) {
                    hal::usbhost::resume();
                }
            }
            updateUi(ctx);
        }
    }
}

void onPowerOffPressed(lv_event_t* /*event*/) {
    shutdown::start(shutdown::MODE_POWER_OFF);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Power"));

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

        if (power_supply_supports_power_output(device)) {
            lv_obj_t* output_container = lv_obj_create(card);
            lv_obj_set_width(output_container, LV_PCT(100));
            lv_obj_set_height(output_container, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(output_container, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(output_container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_scrollable(output_container, false);
            lv_obj_set_style_pad_all(output_container, 0, 0);
            lv_obj_set_style_pad_gap(output_container, 0, 0);
            lvgl::obj_set_style_bg_invisible(output_container);

            lv_obj_t* label = lv_label_create(output_container);
            lv_label_set_text(label, tr("Power output"));
            lv_obj_set_flex_grow(label, 1);

            lv_obj_t* output_switch = lv_switch_create(output_container);
            lv_obj_set_user_data(output_switch, device);
            lv_obj_add_event_cb(output_switch, onPowerOutputChanged, LV_EVENT_VALUE_CHANGED, ctx);
            lv_obj_set_state(output_switch, LV_STATE_CHECKED, power_supply_is_power_output_enabled(device));
            entry.powerOutputSwitch = output_switch;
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

/** Lets the devices be removed while no widgets use them */
void releaseEntries(Context* ctx) {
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

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, REFRESH_INTERVAL);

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
        if (shouldClose) break;

        WindowContent content {};
        if (window_manager_begin(window, &content)) {
            if (content.is_new) {
                releaseEntries(&ctx);
                createWidgets(content.root, &ctx);
            }
            updateUi(&ctx);
            window_manager_end(window);
        } else {
            releaseEntries(&ctx);
        }
    }

    window_manager_close(window);
    releaseEntries(&ctx);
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
