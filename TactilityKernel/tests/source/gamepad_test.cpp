#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/drivers/hid.h>

#include <cstdio>

// The deprecated functions are tested too
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

// The layout of the Xbox controllers over Bluetooth LE: sticks X, Y, Z and Rz, Brake and Accelerator triggers,
// a hat switch with a null state, and 15 buttons
static const uint8_t XBOX_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00, 0x75, 0x10, 0x95, 0x04, 0x81, 0x02,
    0x05, 0x02, 0x09, 0xC5, 0x15, 0x00, 0x26, 0xFF, 0x03, 0x95, 0x01, 0x75, 0x0A, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03,
    0x09, 0xC4, 0x75, 0x0A, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42, 0x75, 0x04, 0x81, 0x03,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0F, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0F, 0x81, 0x02, 0x95, 0x01, 0x81, 0x03,
    0xC0,
};

// A joystick: signed X and Y, Rx and Ry, two hat switches and 10 buttons, without analog triggers
static const uint8_t JOYSTICK_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x04, 0xA1, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x33, 0x09, 0x34, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x39, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x02, 0x81, 0x42,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0A, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0A, 0x81, 0x02, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03,
    0xC0,
};

static error_t gamepad_test_send_report(void*, HidReportType, uint8_t, const uint8_t*, size_t) {
    return ERROR_NONE;
}

static const HidTransportApi GAMEPAD_TEST_TRANSPORT_API = {
    .send_report = gamepad_test_send_report,
};

/** A HID device from device_create() that was added and started, or nullptr */
static Device* add_hid(const char* name, const HidDeviceConfig& config) {
    Device* device = nullptr;
    if (device_create(nullptr, name, &config, sizeof(config), &device) != ERROR_NONE) {
        return nullptr;
    }
    if (hid_device_add_start(device) != ERROR_NONE) {
        device_destroy(device);
        return nullptr;
    }
    return device;
}

static Device* find_device(const char* name) {
    Device* device = nullptr;
    if (device_get_by_name(name, &device) != ERROR_NONE) {
        return nullptr;
    }
    device_put(device);
    return device;
}

static constexpr uint32_t bit(int index) {
    return 1UL << index;
}

TEST_CASE("generic HID driver maps an Xbox controller to the standard layout") {
    HidDeviceConfig config = {
        .info = { HID_BUS_BLUETOOTH, 0, 0, 0 },
        .report_descriptor = XBOX_DESCRIPTOR,
        .report_descriptor_length = sizeof(XBOX_DESCRIPTOR),
        .transport = &GAMEPAD_TEST_TRANSPORT_API,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("gamepad_test_xbox", config);
    REQUIRE(hid != nullptr);
    CHECK(find_device("gamepad_test_xbox_mouse") == nullptr);
    CHECK(find_device("gamepad_test_xbox_keyboard") == nullptr);
    Device* gamepad = find_device("gamepad_test_xbox_gamepad");
    REQUIRE(gamepad != nullptr);
    CHECK_EQ(device_get_type(gamepad), &GAMEPAD_TYPE);

    GamepadInfo info = {};
    REQUIRE_EQ(gamepad_get_info(gamepad, &info), ERROR_NONE);
    CHECK_EQ(info.axes, 0x3F);
    CHECK_EQ(info.hat_count, 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_SOUTH)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_RIGHT_STICK)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_DPAD_LEFT)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_MISC)) == 0);
    // C, Z and the digital triggers, as the triggers are analog
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_EXTRA_1 + 3)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_EXTRA_1 + 4)) == 0);

    // Left stick right and up, right stick centred and up, left trigger pressed, D-pad right, A, Y and Guide
    const uint8_t report[] = {
        0xFF, 0xFF, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
        0xFF, 0x03, 0x00, 0x00,
        0x03,
        0x11, 0x10,
    };
    hid_report_input(hid, 1, report, sizeof(report));
    GamepadState state = {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_X], 32767);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_Y], -32768);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_X], 0);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_Y], -32768);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_TRIGGER], 32767);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_TRIGGER], 0);
    CHECK_EQ(state.buttons, bit(GAMEPAD_BUTTON_SOUTH) | bit(GAMEPAD_BUTTON_NORTH) | bit(GAMEPAD_BUTTON_GUIDE) | bit(GAMEPAD_BUTTON_DPAD_RIGHT));
    CHECK(gamepad_state_is_pressed(&state, GAMEPAD_BUTTON_NORTH));
    CHECK_FALSE(gamepad_state_is_pressed(&state, GAMEPAD_BUTTON_WEST));

    // The null state of the hat centres the D-pad
    const uint8_t released[15] = {};
    hid_report_input(hid, 1, released, sizeof(released));
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(state.buttons, 0);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_TRIGGER], 0);

    CHECK_EQ(gamepad_set_rumble(gamepad, 0xFFFF, 0xFFFF, 100), ERROR_NOT_SUPPORTED);
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK(find_device("gamepad_test_xbox_gamepad") == nullptr);
}

