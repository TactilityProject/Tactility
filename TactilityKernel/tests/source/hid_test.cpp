#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/hid.h>
#include <tactility/drivers/hid_consumer.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/mouse.h>

#include <cstring>
#include <vector>

// Boot protocol keyboard: modifiers, reserved byte, 6 keys, and 5 LEDs as output
static const uint8_t KEYBOARD_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};

// Mouse with 3 buttons and a wheel (report id 1) and a Consumer Control array (report id 2)
static const uint8_t MOUSE_CONSUMER_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
    0xC0, 0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02, 0x15, 0x00, 0x26, 0x9C, 0x02, 0x19, 0x00, 0x2A, 0x9C, 0x02,
    0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0,
};

TEST_CASE("hid_descriptor_parse splits a boot keyboard into its fields") {
    HidField fields[8];
    REQUIRE_EQ(hid_descriptor_parse(KEYBOARD_DESCRIPTOR, sizeof(KEYBOARD_DESCRIPTOR), fields, 8), 3);

    // Modifiers: one Variable field with a usage range
    CHECK_EQ(fields[0].type, HID_REPORT_INPUT);
    CHECK_EQ(fields[0].application, HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_KEYBOARD));
    CHECK_EQ(fields[0].usage_page, HID_PAGE_KEYBOARD);
    CHECK_EQ(fields[0].usage_min, 0xE0);
    CHECK_EQ(fields[0].usage_max, 0xE7);
    CHECK_EQ(fields[0].count, 8);
    CHECK_EQ(fields[0].bit_offset, 0);
    CHECK((fields[0].flags & HID_FIELD_FLAG_VARIABLE) != 0);

    // LEDs are an output report with their own offsets
    CHECK_EQ(fields[1].type, HID_REPORT_OUTPUT);
    CHECK_EQ(fields[1].usage_page, HID_PAGE_LED);
    CHECK_EQ(fields[1].bit_offset, 0);
    CHECK_EQ(fields[1].count, 5);

    // Keys: an Array field after the reserved byte
    CHECK_EQ(fields[2].type, HID_REPORT_INPUT);
    CHECK_EQ(fields[2].bit_offset, 16);
    CHECK_EQ(fields[2].bit_size, 8);
    CHECK_EQ(fields[2].count, 6);
    CHECK((fields[2].flags & HID_FIELD_FLAG_VARIABLE) == 0);

    CHECK_FALSE(hid_descriptor_uses_report_ids(KEYBOARD_DESCRIPTOR, sizeof(KEYBOARD_DESCRIPTOR)));
}

TEST_CASE("hid_descriptor_parse handles report ids, usage lists and signed values") {
    HidField fields[8];
    REQUIRE_EQ(hid_descriptor_parse(MOUSE_CONSUMER_DESCRIPTOR, sizeof(MOUSE_CONSUMER_DESCRIPTOR), fields, 8), 5);
    CHECK(hid_descriptor_uses_report_ids(MOUSE_CONSUMER_DESCRIPTOR, sizeof(MOUSE_CONSUMER_DESCRIPTOR)));

    CHECK_EQ(fields[0].report_id, 1);
    CHECK_EQ(fields[0].usage_page, HID_PAGE_BUTTON);

    // X, Y and Wheel are split into fields of their own
    CHECK_EQ(fields[1].usage_min, HID_USAGE_GENERIC_DESKTOP_X);
    CHECK_EQ(fields[1].bit_offset, 8);
    CHECK_EQ(fields[2].usage_min, HID_USAGE_GENERIC_DESKTOP_Y);
    CHECK_EQ(fields[2].bit_offset, 16);
    CHECK_EQ(fields[3].usage_min, HID_USAGE_GENERIC_DESKTOP_WHEEL);
    CHECK_EQ(fields[3].bit_offset, 24);
    CHECK((fields[3].flags & HID_FIELD_FLAG_RELATIVE) != 0);
    CHECK((fields[3].flags & HID_FIELD_FLAG_SIGNED) != 0);

    // The consumer report starts at offset 0 of its own report id
    CHECK_EQ(fields[4].report_id, 2);
    CHECK_EQ(fields[4].bit_offset, 0);
    CHECK_EQ(fields[4].application, HID_USAGE_ID(HID_PAGE_CONSUMER, 0x01));
    CHECK_EQ(fields[4].logical_max, 0x29C);

    const uint8_t mouse_report[] = { 0x05, 0xFE, 0x03, 0xFF };
    CHECK_EQ(hid_field_get_value(&fields[0], mouse_report, sizeof(mouse_report), 0), 1);
    CHECK_EQ(hid_field_get_value(&fields[0], mouse_report, sizeof(mouse_report), 1), 0);
    CHECK_EQ(hid_field_get_value(&fields[0], mouse_report, sizeof(mouse_report), 2), 1);
    CHECK_EQ(hid_field_get_value(&fields[1], mouse_report, sizeof(mouse_report), 0), -2);
    CHECK_EQ(hid_field_get_value(&fields[2], mouse_report, sizeof(mouse_report), 0), 3);
    CHECK_EQ(hid_field_get_value(&fields[3], mouse_report, sizeof(mouse_report), 0), -1);
    // Too short
    CHECK_EQ(hid_field_get_value(&fields[3], mouse_report, 3, 0), 0);

    const uint8_t consumer_report[] = { 0xE9, 0x00 };
    const int32_t value = hid_field_get_value(&fields[4], consumer_report, sizeof(consumer_report), 0);
    CHECK_EQ(hid_field_get_usage(&fields[4], 0, value), HID_CONSUMER_USAGE_VOLUME_INCREMENT);
    CHECK_EQ(hid_field_get_usage(&fields[4], 0, 0x300), 0);
}

