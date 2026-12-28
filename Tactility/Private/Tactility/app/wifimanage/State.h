#pragma once

#include <Tactility/RecursiveMutex.h>

#include <tactility/drivers/wifi.h>

#include <set>
#include <string>
#include <vector>

namespace tt::app::wifimanage {

/**
 * View's state
 */
class State final {

    RecursiveMutex mutex;
    bool scanning = false;
    bool scannedAfterRadioOn = false;
    bool scanStartFailed = false;
    bool listRefreshRequested = true;
    WifiRadioState radioState = WIFI_RADIO_STATE_OFF;
    WifiStationState stationState = WIFI_STATION_STATE_DISCONNECTED;
    std::string connectionTarget;
    std::vector<WifiApRecord> apRecords;
    std::set<std::string> savedSsids;
    std::string connectSsid;

public:
    State() = default;

    void setScanning(bool isScanning);
    bool isScanning() const;

    bool hasScannedAfterRadioOn() const;

    /** Cleared when a scan starts or the radio turns off */
    void setScanStartFailed();
    bool hasScanStartFailed() const;

    /** The next finished scan updates the AP records and rebuilds the network list */
    void requestListRefresh();
    /** @return true if a list refresh was requested, clearing the request */
    bool takeListRefreshRequest();
    bool isListRefreshRequested() const;

    void setRadioState(WifiRadioState state);
    WifiRadioState getRadioState() const;

    void setStationState(WifiStationState state);
    WifiStationState getStationState() const;

    /** @param[in] ssid the SSID the station is connected or connecting to, or an empty string */
    void setConnectionTarget(const std::string& ssid);
    std::string getConnectionTarget() const;

    /** @param[in] keepIfEmpty keeps the current records when the scan found nothing, e.g. because it was aborted by a connection */
    void updateApRecords(Device* device, bool keepIfEmpty = false);

    /** Finds out which of the AP records have saved settings. This reads files, so don't call it with the LVGL lock. */
    void updateSavedSsids();
    bool isSaved(const std::string& ssid) const;

    template <std::invocable<const std::vector<WifiApRecord>&> Func>
    void withApRecords(Func&& onApRecords) const {
        mutex.withLock([&] {
            std::invoke(std::forward<Func>(onApRecords), apRecords);
        });
    }

    std::vector<WifiApRecord> getApRecords() const {
        auto lock = mutex.asScopedLock();
        lock.lock();
        return apRecords;
    }

    void setConnectSsid(const std::string& ssid);
    std::string getConnectSsid() const;
};

} // namespace