TEST_CASE("generic HID driver maps a second hat and digital triggers of a joystick") {
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0, 0, 0 },
        .report_descriptor = JOYSTICK_DESCRIPTOR,
        .report_descriptor_length = sizeof(JOYSTICK_DESCRIPTOR),
        .transport = &GAMEPAD_TEST_TRANSPORT_API,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("gamepad_test_joystick", config);
    REQUIRE(hid != nullptr);
    Device* gamepad = find_device("gamepad_test_joystick_gamepad");
    REQUIRE(gamepad != nullptr);

    GamepadInfo info = {};
    REQUIRE_EQ(gamepad_get_info(gamepad, &info), ERROR_NONE);
    // Rx and Ry are the right stick, buttons 9 and 10 the triggers
    CHECK_EQ(info.axes, 0x3F);
    CHECK_EQ(info.hat_count, 1);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_DPAD_UP)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_EXTRA_1)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_EXTRA_1 + 1)) != 0);
    CHECK((info.buttons & bit(GAMEPAD_BUTTON_EXTRA_1 + 2)) == 0);

    // Main hat left, second hat up and right, buttons 2 (B) and 9 (left trigger)
    const uint8_t report[] = { 0x7F, 0x81, 0x80, 0xFF, 0x16, 0x02, 0x01 };
    hid_report_input(hid, 0, report, sizeof(report));
    GamepadState state = {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_X], 32767);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_Y], -32768);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_X], 128);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_Y], 32767);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_TRIGGER], 32767);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_RIGHT_TRIGGER], 0);
    CHECK_EQ(state.buttons, bit(GAMEPAD_BUTTON_EAST) | bit(GAMEPAD_BUTTON_DPAD_LEFT));
    CHECK_EQ(state.hats[0], GAMEPAD_HAT_UP | GAMEPAD_HAT_RIGHT);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

static Device* add_xbox(Device*& hid, HidDeviceConfig& config, const char* name) {
    config = {
        .info = { HID_BUS_BLUETOOTH, 0, 0, 0 },
        .report_descriptor = XBOX_DESCRIPTOR,
        .report_descriptor_length = sizeof(XBOX_DESCRIPTOR),
        .transport = &GAMEPAD_TEST_TRANSPORT_API,
        .transport_context = nullptr,
    };
    hid = add_hid(name, config);
    if (hid == nullptr) {
        return nullptr;
    }
    char child_name[64];
    snprintf(child_name, sizeof(child_name), "%s_gamepad", name);
    return find_device(child_name);
}

/** An Xbox report with the left stick at @a left_x and the buttons of @a buttons (bit 0 is button 1) */
static void send_xbox_report(Device* hid, uint16_t left_x, uint16_t buttons, uint8_t hat = 0) {
    uint8_t report[15] = {};
    report[0] = left_x & 0xFF;
    report[1] = left_x >> 8;
    report[2] = 0x00;
    report[3] = 0x80;
    report[4] = 0x00;
    report[5] = 0x80;
    report[6] = 0x00;
    report[7] = 0x80;
    report[12] = hat;
    report[13] = buttons & 0xFF;
    report[14] = buttons >> 8;
    hid_report_input(hid, 1, report, sizeof(report));
}