TEST_CASE("The values of an array field with a usage list select the listed usages") {
    // Values 1 to 20 select Play/Pause, Mute, Volume Up, Next Track, a usage of another page and 15 others
    std::vector<uint8_t> descriptor = {
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x01, 0x25, 0x14, 0x75, 0x08, 0x95, 0x02,
        0x09, 0xCD, 0x09, 0xE2, 0x0A, 0xE9, 0x00, 0x09, 0xB5, 0x0B, 0x30, 0x00, 0x01, 0x00,
    };
    for (uint8_t usage = 0x60; usage < 0x6F; usage++) {
        descriptor.insert(descriptor.end(), { 0x09, usage });
    }
    descriptor.insert(descriptor.end(), { 0x81, 0x00, 0xC0 });

    HidField field;
    REQUIRE_EQ(hid_descriptor_parse(descriptor.data(), descriptor.size(), &field, 1), 1);
    CHECK_EQ(field.usage_page, HID_PAGE_CONSUMER);
    CHECK_EQ(field.usage_min, 0x60);
    CHECK_EQ(field.usage_max, 0xE9);
    CHECK_EQ(hid_field_get_usage(&field, 0, 0), 0);
    CHECK_EQ(hid_field_get_usage(&field, 0, 1), 0xCD);
    CHECK_EQ(hid_field_get_usage(&field, 0, 2), 0xE2);
    CHECK_EQ(hid_field_get_usage(&field, 1, 3), 0xE9);
    CHECK_EQ(hid_field_get_usage(&field, 0, 4), 0xB5);
    CHECK_EQ(hid_field_get_usage(&field, 0, 5), 0);
    CHECK_EQ(hid_field_get_usage(&field, 0, 6), 0x60);
    CHECK_EQ(hid_field_get_usage(&field, 0, 20), 0x6E);
    CHECK_EQ(hid_field_get_usage(&field, 0, 21), 0);
}

TEST_CASE("Usages of an array field that are listed after a usage page change are on that page") {
    // Values 1 to 4 select Mute, the X axis of the Generic Desktop page, a long Volume Up and Volume Down
    const uint8_t descriptor[] = {
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x01, 0x25, 0x04, 0x75, 0x08, 0x95, 0x01,
        0x09, 0xE2, 0x05, 0x01, 0x09, 0x30, 0x0B, 0xE9, 0x00, 0x0C, 0x00, 0x05, 0x0C, 0x09, 0xEA, 0x81, 0x00, 0xC0,
    };
    HidField field;
    REQUIRE_EQ(hid_descriptor_parse(descriptor, sizeof(descriptor), &field, 1), 1);
    CHECK_EQ(field.usage_page, HID_PAGE_CONSUMER);
    CHECK_EQ(field.usage_min, 0xE2);
    CHECK_EQ(field.usage_max, 0xEA);
    CHECK_EQ(hid_field_get_usage(&field, 0, 1), 0xE2);
    CHECK_EQ(hid_field_get_usage(&field, 0, 2), 0);
    CHECK_EQ(hid_field_get_usage(&field, 0, 3), 0xE9);
    CHECK_EQ(hid_field_get_usage(&field, 0, 4), 0xEA);
}

