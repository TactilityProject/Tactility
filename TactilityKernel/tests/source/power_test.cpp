#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/drivers/sleep_controller.h>
#include <tactility/power.h>
#include <tactility/system_event.h>

// Tests the fallback to the deprecated API
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <tactility/system_restart.h>

namespace {

struct FakeController {
    PowerAction supported;
    error_t result;
    int request_count;
    uint32_t wake_after_ms;
    PowerWakeCause wake_cause;
};

int call_order = 0;
int prepare_order = 0;
int resumed_order = 0;
int request_order = 0;
int prepare_count = 0;
int resumed_count = 0;
int legacy_prepare_order = 0;
PowerAction prepare_action = POWER_ACTION_RESTART;
PowerWakeCause prepare_wake_cause = POWER_WAKE_CAUSE_NONE;
PowerWakeCause resumed_wake_cause = POWER_WAKE_CAUSE_NONE;
error_t nested_request_result = ERROR_NONE;

void on_prepare(SystemEvent* event, void*) {
    prepare_order = ++call_order;
    prepare_count++;
    prepare_action = reinterpret_cast<const PowerEvent*>(event->data)->action;
    prepare_wake_cause = reinterpret_cast<const PowerEvent*>(event->data)->wake_cause;
}

void on_resumed(SystemEvent* event, void*) {
    resumed_wake_cause = reinterpret_cast<const PowerEvent*>(event->data)->wake_cause;
    resumed_order = ++call_order;
    resumed_count++;
}

void on_legacy_prepare(SystemEvent*, void*) {
    legacy_prepare_order = ++call_order;
}

void subscribe() {
    CHECK_EQ(system_event_callback_add(KERNEL_EVENT_POWER_PREPARE, on_prepare, nullptr), ERROR_NONE);
    CHECK_EQ(system_event_callback_add(KERNEL_EVENT_POWER_RESUMED, on_resumed, nullptr), ERROR_NONE);
}

void unsubscribe() {
    CHECK_EQ(system_event_callback_remove(KERNEL_EVENT_POWER_PREPARE, on_prepare), ERROR_NONE);
    CHECK_EQ(system_event_callback_remove(KERNEL_EVENT_POWER_RESUMED, on_resumed), ERROR_NONE);
}

bool fake_supports(Device* device, PowerAction action) {
    return static_cast<const FakeController*>(device->config)->supported == action;
}

error_t fake_request(Device* device, PowerAction, uint32_t wake_after_ms) {
    auto* controller = static_cast<FakeController*>(const_cast<void*>(device->config));
    controller->request_count++;
    controller->wake_after_ms = wake_after_ms;
    request_order = ++call_order;
    return controller->result;
}

PowerWakeCause fake_get_wake_cause(Device* device) {
    return static_cast<const FakeController*>(device->config)->wake_cause;
}

const PowerControllerApi fake_api = {
    .supports = fake_supports,
    .request = fake_request,
    .get_wake_sources = nullptr,
    .get_wake_cause = fake_get_wake_cause,
};

Driver fake_driver = {
    .name = "fake_power_controller_driver",
    .compatible = (const char*[]) { "power_test,fake", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fake_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

void add(Device& device) {
    CHECK_EQ(device_construct_add(&device, "power_test,fake"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);
}

void remove(Device& device) {
    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

void reset_order() {
    call_order = 0;
    prepare_order = 0;
    resumed_order = 0;
    request_order = 0;
    prepare_count = 0;
    resumed_count = 0;
    legacy_prepare_order = 0;
}

int restart_count = 0;

void count_restart() {
    restart_count++;
}

} // namespace

TEST_CASE("power_request without a power controller is not supported") {
    CHECK_FALSE(power_is_supported(POWER_ACTION_SUSPEND));
    CHECK_EQ(power_request(POWER_ACTION_SUSPEND, 0), ERROR_NOT_SUPPORTED);
}

TEST_CASE("power_request emits the events around the controller request") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_LIGHT_SLEEP, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "fake_power_controller", .config = &controller, .parent = nullptr };
    add(device);
    subscribe();

    CHECK(power_is_supported(POWER_ACTION_LIGHT_SLEEP));
    CHECK_FALSE(power_is_supported(POWER_ACTION_DEEP_SLEEP));

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_LIGHT_SLEEP, 1500), ERROR_NONE);
    CHECK_EQ(prepare_action, POWER_ACTION_LIGHT_SLEEP);
    CHECK_EQ(prepare_order, 1);
    CHECK_EQ(request_order, 2);
    CHECK_EQ(resumed_order, 3);
    CHECK_EQ(controller.wake_after_ms, 1500);

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_DEEP_SLEEP, 0), ERROR_NOT_SUPPORTED);
    CHECK_EQ(prepare_order, 0);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}

