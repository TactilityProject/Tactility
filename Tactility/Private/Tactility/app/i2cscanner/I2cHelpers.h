#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace tt::app::i2cscanner {

std::string getAddressText(uint8_t address);

/** The names of the ready I2C controllers */
std::vector<std::string> getPortNames();

}