TEST_CASE("hid_descriptor_parse returns the full count when the output is too small") {
    HidField fields[1];
    CHECK_EQ(hid_descriptor_parse(MOUSE_CONSUMER_DESCRIPTOR, sizeof(MOUSE_CONSUMER_DESCRIPTOR), fields, 1), 5);
    CHECK_EQ(hid_descriptor_parse(nullptr, 0, fields, 1), 0);
}

// region Fake transport

struct FakeTransport {
    int sent_count = 0;
    HidReportType sent_type = HID_REPORT_INPUT;
    uint8_t sent_id = 0;
    uint8_t sent_data[8] = {};
    size_t sent_length = 0;
};

static error_t fake_send_report(void* context, HidReportType type, uint8_t report_id, const uint8_t* data, size_t length) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->sent_count++;
    transport->sent_type = type;
    transport->sent_id = report_id;
    transport->sent_length = length < sizeof(transport->sent_data) ? length : sizeof(transport->sent_data);
    memcpy(transport->sent_data, data, transport->sent_length);
    return ERROR_NONE;
}

static const HidTransportApi FAKE_TRANSPORT_API = {
    .send_report = fake_send_report,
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

static Device* get_started(const char* name) {
    Device* device = nullptr;
    if (device_get_by_name(name, &device) != ERROR_NONE) {
        return nullptr;
    }
    device_put(device);
    return device;
}

// endregion

TEST_CASE("generic HID driver creates a keyboard and translates its reports") {
    FakeTransport transport;
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0, 0, 0 },
        .report_descriptor = KEYBOARD_DESCRIPTOR,
        .report_descriptor_length = sizeof(KEYBOARD_DESCRIPTOR),
        .transport = &FAKE_TRANSPORT_API,
        .transport_context = &transport,
    };
    Device* hid = add_hid("hid_test_kb", config);
    REQUIRE(hid != nullptr);
    CHECK_EQ(device_get_type(hid), &HID_DEVICE_TYPE);

    Device* keyboard = get_started("hid_test_kb_keyboard");
    REQUIRE(keyboard != nullptr);
    CHECK_EQ(device_get_type(keyboard), &KEYBOARD_TYPE);
    CHECK(get_started("hid_test_kb_mouse") == nullptr);

    // The LEDs are set on start: Num Lock is on
    CHECK_EQ(transport.sent_count, 1);
    CHECK_EQ(transport.sent_type, HID_REPORT_OUTPUT);
    CHECK_EQ(transport.sent_length, 1);
    CHECK_EQ(transport.sent_data[0], 0x01);

    KeyboardKeyData key;
    const uint8_t shift_a[] = { KEYBOARD_HID_MOD_LEFT_SHIFT, 0, 0x04, 0, 0, 0, 0, 0 };
    hid_report_input(hid, 0, shift_a, sizeof(shift_a));
    REQUIRE_EQ(keyboard_read_key(keyboard, &key), ERROR_NONE);
    CHECK_EQ(key.key, (uint32_t)'A');
    CHECK(key.pressed);
    CHECK_EQ(key.hid_keycode, 0x04);
    CHECK_EQ(key.modifiers, KEYBOARD_MODIFIER_SHIFT);

    // Shift released while the key is held, then the key: the release reports the pressed key
    const uint8_t a[] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
    hid_report_input(hid, 0, a, sizeof(a));
    const uint8_t none[8] = {};
    hid_report_input(hid, 0, none, sizeof(none));
    REQUIRE_EQ(keyboard_read_key(keyboard, &key), ERROR_NONE);
    CHECK_EQ(key.key, (uint32_t)'A');
    CHECK_FALSE(key.pressed);
    REQUIRE_EQ(keyboard_read_key(keyboard, &key), ERROR_NONE);
    CHECK_EQ(key.key, 0u);

    // Caps Lock toggles the LED and changes letters, it isn't a key of its own
    const uint8_t caps_lock[] = { 0, 0, 0x39, 0, 0, 0, 0, 0 };
    hid_report_input(hid, 0, caps_lock, sizeof(caps_lock));
    hid_report_input(hid, 0, none, sizeof(none));
    CHECK_EQ(transport.sent_count, 2);
    CHECK_EQ(transport.sent_data[0], 0x03);
    hid_report_input(hid, 0, a, sizeof(a));
    REQUIRE_EQ(keyboard_read_key(keyboard, &key), ERROR_NONE);
    CHECK_EQ(key.key, (uint32_t)'A');
    CHECK(key.pressed);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK(get_started("hid_test_kb_keyboard") == nullptr);
}

