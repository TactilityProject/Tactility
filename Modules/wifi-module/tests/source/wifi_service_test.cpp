#include "doctest.h"

#include <wifi/private/wifi_service.h>
#include <wifi/wifi_autoconnect.h>
#include <wifi/wifi_settings.h>

#include <service/manager.h>

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/wifi.h>
#include <tactility/paths.h>

#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

const char* TEST_ROOT = "/tmp/tactility_wifi_service_test";

/** A radio that finds the given networks, of which only one accepts connections */
struct FakeWifi {
    std::mutex mutex;
    WifiRadioState radio = WIFI_RADIO_STATE_OFF;
    WifiStationState station = WIFI_STATION_STATE_DISCONNECTED;
    std::vector<std::string> networks;
    std::string workingNetwork;
    WifiStationConnectionError error = WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS;
    std::string target;
    std::vector<std::string> attempts;
    /** Attempts don't end until finishAttempt() */
    bool isSlow = false;
};

FakeWifi wifi;

void emitStation(Device* device, WifiStationState state) {
    WifiEvent event {};
    event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
    event.station_state = state;
    wifi_event_emit(device, &event);
}

error_t setRadio(Device* device, WifiRadioState state) {
    {
        std::lock_guard lock(wifi.mutex);
        wifi.radio = state;
    }
    WifiEvent event {};
    event.type = WIFI_EVENT_TYPE_RADIO_STATE_CHANGED;
    event.radio_state = state;
    return wifi_event_emit(device, &event);
}

error_t scan(Device* device) {
    WifiEvent event {};
    event.type = WIFI_EVENT_TYPE_SCAN_FINISHED;
    return wifi_event_emit(device, &event);
}

error_t getScanResults(Device*, WifiApRecord* results, size_t* count) {
    std::lock_guard lock(wifi.mutex);
    *count = std::min(*count, wifi.networks.size());
    for (size_t i = 0; i < *count; i++) {
        results[i] = {};
        strcpy(results[i].ssid, wifi.networks[i].c_str());
    }
    return ERROR_NONE;
}

error_t finishAttempt(Device* device) {
    WifiEvent event {};
    event.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
    {
        std::lock_guard lock(wifi.mutex);
        const bool works = wifi.workingNetwork == wifi.target;
        wifi.station = works ? WIFI_STATION_STATE_CONNECTED : WIFI_STATION_STATE_DISCONNECTED;
        event.connection_error = works ? WIFI_STATION_CONNECTION_ERROR_NONE : wifi.error;
    }
    emitStation(device, wifi.station);
    return wifi_event_emit(device, &event);
}

error_t connect(Device* device, const char* ssid, const char*, int32_t) {
    {
        std::lock_guard lock(wifi.mutex);
        wifi.target = ssid;
        wifi.attempts.emplace_back(ssid);
        if (wifi.isSlow) {
            wifi.station = WIFI_STATION_STATE_CONNECTION_PENDING;
        }
    }
    emitStation(device, WIFI_STATION_STATE_CONNECTION_PENDING);
    return wifi.isSlow ? ERROR_NONE : finishAttempt(device);
}

const WifiApi fakeApi = {
    .set_radio_on = [](Device* device) { return setRadio(device, WIFI_RADIO_STATE_ON); },
    .set_radio_off = [](Device* device) { return setRadio(device, WIFI_RADIO_STATE_OFF); },
    .get_radio_state = [](Device*, WifiRadioState* state) { *state = wifi.radio; return ERROR_NONE; },
    .get_station_state = [](Device*, WifiStationState* state) { *state = wifi.station; return ERROR_NONE; },
    .get_access_point_state = nullptr,
    .is_scanning = [](Device*) { return false; },
    .scan = scan,
    .get_scan_results = getScanResults,
    .station_get_ipv4_address = nullptr,
    .station_get_target_ssid = [](Device*, char* ssid) {
        std::lock_guard lock(wifi.mutex);
        strcpy(ssid, wifi.target.c_str());
        return ERROR_NONE;
    },
    .station_connect = connect,
    .station_disconnect = nullptr,
    .station_get_rssi = nullptr,
    .get_firmware_ops = nullptr,
    .access_point_start = nullptr,
    .access_point_stop = nullptr,
    .access_point_get_ipv4_address = nullptr,
};

const char* fakeCompatible[] = { "test,wifi", nullptr };

Driver fakeDriver = {
    .name = "fake_wifi",
    .compatible = fakeCompatible,
    .start_device = [](Device*) { return ERROR_NONE; },
    .stop_device = [](Device*) { return ERROR_NONE; },
    .probe = nullptr,
    .api = &fakeApi,
    .device_type = &WIFI_TYPE,
    .internal = nullptr,
};

/** Long enough for the service to handle the events that were emitted */
void settle() {
    delay_millis(300);
}

std::vector<std::string> getAttempts() {
    std::lock_guard lock(wifi.mutex);
    return wifi.attempts;
}