TEST_CASE("power_request tries the next controller when one fails") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController failing { .supported = POWER_ACTION_POWER_OFF, .result = ERROR_RESOURCE, .request_count = 0, .wake_after_ms = 0 };
    FakeController working { .supported = POWER_ACTION_POWER_OFF, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device failing_device { .name = "failing_power_controller", .config = &failing, .parent = nullptr };
    Device working_device { .name = "working_power_controller", .config = &working, .parent = nullptr };
    add(failing_device);
    add(working_device);

    CHECK_EQ(power_request(POWER_ACTION_POWER_OFF, 0), ERROR_NONE);
    CHECK_EQ(failing.request_count, 1);
    CHECK_EQ(working.request_count, 1);

    working.result = ERROR_RESOURCE;
    CHECK_EQ(power_request(POWER_ACTION_POWER_OFF, 0), ERROR_RESOURCE);

    remove(working_device);
    remove(failing_device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}

TEST_CASE("power_request restarts with the deprecated restart function when no controller can") {
    restart_count = 0;
    system_restart_set_function(count_restart);
    CHECK(power_is_supported(POWER_ACTION_RESTART));
    CHECK_EQ(power_request(POWER_ACTION_RESTART, 0), ERROR_NONE);
    CHECK_EQ(restart_count, 1);

    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_RESTART, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "fake_restart_controller", .config = &controller, .parent = nullptr };
    add(device);
    CHECK_EQ(power_request(POWER_ACTION_RESTART, 0), ERROR_NONE);
    CHECK_EQ(controller.request_count, 1);
    CHECK_EQ(restart_count, 1);
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);

    system_restart_set_function(nullptr);
    CHECK_FALSE(power_is_supported(POWER_ACTION_RESTART));
}

namespace {

int power_supply_off_count = 0;

bool ps_supports_property(Device*, PowerSupplyProperty) { return false; }
error_t ps_get_property(Device*, PowerSupplyProperty, PowerSupplyPropertyValue*) { return ERROR_NOT_SUPPORTED; }
bool ps_false(Device*) { return false; }
error_t ps_set(Device*, bool) { return ERROR_NOT_SUPPORTED; }
bool ps_supports_power_off(Device*) { return true; }

error_t ps_power_off(Device*) {
    power_supply_off_count++;
    return ERROR_NONE;
}

const PowerSupplyApi fake_power_supply_api = {
    .supports_property = ps_supports_property,
    .get_property = ps_get_property,
    .supports_charge_control = ps_false,
    .is_allowed_to_charge = ps_false,
    .set_allowed_to_charge = ps_set,
    .supports_quick_charge = ps_false,
    .is_quick_charge_enabled = ps_false,
    .set_quick_charge_enabled = ps_set,
    .supports_power_off = ps_supports_power_off,
    .power_off = ps_power_off,
};

Driver fake_power_supply_driver = {
    .name = "fake_power_supply_driver",
    .compatible = (const char*[]) { "power_test,fake-power-supply", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fake_power_supply_api,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr,
};

} // namespace

TEST_CASE("power_request powers off with a deprecated power supply when no controller can") {
    power_supply_off_count = 0;
    CHECK_EQ(driver_construct_add(&fake_power_supply_driver), ERROR_NONE);
    Device device { .name = "fake_power_supply", .config = nullptr, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,fake-power-supply"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);

    CHECK(power_is_supported(POWER_ACTION_POWER_OFF));
    CHECK_EQ(power_request(POWER_ACTION_POWER_OFF, 0), ERROR_NONE);
    CHECK_EQ(power_supply_off_count, 1);

    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_power_supply_driver), ERROR_NONE);
}

TEST_CASE("power_request emits the resumed event after a failure but not after a power off") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_POWER_OFF, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "fake_power_off_controller", .config = &controller, .parent = nullptr };
    add(device);
    subscribe();

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_POWER_OFF, 0), ERROR_NONE);
    CHECK_EQ(prepare_count, 1);
    CHECK_EQ(resumed_count, 0);

    reset_order();
    controller.result = ERROR_RESOURCE;
    CHECK_EQ(power_request(POWER_ACTION_POWER_OFF, 0), ERROR_RESOURCE);
    CHECK_EQ(prepare_order, 1);
    CHECK_EQ(request_order, 2);
    CHECK_EQ(resumed_order, 3);
    CHECK_EQ(resumed_count, 1);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}