TEST_CASE("gamepad subscriptions get the presses, releases and axis changes in order") {
    HidDeviceConfig config;
    Device* hid = nullptr;
    Device* gamepad = add_xbox(hid, config, "gamepad_test_events");
    REQUIRE(gamepad != nullptr);
    // The sticks start centred
    send_xbox_report(hid, 0x8000, 0);

    TaskEventGroup group {};
    task_event_group_construct(&group);
    GamepadEventSubscription sub {};
    REQUIRE_EQ(gamepad_subscribe(gamepad, &sub, &group), ERROR_NONE);
    CHECK_EQ(gamepad_subscribe(gamepad, &sub, &group), ERROR_INVALID_STATE);
    GamepadEvent event {};
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    // A and the D-pad right, with the stick moved
    send_xbox_report(hid, 0xFFFF, 0x0001, 3);
    uint32_t flags = 0;
    REQUIRE_EQ(task_event_group_wait_any(&group, &flags, 0), ERROR_NONE);
    CHECK_EQ(flags, sub.bit);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_BUTTON);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_SOUTH);
    CHECK(event.pressed);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_BUTTON);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_DPAD_RIGHT);
    CHECK(event.pressed);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_AXES);
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    // Moving a stick several times before a poll gives one axes event
    send_xbox_report(hid, 0x1000, 0x0001, 3);
    send_xbox_report(hid, 0x2000, 0x0001, 3);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_AXES);
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    // A report without changes queues nothing
    send_xbox_report(hid, 0x2000, 0x0001, 3);
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    // A press and release between two polls is still seen
    send_xbox_report(hid, 0x2000, 0x0003, 3);
    send_xbox_report(hid, 0x2000, 0x0001, 3);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_EAST);
    CHECK(event.pressed);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_EAST);
    CHECK_FALSE(event.pressed);

    CHECK_EQ(gamepad_unsubscribe(gamepad, &sub), ERROR_NONE);
    CHECK_EQ(gamepad_unsubscribe(gamepad, &sub), ERROR_NOT_FOUND);
    send_xbox_report(hid, 0x2000, 0x0000, 0);
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    task_event_group_destruct(&group);
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