struct ConsumerEvents {
    int count = 0;
    Device* device = nullptr;
    uint16_t usage = 0;
    bool pressed = false;
};

static ConsumerEvents consumer_events;

static void on_consumer_key(Device* device, uint16_t usage, bool pressed, void*) {
    consumer_events.count++;
    consumer_events.device = device;
    consumer_events.usage = usage;
    consumer_events.pressed = pressed;
}

TEST_CASE("generic HID driver creates a mouse and emits consumer keys") {
    HidDeviceConfig config = {
        .info = { HID_BUS_BLUETOOTH, 0, 0, 0 },
        .report_descriptor = MOUSE_CONSUMER_DESCRIPTOR,
        .report_descriptor_length = sizeof(MOUSE_CONSUMER_DESCRIPTOR),
        .transport = &FAKE_TRANSPORT_API,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("hid_test_mouse", config);
    REQUIRE(hid != nullptr);
    CHECK(get_started("hid_test_mouse_keyboard") == nullptr);
    Device* mouse = get_started("hid_test_mouse_mouse");
    REQUIRE(mouse != nullptr);

    const uint8_t move[] = { 0x02, 0x05, 0xFD, 0x01 };
    hid_report_input(hid, 1, move, sizeof(move));
    hid_report_input(hid, 1, move, sizeof(move));
    int32_t dx = 0;
    int32_t dy = 0;
    CHECK_EQ(mouse_read_delta(mouse, &dx, &dy), ERROR_NONE);
    CHECK_EQ(dx, 10);
    CHECK_EQ(dy, -6);
    int32_t wheel = 0;
    CHECK_EQ(mouse_read_wheel(mouse, &wheel), ERROR_NONE);
    CHECK_EQ(wheel, 2);
    bool pressed = false;
    CHECK_EQ(mouse_get_button_pressed(mouse, 1, &pressed), ERROR_NONE);
    CHECK(pressed);
    CHECK_EQ(mouse_get_button_pressed(mouse, 0, &pressed), ERROR_NONE);
    CHECK_FALSE(pressed);

    consumer_events = {};
    REQUIRE_EQ(hid_consumer_key_callback_add(on_consumer_key, nullptr), ERROR_NONE);
    const uint8_t play_pause[] = { HID_CONSUMER_USAGE_PLAY_PAUSE, 0x00 };
    hid_report_input(hid, 2, play_pause, sizeof(play_pause));
    CHECK_EQ(consumer_events.count, 1);
    CHECK_EQ(consumer_events.device, hid);
    CHECK_EQ(consumer_events.usage, HID_CONSUMER_USAGE_PLAY_PAUSE);
    CHECK(consumer_events.pressed);

    // Removing the device releases the held key
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK_EQ(consumer_events.count, 2);
    CHECK_FALSE(consumer_events.pressed);
    CHECK_EQ(hid_consumer_key_callback_remove(on_consumer_key, nullptr), ERROR_NONE);
    CHECK_EQ(hid_consumer_key_callback_remove(on_consumer_key, nullptr), ERROR_NOT_FOUND);
}

static Device* vendor_input_device = nullptr;

static void vendor_on_input_report(Device* device, uint8_t, const uint8_t*, size_t) {
    vendor_input_device = device;
}

static const HidDriverApi VENDOR_API = {
    .on_input_report = vendor_on_input_report,
};

static Driver vendor_driver = {
    .name = "hid_test_vendor",
    .compatible = (const char*[]) { "hid,1234", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &VENDOR_API,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

TEST_CASE("hid_device_add_start prefers a driver of the vendor over the generic driver") {
    REQUIRE_EQ(driver_construct_add(&vendor_driver), ERROR_NONE);

    HidDeviceConfig vendor_config = {
        .info = { HID_BUS_USB, 0x1234, 0x5678, 1 },
        .report_descriptor = nullptr,
        .report_descriptor_length = 0,
        .transport = nullptr,
        .transport_context = nullptr,
    };
    Device* vendor_hid = add_hid("hid_test_vendor0", vendor_config);
    REQUIRE(vendor_hid != nullptr);
    CHECK_EQ(device_get_driver(vendor_hid), &vendor_driver);
    const uint8_t report[] = { 1 };
    hid_report_input(vendor_hid, 0, report, sizeof(report));
    CHECK_EQ(vendor_input_device, vendor_hid);
    CHECK_EQ(hid_send_report(vendor_hid, HID_REPORT_OUTPUT, 0, report, sizeof(report)), ERROR_NOT_SUPPORTED);
    HidInfo info;
    CHECK_EQ(hid_get_info(vendor_hid, &info), ERROR_NONE);
    CHECK_EQ(info.product_id, 0x5678);

    // Another vendor falls back to the generic driver, which uses the boot keyboard layout without a descriptor
    HidDeviceConfig other_config = vendor_config;
    other_config.info.vendor_id = 0x1111;
    Device* other_hid = add_hid("hid_test_other0", other_config);
    REQUIRE(other_hid != nullptr);
    CHECK_NE(device_get_driver(other_hid), &vendor_driver);
    CHECK(get_started("hid_test_other0_keyboard") != nullptr);

    CHECK_EQ(device_destroy(vendor_hid), ERROR_NONE);
    CHECK_EQ(device_destroy(other_hid), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&vendor_driver), ERROR_NONE);
}

static Driver product_driver = {
    .name = "hid_test_product",
    .compatible = (const char*[]) { "hid,4321:0001", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &VENDOR_API,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

static Driver busy_vendor_driver = {
    .name = "hid_test_busy_vendor",
    .compatible = (const char*[]) { "hid,4322", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &VENDOR_API,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

TEST_CASE("a HID device on the generic driver moves to a driver of its product that is added later") {
    HidDeviceConfig config = {
        .info = { HID_BUS_BLUETOOTH, 0x4321, 0x0001, 1 },
        .report_descriptor = nullptr,
        .report_descriptor_length = 0,
        .transport = nullptr,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("hid_test_late0", config);
    REQUIRE(hid != nullptr);
    Driver* generic = device_get_driver(hid);
    CHECK(get_started("hid_test_late0_keyboard") != nullptr);

    REQUIRE_EQ(driver_construct_add(&product_driver), ERROR_NONE);
    CHECK_EQ(device_get_driver(hid), &product_driver);
    CHECK(device_is_ready(hid));
    CHECK(get_started("hid_test_late0_keyboard") == nullptr);
    vendor_input_device = nullptr;
    const uint8_t report[] = { 1 };
    hid_report_input(hid, 0, report, sizeof(report));
    CHECK_EQ(vendor_input_device, hid);
    CHECK_NE(device_get_driver(hid), generic);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&product_driver), ERROR_NONE);
}

TEST_CASE("a HID device moves to a vendor driver while one of its children is held") {
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0x4322, 0x0001, 1 },
        .report_descriptor = nullptr,
        .report_descriptor_length = 0,
        .transport = nullptr,
        .transport_context = nullptr,
    };
    Device* hid = add_hid("hid_test_busy0", config);
    REQUIRE(hid != nullptr);
    Driver* generic = device_get_driver(hid);
    Device* keyboard = nullptr;
    REQUIRE_EQ(device_get_by_name("hid_test_busy0_keyboard", &keyboard), ERROR_NONE);

    REQUIRE_EQ(driver_construct_add(&busy_vendor_driver), ERROR_NONE);
    CHECK_NE(device_get_driver(hid), generic);
    CHECK(device_is_ready(hid));
    // The holder keeps the memory of the removed keyboard
    CHECK_FALSE(device_is_added(keyboard));
    CHECK_EQ(get_started("hid_test_busy0_keyboard"), nullptr);

    device_put(keyboard);
    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&busy_vendor_driver), ERROR_NONE);
}

// Keyboard with its LEDs in byte 1 of a 2 byte output report, and a mouse without a wheel
// that sends its buttons in report 1 and its movement in report 2
static const uint8_t SPLIT_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x03,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x91, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x03, 0x95, 0x03, 0x75, 0x01, 0x91, 0x02,
    0x95, 0x01, 0x75, 0x0D, 0x91, 0x01,
    0xC0,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
    0x85, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0,
};