TEST_CASE("power_request skips a controller that is not started") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_SUSPEND, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "stopped_power_controller", .config = &controller, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,fake"), ERROR_NONE);

    CHECK_FALSE(power_is_supported(POWER_ACTION_SUSPEND));
    CHECK_EQ(power_request(POWER_ACTION_SUSPEND, 0), ERROR_NOT_SUPPORTED);
    CHECK_EQ(controller.request_count, 0);

    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}

TEST_CASE("power_request restarts with the deprecated restart function when the controllers fail") {
    restart_count = 0;
    system_restart_set_function(count_restart);
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_RESTART, .result = ERROR_RESOURCE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "failing_restart_controller", .config = &controller, .parent = nullptr };
    add(device);
    subscribe();

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_RESTART, 0), ERROR_NONE);
    CHECK_EQ(controller.request_count, 1);
    CHECK_EQ(restart_count, 1);
    CHECK_EQ(resumed_count, 0);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
    system_restart_set_function(nullptr);
}

namespace {

error_t nested_request(Device* device, PowerAction action, uint32_t wake_after_ms) {
    nested_request_result = power_request(POWER_ACTION_LIGHT_SLEEP, 0);
    return fake_request(device, action, wake_after_ms);
}

const PowerControllerApi nested_api = {
    .supports = fake_supports,
    .request = nested_request,
};

Driver nested_driver = {
    .name = "nested_power_controller_driver",
    .compatible = (const char*[]) { "power_test,nested", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &nested_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

} // namespace

TEST_CASE("power_request refuses a request while another one is in progress") {
    CHECK_EQ(driver_construct_add(&nested_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_LIGHT_SLEEP, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "nested_power_controller", .config = &controller, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,nested"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);

    nested_request_result = ERROR_NONE;
    CHECK_EQ(power_request(POWER_ACTION_LIGHT_SLEEP, 0), ERROR_NONE);
    CHECK_EQ(nested_request_result, ERROR_RESOURCE_BUSY);
    CHECK_EQ(power_request(POWER_ACTION_LIGHT_SLEEP, 0), ERROR_NONE);

    remove(device);
    CHECK_EQ(driver_remove_destruct(&nested_driver), ERROR_NONE);
}

namespace {

int deep_sleep_count = 0;

error_t fake_deep_sleep(Device*) {
    deep_sleep_count++;
    request_order = ++call_order;
    return ERROR_NONE;
}

const SleepControllerApi fake_sleep_controller_api = {
    .deep_sleep = fake_deep_sleep,
};

Driver fake_sleep_controller_driver = {
    .name = "power_test_sleep_controller_driver",
    .compatible = (const char*[]) { "power_test,fake-sleep-controller", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fake_sleep_controller_api,
    .device_type = &SLEEP_CONTROLLER_TYPE,
    .internal = nullptr,
};

} // namespace

TEST_CASE("power_request sleeps with a deprecated sleep controller when no controller can, but not on a timer") {
    deep_sleep_count = 0;
    CHECK_EQ(driver_construct_add(&fake_sleep_controller_driver), ERROR_NONE);
    Device device { .name = "fake_sleep_controller", .config = nullptr, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,fake-sleep-controller"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);
    subscribe();
    CHECK_EQ(system_event_callback_add(KERNEL_EVENT_DEEP_SLEEP_PREPARE, on_legacy_prepare, nullptr), ERROR_NONE);

    reset_order();
    CHECK(power_is_supported(POWER_ACTION_DEEP_SLEEP));
    CHECK_FALSE(power_is_supported_with_wake_time(POWER_ACTION_DEEP_SLEEP));
    CHECK_EQ(power_request(POWER_ACTION_DEEP_SLEEP, 0), ERROR_NONE);
    CHECK_EQ(deep_sleep_count, 1);
    CHECK_EQ(prepare_count, 1);
    CHECK_EQ(prepare_order, 1);
    CHECK_EQ(legacy_prepare_order, 2);
    CHECK_EQ(request_order, 3);
    CHECK_EQ(resumed_count, 0);

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_DEEP_SLEEP, 1000), ERROR_NOT_SUPPORTED);
    CHECK_EQ(deep_sleep_count, 1);
    CHECK_EQ(prepare_count, 0);

    CHECK_EQ(system_event_callback_remove(KERNEL_EVENT_DEEP_SLEEP_PREPARE, on_legacy_prepare), ERROR_NONE);
    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_sleep_controller_driver), ERROR_NONE);
}

namespace {

uint32_t fake_timer_wake_sources(Device*, PowerAction) {
    return POWER_WAKE_SOURCE_TIMER;
}

uint32_t fake_other_wake_sources(Device*, PowerAction) {
    return POWER_WAKE_SOURCE_OTHER;
}

const PowerControllerApi fake_timer_api = {
    .supports = fake_supports,
    .request = fake_request,
    .get_wake_sources = fake_timer_wake_sources,
    .get_wake_cause = nullptr,
};

const PowerControllerApi fake_untimed_api = {
    .supports = fake_supports,
    .request = fake_request,
    .get_wake_sources = fake_other_wake_sources,
    .get_wake_cause = nullptr,
};

Driver fake_untimed_driver = {
    .name = "power_test_untimed_driver",
    .compatible = (const char*[]) { "power_test,fake-untimed", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fake_untimed_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

Driver fake_timer_driver = {
    .name = "power_test_timer_driver",
    .compatible = (const char*[]) { "power_test,fake-timer", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fake_timer_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

} // namespace

TEST_CASE("power_request uses a controller without a timer only without a wake time") {
    CHECK_EQ(driver_construct_add(&fake_untimed_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_SUSPEND, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "fake_untimed_controller", .config = &controller, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,fake-untimed"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);
    subscribe();

    CHECK(power_is_supported(POWER_ACTION_SUSPEND));
    CHECK_FALSE(power_is_supported_with_wake_time(POWER_ACTION_SUSPEND));

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_SUSPEND, 1000), ERROR_NOT_SUPPORTED);
    CHECK_EQ(controller.request_count, 0);
    CHECK_EQ(prepare_count, 0);

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_SUSPEND, 0), ERROR_NONE);
    CHECK_EQ(controller.request_count, 1);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_untimed_driver), ERROR_NONE);
}

TEST_CASE("power_request uses a controller that requires a wake time only with a wake time") {
    CHECK_EQ(driver_construct_add(&fake_timer_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_DEEP_SLEEP, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0 };
    Device device { .name = "fake_timer_controller", .config = &controller, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "power_test,fake-timer"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);
    subscribe();

    CHECK_FALSE(power_is_supported(POWER_ACTION_DEEP_SLEEP));
    CHECK(power_is_supported_with_wake_time(POWER_ACTION_DEEP_SLEEP));
    CHECK_FALSE(power_is_supported_with_wake_time(POWER_ACTION_LIGHT_SLEEP));

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_DEEP_SLEEP, 0), ERROR_NOT_SUPPORTED);
    CHECK_EQ(controller.request_count, 0);
    CHECK_EQ(prepare_count, 0);

    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_DEEP_SLEEP, 1000), ERROR_NONE);
    CHECK_EQ(controller.request_count, 1);
    CHECK_EQ(controller.wake_after_ms, 1000);
    CHECK_EQ(prepare_count, 1);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_timer_driver), ERROR_NONE);
}

