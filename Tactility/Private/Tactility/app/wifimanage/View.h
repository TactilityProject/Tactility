#pragma once

#include "./Bindings.h"
#include "./State.h"

#include <cstdint>
#include <lvgl.h>
#include <string>
#include <vector>

namespace tt::app::wifimanage {

class View final {

    Bindings* bindings;
    State* state;
    uint32_t appInstanceId = 0;
    lv_obj_t* enable_switch = nullptr;
    lv_obj_t* scanning_spinner = nullptr;
    lv_obj_t* loading_label = nullptr;
    lv_obj_t* refresh_button = nullptr;
    lv_obj_t* networks_list = nullptr;
    lv_obj_t* connect_to_hidden = nullptr;
    /** The SSID of each network in the list. The user data of its button is the index. */
    std::vector<std::string> listedSsids;

    bool isWaitingForFirstRecords() const;
    void updateWifiToggle();
    void updateScanning();
    void updateRefreshButton();
    void updateNetworkList();
    void updateConnectToHidden();
    void createSsidListItem(lv_obj_t* list, const WifiApRecord& record, bool isConnecting);
    /** @return the network that was clicked */
    const std::string& getClickedSsid(lv_event_t* event) const;

    static void showDetails(lv_event_t* event);
    static void connect(lv_event_t* event);
    static void onRefreshPressed(lv_event_t* event);

public:

    View(Bindings* bindings, State* state) : bindings(bindings), state(state) {}

    void init(uint32_t appInstanceId, lv_obj_t* parent);
    /** @param[in] rebuildList recreates the network list, which resets the focused item */
    void update(bool rebuildList);
};


} // namespace