TEST_CASE("a full gamepad subscription reports the lost events once") {
    HidDeviceConfig config;
    Device* hid = nullptr;
    Device* gamepad = add_xbox(hid, config, "gamepad_test_overflow");
    REQUIRE(gamepad != nullptr);

    TaskEventGroup group {};
    task_event_group_construct(&group);
    GamepadEventSubscription sub {};
    REQUIRE_EQ(gamepad_subscribe(gamepad, &sub, &group), ERROR_NONE);

    for (int i = 0; i < GAMEPAD_EVENT_QUEUE_CAPACITY; i++) {
        send_xbox_report(hid, 0x8000, (i % 2) == 0 ? 0x0001 : 0x0000);
    }
    // The queue is full, so the oldest event is lost
    send_xbox_report(hid, 0x8000, 0x0002);

    GamepadEvent event {};
    for (int i = 0; i < GAMEPAD_EVENT_QUEUE_CAPACITY - 1; i++) {
        REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
        CHECK_EQ(event.type, GAMEPAD_EVENT_BUTTON);
        CHECK_EQ(event.index, GAMEPAD_BUTTON_SOUTH);
    }
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_EAST);
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_OVERFLOW);
    CHECK_EQ(gamepad_poll(&sub, &event), ERROR_TIMEOUT);

    // The state has what the lost events would have told
    GamepadState state {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(state.buttons, bit(GAMEPAD_BUTTON_EAST));

    CHECK_EQ(gamepad_unsubscribe(gamepad, &sub), ERROR_NONE);
    task_event_group_destruct(&group);
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

TEST_CASE("gamepad channels keep the button events when axes change often") {
    HidDeviceConfig config;
    Device* hid = nullptr;
    Device* gamepad = add_xbox(hid, config, "gamepad_test_channels");
    REQUIRE(gamepad != nullptr);

    TaskEventGroup group {};
    task_event_group_construct(&group);
    EventSubscription* buttons = nullptr;
    EventSubscription* axes = nullptr;
    REQUIRE_EQ(event_subscribe_queue(gamepad_event_channel(), gamepad, &group, GAMEPAD_EVENT_QUEUE_CAPACITY, &buttons), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_queue(gamepad_axes_event_channel(), gamepad, &group, 1, &axes), ERROR_NONE);

    send_xbox_report(hid, 0x8000, 0x0001);
    for (int i = 0; i < 2 * GAMEPAD_EVENT_QUEUE_CAPACITY; i++) {
        send_xbox_report(hid, static_cast<uint16_t>(i * 0x100), 0x0001);
    }

    GamepadEvent event {};
    REQUIRE_EQ(event_poll(buttons, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_BUTTON);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_SOUTH);
    CHECK(event.pressed);
    CHECK_EQ(event_poll(buttons, nullptr, &event, sizeof(event), nullptr), ERROR_TIMEOUT);
    CHECK_FALSE(event_take_lost(buttons));

    // Only the latest axes
    GamepadAxesEvent latest {};
    REQUIRE_EQ(event_poll(axes, nullptr, &latest, sizeof(latest), nullptr), ERROR_NONE);
    GamepadState state {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(latest.axes[GAMEPAD_AXIS_LEFT_X], state.axes[GAMEPAD_AXIS_LEFT_X]);
    CHECK_EQ(event_poll(axes, nullptr, &latest, sizeof(latest), nullptr), ERROR_TIMEOUT);

    event_unsubscribe(axes);
    event_unsubscribe(buttons);
    task_event_group_destruct(&group);
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

// A gamepad whose fields hold several controls: a usage range of X to Rz with only 2 values (X and Y),
// one field with two hat switches, and 4 buttons
static const uint8_t PACKED_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,
    0x19, 0x30, 0x29, 0x35, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x02, 0x81, 0x42,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x04, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x81, 0x02, 0x95, 0x04, 0x81, 0x03,
    0xC0,
};

TEST_CASE("generic HID driver maps the values of a field, not its whole usage range") {
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0, 0, 0 },
        .report_descriptor = PACKED_DESCRIPTOR,
        .report_descriptor_length = sizeof(PACKED_DESCRIPTOR),
        .transport = &GAMEPAD_TEST_TRANSPORT_API,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("gamepad_test_packed", config);
    REQUIRE(hid != nullptr);
    Device* gamepad = find_device("gamepad_test_packed_gamepad");
    REQUIRE(gamepad != nullptr);

    GamepadInfo info = {};
    REQUIRE_EQ(gamepad_get_info(gamepad, &info), ERROR_NONE);
    CHECK_EQ(info.axes, bit(GAMEPAD_AXIS_LEFT_X) | bit(GAMEPAD_AXIS_LEFT_Y));
    CHECK_EQ(info.hat_count, 1);

    // The first hat (the D-pad) left, the second one up, and A
    const uint8_t report[] = { 0xFF, 0x80, 0x06, 0x01 };
    hid_report_input(hid, 0, report, sizeof(report));
    GamepadState state = {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &state), ERROR_NONE);
    CHECK_EQ(state.axes[GAMEPAD_AXIS_LEFT_X], 32767);
    CHECK_EQ(state.buttons, bit(GAMEPAD_BUTTON_SOUTH) | bit(GAMEPAD_BUTTON_DPAD_LEFT));
    CHECK_EQ(state.hats[0], GAMEPAD_HAT_UP);

    // A truncated report has no Y value, which would otherwise read as 0 (full deflection)
    const uint8_t truncated[] = { 0x80 };
    hid_report_input(hid, 0, truncated, sizeof(truncated));
    GamepadState after = {};
    REQUIRE_EQ(gamepad_get_state(gamepad, &after), ERROR_NONE);
    CHECK_EQ(after.axes[GAMEPAD_AXIS_LEFT_X], state.axes[GAMEPAD_AXIS_LEFT_X]);
    CHECK_EQ(after.axes[GAMEPAD_AXIS_LEFT_Y], state.axes[GAMEPAD_AXIS_LEFT_Y]);
    CHECK_EQ(after.buttons, state.buttons);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

TEST_CASE("generic HID driver releases the controls of a gamepad that is removed") {
    HidDeviceConfig config;
    Device* hid = nullptr;
    Device* gamepad = add_xbox(hid, config, "gamepad_test_removed");
    REQUIRE(gamepad != nullptr);
    send_xbox_report(hid, 0x8000, 0x0001);

    TaskEventGroup group {};
    task_event_group_construct(&group);
    GamepadEventSubscription sub {};
    REQUIRE_EQ(gamepad_subscribe(gamepad, &sub, &group), ERROR_NONE);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    GamepadEvent event {};
    REQUIRE_EQ(gamepad_poll(&sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, GAMEPAD_EVENT_BUTTON);
    CHECK_EQ(event.index, GAMEPAD_BUTTON_SOUTH);
    CHECK_FALSE(event.pressed);

    CHECK_EQ(gamepad_unsubscribe(gamepad, &sub), ERROR_NONE);
    task_event_group_destruct(&group);
}
