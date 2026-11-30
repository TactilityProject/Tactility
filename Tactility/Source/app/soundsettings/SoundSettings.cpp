#define L10N_APP "soundsettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/Tactility.h>
#include <Tactility/PubSub.h>
#include <Tactility/service/sound/Sound.h>

#include <sound/sound.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <string>

#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/sliderbox.h>
#include <lvgl/widgets/toolbar.h>

namespace tt::app::soundsettings {

extern const ::AppManifest manifest;

namespace {

/** The devices of a direction that can be picked */
struct DeviceChoice {
    /** The device names. The connected devices are first, followed by the default device when it is disconnected. */
    tt::std::vector<tt::std::string> names;
    size_t connectedCount = 0;
    /** The index in names of the default device, -1 when it is picked automatically */
    int32_t selected = -1;
};

struct Context {
    uint32_t appInstanceId;
    PubSub<service::sound::SoundEvent>::SubscriptionHandle audioSubscription = nullptr;
    TaskEventGroup* eventGroup = nullptr;
    /** Signalled when the devices changed, so the app's task reads them again */
    uint32_t devicesBit = 0;
    /** Signalled when a device was picked, so the app's task sets it */
    uint32_t selectBit = 0;
    /** Signalled when a setting changed, so the app's task shows it */
    uint32_t refreshBit = 0;

    // Read on the app's task, guarded by the LVGL lock
    DeviceChoice inputDevices;
    DeviceChoice outputDevices;
    bool switchToNewDevices = true;
    /** Whether a device exists for a direction, which decides which sections the window has */
    bool inputAvailable = false;
    bool outputAvailable = false;
    /** A device was picked for a direction and isn't set yet */
    bool inputPicked = false;
    bool outputPicked = false;
    /** The name of the device that was picked, empty for automatic */
    tt::std::string pickedInputName;
    tt::std::string pickedOutputName;

    // Valid while the window has widgets, see destroyWidgets()

    lv_obj_t* inputDeviceDropdown = nullptr;
    lv_obj_t* outputDeviceDropdown = nullptr;

    lv_obj_t* inputEnabledSwitch = nullptr;
    lv_obj_t* inputCard = nullptr;
    lv_obj_t* inputMuteSwitch = nullptr;
    lv_obj_t* inputVolumeSlider = nullptr;

    lv_obj_t* outputEnabledSwitch = nullptr;
    lv_obj_t* outputCard = nullptr;
    lv_obj_t* outputMuteSwitch = nullptr;
    lv_obj_t* outputVolumeSlider = nullptr;
};


void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onInputEnabledSwitch(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(event));
    bool enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
    service::sound::setInputEnabled(enabled);
    lv_obj_set_hidden(ctx->inputCard, !enabled);
}

void onOutputEnabledSwitch(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(event));
    bool enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
    service::sound::setOutputEnabled(enabled);
    lv_obj_set_hidden(ctx->outputCard, !enabled);
}

void onInputMuteSwitch(lv_event_t* event) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(event));
    bool muted = lv_obj_has_state(sw, LV_STATE_CHECKED);
    service::sound::setInputMuted(muted);
}

void onOutputMuteSwitch(lv_event_t* event) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(event));
    bool muted = lv_obj_has_state(sw, LV_STATE_CHECKED);
    service::sound::setOutputMuted(muted);
}

void onInputVolumeSlider(lv_event_t* event) {
    auto* sliderBox = static_cast<lv_obj_t*>(lv_event_get_target(event));
    float percent = static_cast<float>(lvgl_sliderbox_get_value(sliderBox));
    service::sound::setInputVolume(percent);
}

void onOutputVolumeSlider(lv_event_t* event) {
    auto* sliderBox = static_cast<lv_obj_t*>(lv_event_get_target(event));
    float percent = static_cast<float>(lvgl_sliderbox_get_value(sliderBox));
    service::sound::setOutputVolume(percent);
}

void onDeviceDropdown(lv_event_t* event, bool isInput) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* dropdown = static_cast<lv_obj_t*>(lv_event_get_target(event));
    // The first option is "Automatic". The name is kept, as the list can change before the app's task sets it.
    const int32_t index = static_cast<int32_t>(lv_dropdown_get_selected(dropdown)) - 1;
    const auto& choice = isInput ? ctx->inputDevices : ctx->outputDevices;
    tt::std::string name;
    if (index >= 0 && index < static_cast<int32_t>(choice.names.size())) {
        name = choice.names[index].c_str();
    }
    (isInput ? ctx->pickedInputName : ctx->pickedOutputName) = name;
    (isInput ? ctx->inputPicked : ctx->outputPicked) = true;
    task_event_group_signal(ctx->eventGroup, ctx->selectBit);
}