TEST_CASE("power_request reports the wake cause in the resumed event") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    FakeController controller { .supported = POWER_ACTION_LIGHT_SLEEP, .result = ERROR_NONE, .request_count = 0, .wake_after_ms = 0, .wake_cause = POWER_WAKE_CAUSE_NONE };
    Device device { .name = "fake_power_controller", .config = &controller, .parent = nullptr };
    add(device);
    subscribe();

    CHECK_EQ(power_get_wake_cause(), POWER_WAKE_CAUSE_NONE);

    controller.wake_cause = POWER_WAKE_CAUSE_TIMER;
    prepare_wake_cause = POWER_WAKE_CAUSE_OTHER;
    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_LIGHT_SLEEP, 1000), ERROR_NONE);
    CHECK_EQ(prepare_wake_cause, POWER_WAKE_CAUSE_NONE);
    CHECK_EQ(resumed_count, 1);
    CHECK_EQ(resumed_wake_cause, POWER_WAKE_CAUSE_TIMER);
    CHECK_EQ(power_get_wake_cause(), POWER_WAKE_CAUSE_TIMER);

    controller.result = ERROR_TIMEOUT;
    reset_order();
    CHECK_EQ(power_request(POWER_ACTION_LIGHT_SLEEP, 1000), ERROR_TIMEOUT);
    CHECK_EQ(resumed_count, 1);
    CHECK_EQ(resumed_wake_cause, POWER_WAKE_CAUSE_NONE);

    unsubscribe();
    remove(device);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}
