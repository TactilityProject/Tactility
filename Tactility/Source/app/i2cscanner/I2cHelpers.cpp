#include "Tactility/app/i2cscanner/I2cHelpers.h"

#include <tactility/drivers/i2c_controller.h>

#include <cstdio>
#include <vector>

namespace tt::app::i2cscanner {

std::string getAddressText(uint8_t address) {
    char text[8];
    snprintf(text, sizeof(text), "0x%02X", static_cast<unsigned>(address));
    return text;
}

std::vector<std::string> getPortNames() {
    std::vector<std::string> config_names;
    device_for_each_of_type(&I2C_CONTROLLER_TYPE, &config_names, [](auto* device, auto* context) {
        auto* names = static_cast<std::vector<std::string>*>(context);
        if (device_is_ready(device)) {
            names->push_back(device->name);
        }
        return true;
    });
    return config_names;
}

}