void onInputDeviceDropdown(lv_event_t* event) {
    onDeviceDropdown(event, true);
}

void onOutputDeviceDropdown(lv_event_t* event) {
    onDeviceDropdown(event, false);
}

void onSwitchToNewDevicesSwitch(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_target(event));
    ctx->switchToNewDevices = lv_obj_has_state(sw, LV_STATE_CHECKED);
    // Queues saving the setting, which doesn't block
    sound_set_switch_to_new_devices(ctx->switchToNewDevices);
}

/** Reads the devices of a direction. Runs on the app's task. */
DeviceChoice loadDeviceChoice(AudioCodecDirection direction) {
    DeviceChoice choice;
    sound_for_each_device(direction, &choice.names, [](Device* device, void* context) -> bool {
        static_cast<tt::std::vector<tt::std::string>*>(context)->emplace_back(device->name);
        return true;
    });
    choice.connectedCount = choice.names.size();
    char name[SOUND_DEVICE_NAME_MAX_LENGTH + 1];
    if (sound_get_default_device(direction, name, sizeof(name)) == ERROR_NONE && name[0] != '\0') {
        for (size_t i = 0; i < choice.names.size(); i++) {
            if (choice.names[i] == name) {
                choice.selected = static_cast<int32_t>(i);
            }
        }
        if (choice.selected < 0) {
            choice.names.emplace_back(name);
            choice.selected = static_cast<int32_t>(choice.names.size()) - 1;
        }
    }
    return choice;
}

/** Shows the devices in the dropdown. Requires the LVGL lock. */
void renderDeviceDropdown(Context* ctx, lv_obj_t* dropdown, const DeviceChoice& choice) {
    if (dropdown == nullptr) {
        return;
    }
    std::string options = tr("Automatic");
    for (size_t i = 0; i < choice.names.size(); i++) {
        options += "\n";
        if (i < choice.connectedCount) {
            options += choice.names[i].c_str();
        } else {
            options += i18n::format(tr("{} (disconnected)"), { std::string(choice.names[i].c_str()) });
        }
    }
    lv_dropdown_set_options(dropdown, options.c_str());
    lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(choice.selected + 1));
}

/**
 * Reads the devices and shows them. Runs on the app's task.
 * @return true when a direction got or lost its device, which changes the sections of the window
 */
bool loadDevices(Context* ctx) {
    auto input = loadDeviceChoice(AUDIO_CODEC_DIR_INPUT);
    auto output = loadDeviceChoice(AUDIO_CODEC_DIR_OUTPUT);
    const bool switchToNewDevices = sound_get_switch_to_new_devices();
    const bool inputAvailable = service::sound::isInputAvailable();
    const bool outputAvailable = service::sound::isOutputAvailable();
    lvgl_lock();
    const bool sectionsChanged = inputAvailable != ctx->inputAvailable || outputAvailable != ctx->outputAvailable;
    ctx->inputAvailable = inputAvailable;
    ctx->outputAvailable = outputAvailable;
    ctx->inputDevices = ::std::move(input);
    ctx->outputDevices = ::std::move(output);
    ctx->switchToNewDevices = switchToNewDevices;
    renderDeviceDropdown(ctx, ctx->inputDeviceDropdown, ctx->inputDevices);
    renderDeviceDropdown(ctx, ctx->outputDeviceDropdown, ctx->outputDevices);
    lvgl_unlock();
    return sectionsChanged;
}

/**
 * Sets the devices that were picked. Runs on the app's task.
 * @return true when a direction got or lost its device, see loadDevices()
 */
bool setPickedDevices(Context* ctx) {
    for (const auto direction : { AUDIO_CODEC_DIR_INPUT, AUDIO_CODEC_DIR_OUTPUT }) {
        const bool isInput = direction == AUDIO_CODEC_DIR_INPUT;
        lvgl_lock();
        bool& picked = isInput ? ctx->inputPicked : ctx->outputPicked;
        const bool hasPick = picked;
        picked = false;
        const tt::std::string name = isInput ? ctx->pickedInputName : ctx->pickedOutputName;
        lvgl_unlock();
        if (hasPick) {
            sound_set_default_device(direction, name.c_str());
        }
    }
    return loadDevices(ctx);
}

// An unstyled container, so the rows don't paint over the card
lv_obj_t* createRow(lv_obj_t* parent) {
    auto* row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(row, false);
    return row;
}

struct Section {
    lv_obj_t* enabledSwitch;
    lv_obj_t* card;
};

