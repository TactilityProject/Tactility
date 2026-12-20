// SPDX-License-Identifier: Apache-2.0
#include <crypt/crypt.h>
#include <crypt/curve25519.h>
#include <crypt/hash.h>
#include <crypt/module.h>
#include <crypt/primitives.h>

extern "C" {

static const ModuleSymbol SYMBOLS[] = {
    DEFINE_MODULE_SYMBOL(crypt_get_iv),
    DEFINE_MODULE_SYMBOL(crypt_generate_iv),
    DEFINE_MODULE_SYMBOL(crypt_encrypt),
    DEFINE_MODULE_SYMBOL(crypt_decrypt),
    DEFINE_MODULE_SYMBOL(djb2_str),
    DEFINE_MODULE_SYMBOL(djb2_data),
    DEFINE_MODULE_SYMBOL(crypt_random),
    DEFINE_MODULE_SYMBOL(crypt_equal),
    DEFINE_MODULE_SYMBOL(crypt_sha256),
    DEFINE_MODULE_SYMBOL(crypt_hmac_sha256),
    DEFINE_MODULE_SYMBOL(crypt_hkdf_sha256),
    DEFINE_MODULE_SYMBOL(crypt_aes256_cbc_encrypt),
    DEFINE_MODULE_SYMBOL(crypt_aes256_cbc_decrypt),
    DEFINE_MODULE_SYMBOL(crypt_ed25519_get_public_key),
    DEFINE_MODULE_SYMBOL(crypt_ed25519_sign),
    DEFINE_MODULE_SYMBOL(crypt_ed25519_verify),
    DEFINE_MODULE_SYMBOL(crypt_x25519_get_public_key),
    DEFINE_MODULE_SYMBOL(crypt_x25519_exchange),
    MODULE_SYMBOL_TERMINATOR
};

Module crypt_module = {
    .name = "crypt",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
