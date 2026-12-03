// SPDX-License-Identifier: Apache-2.0
#include <drivers/sht4x.h>
#include <tactility/module.h>

const struct ModuleSymbol sht4x_module_symbols[] = {
    DEFINE_MODULE_SYMBOL(sht4x_read),
    MODULE_SYMBOL_TERMINATOR
};