void saveNetwork(const char* ssid, bool autoConnect = true) {
    WifiApSettings settings {};
    strcpy(settings.ssid, ssid);
    strcpy(settings.password, "password");
    settings.auto_connect = autoConnect;
    REQUIRE_EQ(wifi_settings_save(&settings), ERROR_NONE);
}

struct Fixture {
    Device device {};

    Fixture() {
        wifi.radio = WIFI_RADIO_STATE_OFF;
        wifi.station = WIFI_STATION_STATE_DISCONNECTED;
        wifi.networks.clear();
        wifi.workingNetwork.clear();
        wifi.error = WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS;
        wifi.attempts.clear();
        wifi.isSlow = false;
        std::filesystem::remove_all(TEST_ROOT);
        paths_set_root_path_override(TEST_ROOT);

        REQUIRE_EQ(driver_construct_add(&fakeDriver), ERROR_NONE);
        device.name = "fake_wifi";
        REQUIRE_EQ(device_construct(&device), ERROR_NONE);
        device_set_driver(&device, &fakeDriver);
        REQUIRE_EQ(device_add(&device), ERROR_NONE);
        REQUIRE_EQ(service_manager_add(&wifi_service_manifest, true), ERROR_NONE);
    }

    ~Fixture() {
        service_manager_stop(wifi_service_manifest.id);
        service_manager_remove(wifi_service_manifest.id);
        device_stop(&device);
        device_remove(&device);
        device_destruct(&device);
        driver_remove_destruct(&fakeDriver);
        std::filesystem::remove_all(TEST_ROOT);
    }
};

using Names = std::vector<std::string>;

} // namespace

TEST_CASE("auto-connect tries a weaker network after the strongest one failed") {
    auto fixture = std::make_unique<Fixture>();
    saveNetwork("strong");
    saveNetwork("manual", false);
    saveNetwork("weak");
    wifi.networks = { "unknown", "strong", "manual", "weak" };
    wifi.workingNetwork = "weak";

    SUBCASE("because of wrong credentials") {}
    SUBCASE("because of a timeout") { wifi.error = WIFI_STATION_CONNECTION_ERROR_TIMEOUT; }

    wifi_set_radio_on(&fixture->device);
    settle();
    CHECK_EQ(getAttempts(), Names { "strong" });
    scan(&fixture->device);
    settle();
    CHECK_EQ(getAttempts(), Names { "strong", "weak" });
}

TEST_CASE("auto-connect waits after wrong credentials, until they change or the radio restarts") {
    auto fixture = std::make_unique<Fixture>();
    saveNetwork("home");
    wifi.networks = { "home" };
    wifi_set_radio_on(&fixture->device);
    settle();
    REQUIRE_EQ(getAttempts().size(), 1);
    scan(&fixture->device);
    settle();
    CHECK_EQ(getAttempts().size(), 1);

    SUBCASE("changed settings") {
        saveNetwork("home");
        scan(&fixture->device);
    }
    SUBCASE("radio") {
        wifi_set_radio_off(&fixture->device);
        wifi_set_radio_on(&fixture->device);
    }
    settle();
    CHECK_EQ(getAttempts().size(), 2);
}

TEST_CASE("auto-connect finds a network behind many others") {
    auto fixture = std::make_unique<Fixture>();
    saveNetwork("home");
    for (int i = 0; i < 31; i++) {
        wifi.networks.push_back("other" + std::to_string(i));
    }
    wifi.networks.emplace_back("home");
    wifi_set_radio_on(&fixture->device);
    settle();
    CHECK_EQ(getAttempts(), Names { "home" });
}

TEST_CASE("a failed manual attempt doesn't delay auto-connect") {
    auto fixture = std::make_unique<Fixture>();
    wifi.networks = { "home" };
    wifi_set_radio_on(&fixture->device);
    settle();
    saveNetwork("home");
    SUBCASE("while auto-connect isn't paused") {}
    SUBCASE("while auto-connect waits for the attempt") { wifi_autoconnect_pause_until_connected(); }
    REQUIRE_EQ(wifi_station_connect(&fixture->device, "home", "typo", 0), ERROR_NONE);
    settle();
    wifi.workingNetwork = "home";
    scan(&fixture->device);
    settle();
    CHECK_EQ(getAttempts(), Names { "home", "home" });
}

TEST_CASE("a manual attempt that replaces an automatic one doesn't delay auto-connect") {
    auto fixture = std::make_unique<Fixture>();
    saveNetwork("home");
    wifi.networks = { "home" };
    wifi.isSlow = true;
    wifi_set_radio_on(&fixture->device);
    settle();
    REQUIRE_EQ(getAttempts(), Names { "home" });
    REQUIRE_EQ(wifi_station_connect(&fixture->device, "home", "typo", 0), ERROR_NONE);
    finishAttempt(&fixture->device);
    settle();
    scan(&fixture->device);
    settle();
    CHECK_EQ(getAttempts(), Names { "home", "home", "home" });
}