// The title has the device's enable switch on its right. The card with the device's settings is hidden while it's disabled.
Section createSection(lv_obj_t* parent, const char* title, bool enabled, lv_event_cb_t onEnabledChanged, void* userData) {
    auto* header = createRow(parent);

    auto* title_label = lv_label_create(header);
    lv_label_set_text(title_label, title);
    lv_obj_set_flex_grow(title_label, 1);

    auto* sw = lv_switch_create(header);
    lv_obj_set_state(sw, LV_STATE_CHECKED, enabled);
    lv_obj_add_event_cb(sw, onEnabledChanged, LV_EVENT_VALUE_CHANGED, userData);

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_hidden(card, !enabled);

    return { sw, card };
}

lv_obj_t* createSwitchRow(lv_obj_t* parent, const char* label, lv_event_cb_t cb, void* userData) {
    auto* row = createRow(parent);

    auto* row_label = lv_label_create(row);
    lv_label_set_text(row_label, label);
    lv_obj_set_flex_grow(row_label, 1);

    auto* sw = lv_switch_create(row);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, userData);

    return sw;
}

lv_obj_t* createDeviceRow(lv_obj_t* parent, lv_event_cb_t cb, void* userData) {
    auto* row = createRow(parent);

    auto* row_label = lv_label_create(row);
    lv_label_set_text(row_label, tr("Device"));
    lv_obj_set_flex_grow(row_label, 1);

    auto* dropdown = lv_dropdown_create(row);
    lv_obj_set_width(dropdown, LV_PCT(60));
    lv_obj_add_event_cb(dropdown, cb, LV_EVENT_VALUE_CHANGED, userData);

    return dropdown;
}

lv_obj_t* createSliderRow(lv_obj_t* parent, const char* label, int32_t initialValue, lv_event_cb_t cb, void* userData) {
    auto* row = createRow(parent);

    // The label gets the width that the slider leaves, and scrolls when its text doesn't fit
    auto* row_label = lv_label_create(row);
    lv_label_set_text(row_label, label);
    lv_obj_set_flex_grow(row_label, 1);
    lv_label_set_long_mode(row_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);

    auto* sliderBox = lvgl_sliderbox_create(row, 0, 100, 10, initialValue);
    lv_obj_set_width(sliderBox, LV_PCT(75));
    lvgl_sliderbox_add_value_changed_cb(sliderBox, cb, userData);

    return sliderBox;
}