TEST_CASE("hid_descriptor_get_report_length counts the padding of a report") {
    CHECK_EQ(hid_descriptor_get_report_length(SPLIT_DESCRIPTOR, sizeof(SPLIT_DESCRIPTOR), HID_REPORT_OUTPUT, 3), 3);
    CHECK_EQ(hid_descriptor_get_report_length(SPLIT_DESCRIPTOR, sizeof(SPLIT_DESCRIPTOR), HID_REPORT_INPUT, 2), 2);
    CHECK_EQ(hid_descriptor_get_report_length(SPLIT_DESCRIPTOR, sizeof(SPLIT_DESCRIPTOR), HID_REPORT_FEATURE, 1), 0);
    CHECK_EQ(hid_descriptor_get_report_length(KEYBOARD_DESCRIPTOR, sizeof(KEYBOARD_DESCRIPTOR), HID_REPORT_OUTPUT, 0), 1);
}

TEST_CASE("hid_descriptor_parse leaves out fields beyond the offsets of HidField") {
    // 258 values of 255 bits as padding, then one byte of data
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75, 0xFF, 0x96, 0x02, 0x01, 0x81, 0x01,
        0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x01, 0x81, 0x00, 0xC0,
    };
    HidField fields[4];
    CHECK_EQ(hid_descriptor_parse(descriptor, sizeof(descriptor), fields, 4), 0);
}

