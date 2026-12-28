// SPDX-License-Identifier: Apache-2.0
#include <nfc/mifare.h>
#include <nfc/module.h>
#include <nfc/ndef.h>
#include <nfc/tag.h>

#include <tactility/module.h>

extern "C" {

static const ModuleSymbol nfc_module_symbols[] = {
    DEFINE_MODULE_SYMBOL(ndef_read_record),
    DEFINE_MODULE_SYMBOL(ndef_get_text),
    DEFINE_MODULE_SYMBOL(ndef_get_uri),
    DEFINE_MODULE_SYMBOL(ndef_get_wifi),
    DEFINE_MODULE_SYMBOL(ndef_create_text),
    DEFINE_MODULE_SYMBOL(ndef_create_uri),
    DEFINE_MODULE_SYMBOL(ndef_create_wifi),
    DEFINE_MODULE_SYMBOL(ndef_create_empty),
    DEFINE_MODULE_SYMBOL(nfc_mifare_get_sector_count),
    DEFINE_MODULE_SYMBOL(nfc_mifare_read_sector),
    DEFINE_MODULE_SYMBOL(nfc_tag_get_info),
    DEFINE_MODULE_SYMBOL(nfc_tag_read_ndef),
    DEFINE_MODULE_SYMBOL(nfc_tag_write_ndef),
    MODULE_SYMBOL_TERMINATOR
};

Module nfc_module = {
    .name = "nfc",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = nfc_module_symbols,
    .internal = nullptr,
};
}