void refresh(Context* ctx) {
    if (ctx->inputEnabledSwitch) {
        const bool enabled = service::sound::isInputEnabled();
        lv_obj_set_state(ctx->inputEnabledSwitch, LV_STATE_CHECKED, enabled);
        lv_obj_set_hidden(ctx->inputCard, !enabled);
    }
    if (ctx->inputMuteSwitch) {
        if (service::sound::isInputMuted()) lv_obj_add_state(ctx->inputMuteSwitch, LV_STATE_CHECKED);
        else lv_obj_remove_state(ctx->inputMuteSwitch, LV_STATE_CHECKED);
    }
    if (ctx->inputVolumeSlider) {
        lvgl_sliderbox_set_value(ctx->inputVolumeSlider, static_cast<int32_t>(service::sound::getInputVolume()), LV_ANIM_OFF);
    }

    if (ctx->outputEnabledSwitch) {
        const bool enabled = service::sound::isOutputEnabled();
        lv_obj_set_state(ctx->outputEnabledSwitch, LV_STATE_CHECKED, enabled);
        lv_obj_set_hidden(ctx->outputCard, !enabled);
    }
    if (ctx->outputMuteSwitch) {
        if (service::sound::isOutputMuted()) lv_obj_add_state(ctx->outputMuteSwitch, LV_STATE_CHECKED);
        else lv_obj_remove_state(ctx->outputMuteSwitch, LV_STATE_CHECKED);
    }
    if (ctx->outputVolumeSlider) {
        lvgl_sliderbox_set_value(ctx->outputVolumeSlider, static_cast<int32_t>(service::sound::getOutputVolume()), LV_ANIM_OFF);
    }
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Sound"));
    // The global toolbar nav callback only knows how to stop old-model apps.
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);

    auto* main_wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(main_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(main_wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(main_wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(main_wrapper, 1);

    if (!service::sound::isAvailable()) {
        auto* label = lv_label_create(main_wrapper);
        lv_label_set_text(label, tr("No audio hardware available"));
        lv_obj_center(label);
        return;
    }

    // Gated per-direction, not just isAvailable() - a mic-only or speaker-only
    // device (e.g. a dedicated input codec with no output codec bound) should
    // only show the section it actually has, not a dead section for the other.
    if (ctx->inputAvailable) {
        const auto input_section = createSection(main_wrapper, tr("Microphone"), service::sound::isInputEnabled(), onInputEnabledSwitch, ctx);
        ctx->inputEnabledSwitch = input_section.enabledSwitch;
        ctx->inputCard = input_section.card;
        ctx->inputDeviceDropdown = createDeviceRow(input_section.card, onInputDeviceDropdown, ctx);
        renderDeviceDropdown(ctx, ctx->inputDeviceDropdown, ctx->inputDevices);
        ctx->inputMuteSwitch = createSwitchRow(input_section.card, tr("Mute"), onInputMuteSwitch, ctx);
        ctx->inputVolumeSlider = createSliderRow(input_section.card, tr("Volume"), static_cast<int32_t>(service::sound::getInputVolume()), onInputVolumeSlider, ctx);
    }

    if (ctx->outputAvailable) {
        const auto output_section = createSection(main_wrapper, tr("Speaker"), service::sound::isOutputEnabled(), onOutputEnabledSwitch, ctx);
        ctx->outputEnabledSwitch = output_section.enabledSwitch;
        ctx->outputCard = output_section.card;
        ctx->outputDeviceDropdown = createDeviceRow(output_section.card, onOutputDeviceDropdown, ctx);
        renderDeviceDropdown(ctx, ctx->outputDeviceDropdown, ctx->outputDevices);
        ctx->outputMuteSwitch = createSwitchRow(output_section.card, tr("Mute"), onOutputMuteSwitch, ctx);
        ctx->outputVolumeSlider = createSliderRow(output_section.card, tr("Volume"), static_cast<int32_t>(service::sound::getOutputVolume()), onOutputVolumeSlider, ctx);
    }

    // isAvailable() only reflects that the audio-stream device exists, not that any
    // codec is actually bound to it (the stream device is constructed unconditionally
    // at module-start time, before devicetree codecs exist, and binds lazily on first
    // use) -- so a board with no input or output codec at all reaches here with both
    // sections skipped above and would otherwise show an empty page.
    if (!ctx->inputAvailable && !ctx->outputAvailable) {
        auto* label = lv_label_create(main_wrapper);
        lv_label_set_text(label, tr("No supported audio controls"));
        lv_obj_center(label);
    } else {
        auto* card = lvgl_card_create(main_wrapper);
        lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        auto* sw = createSwitchRow(card, tr("Switch to connected devices"), onSwitchToNewDevicesSwitch, ctx);
        lv_obj_set_state(sw, LV_STATE_CHECKED, ctx->switchToNewDevices);
    }

    refresh(ctx);
}

/** The widgets were deleted, e.g. while another window covers this one */
void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->inputDeviceDropdown = nullptr;
    ctx->outputDeviceDropdown = nullptr;
    ctx->inputEnabledSwitch = nullptr;
    ctx->inputCard = nullptr;
    ctx->inputMuteSwitch = nullptr;
    ctx->inputVolumeSlider = nullptr;
    ctx->outputEnabledSwitch = nullptr;
    ctx->outputCard = nullptr;
    ctx->outputMuteSwitch = nullptr;
    ctx->outputVolumeSlider = nullptr;
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    ctx.appInstanceId = appInstanceId;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.devicesBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.selectBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.refreshBit) == ERROR_NONE);

    // Before the widgets are made, which only show what was read
    loadDevices(&ctx);

    // Publishing holds the lock of the pubsub, which a task with the LVGL lock can wait for. So the callback only
    // signals the app's task, which shows the change.
    ctx.audioSubscription = service::sound::getPubsub()->subscribe([&ctx](auto event) {
        if (event == service::sound::SoundEvent::InputDeviceChanged || event == service::sound::SoundEvent::OutputDeviceChanged) {
            task_event_group_signal(ctx.eventGroup, ctx.devicesBit);
        }
        task_event_group_signal(ctx.eventGroup, ctx.refreshBit);
    });

    WindowId window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);

    bool shouldClose = false;
    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);
        bool sectionsChanged = false;
        if ((flags & ctx.selectBit) != 0) {
            sectionsChanged = setPickedDevices(&ctx);
        }
        if ((flags & ctx.devicesBit) != 0) {
            sectionsChanged = loadDevices(&ctx) || sectionsChanged;
        }
        if (sectionsChanged) {
            // A section was added or removed. The picked devices are kept by name.
            window_manager_remove(window);
            window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);
        }
        if ((flags & ctx.refreshBit) != 0) {
            lvgl_lock();
            refresh(&ctx);
            lvgl_unlock();
        }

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

    if (ctx.audioSubscription != nullptr) {
        service::sound::getPubsub()->unsubscribe(ctx.audioSubscription);
        ctx.audioSubscription = nullptr;
    }

    window_manager_remove(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.soundsettings",
    .name = "Sound",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {}
};

} // namespace tt::app::soundsettings