TEST_CASE("generic HID driver keeps held controls of other reports and sends the whole LED report") {
    FakeTransport transport;
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0, 0, 0 },
        .report_descriptor = SPLIT_DESCRIPTOR,
        .report_descriptor_length = sizeof(SPLIT_DESCRIPTOR),
        .transport = &FAKE_TRANSPORT_API,
        .transport_context = &transport,
    };
    Device* hid = add_hid("hid_test_split", config);
    REQUIRE(hid != nullptr);

    // Num Lock is bit 0 of byte 1
    CHECK_EQ(transport.sent_count, 1);
    CHECK_EQ(transport.sent_id, 3);
    REQUIRE_EQ(transport.sent_length, 3);
    CHECK_EQ(transport.sent_data[0], 0x00);
    CHECK_EQ(transport.sent_data[1], 0x01);

    Device* mouse = get_started("hid_test_split_mouse");
    REQUIRE(mouse != nullptr);
    const uint8_t left_button[] = { 0x01 };
    hid_report_input(hid, 1, left_button, sizeof(left_button));
    const uint8_t move[] = { 0x04, 0x02 };
    hid_report_input(hid, 2, move, sizeof(move));
    bool pressed = false;
    CHECK_EQ(mouse_get_button_pressed(mouse, 0, &pressed), ERROR_NONE);
    CHECK(pressed);
    const uint8_t no_buttons[] = { 0x00 };
    hid_report_input(hid, 1, no_buttons, sizeof(no_buttons));
    CHECK_EQ(mouse_get_button_pressed(mouse, 0, &pressed), ERROR_NONE);
    CHECK_FALSE(pressed);

    int32_t wheel = 5;
    CHECK_EQ(mouse_read_wheel(mouse, &wheel), ERROR_NOT_SUPPORTED);
    CHECK_EQ(wheel, 0);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
}

TEST_CASE("device_destroy removes a HID device whose child is held") {
    FakeTransport transport;
    HidDeviceConfig config = {
        .info = { HID_BUS_USB, 0, 0, 0 },
        .report_descriptor = KEYBOARD_DESCRIPTOR,
        .report_descriptor_length = sizeof(KEYBOARD_DESCRIPTOR),
        .transport = &FAKE_TRANSPORT_API,
        .transport_context = &transport,
    };
    Device* hid = add_hid("hid_test_held", config);
    REQUIRE(hid != nullptr);
    Device* keyboard = nullptr;
    REQUIRE_EQ(device_get_by_name("hid_test_held_keyboard", &keyboard), ERROR_NONE);

    CHECK_EQ(device_destroy(hid), ERROR_NONE);
    CHECK_FALSE(device_is_added(keyboard));
    Device* found = nullptr;
    CHECK_EQ(device_get_by_name("hid_test_held", &found), ERROR_NOT_FOUND);
    device_put(keyboard);
}

static int duplicate_calls = 0;

static void on_duplicate_key(Device*, uint16_t, bool, void*) {
    duplicate_calls++;
}

TEST_CASE("hid_consumer_key_callback_remove removes every registration of a callback") {
    REQUIRE_EQ(hid_consumer_key_callback_add(on_duplicate_key, nullptr), ERROR_NONE);
    REQUIRE_EQ(hid_consumer_key_callback_add(on_duplicate_key, nullptr), ERROR_NONE);
    CHECK_EQ(hid_consumer_key_callback_remove(on_duplicate_key, nullptr), ERROR_NONE);
    duplicate_calls = 0;
    hid_emit_consumer_key(nullptr, HID_CONSUMER_USAGE_PLAY_PAUSE, true);
    CHECK_EQ(duplicate_calls, 0);
}
