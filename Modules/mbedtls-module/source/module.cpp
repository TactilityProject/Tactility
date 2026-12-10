// SPDX-License-Identifier: Apache-2.0
#include <mbedtls/module.h>

// mbedTLS 4.x removed or privatized most legacy primitives with no public replacement (ctr_drbg,
// entropy, cipher, bignum, rsa, most of pk, ecp, ecdsa, ecdh - PSA Crypto is the sanctioned
// replacement now). True on both ESP-IDF's bundled mbedTLS and the simulator's vendored
// Libraries/mbedtls, now the same major version. Nothing in this repo consumes any of these
// symbols directly. This table is ABI surface for side-loaded ELF apps, limited to what's still
// public: message-digest hashing, error strings and TLS clients.
// See ESP_IDF_6.1_BREAKING_CHANGES.md §6.1.
#include <mbedtls/base64.h>
#include <mbedtls/error.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

extern "C" {

static const ModuleSymbol SYMBOLS[] = {
    // Message digest
    DEFINE_MODULE_SYMBOL(mbedtls_md),
    DEFINE_MODULE_SYMBOL(mbedtls_md_init),
    DEFINE_MODULE_SYMBOL(mbedtls_md_free),
    DEFINE_MODULE_SYMBOL(mbedtls_md_setup),
    DEFINE_MODULE_SYMBOL(mbedtls_md_starts),
    DEFINE_MODULE_SYMBOL(mbedtls_md_update),
    DEFINE_MODULE_SYMBOL(mbedtls_md_finish),
    DEFINE_MODULE_SYMBOL(mbedtls_md_info_from_type),
    // Error strings
    DEFINE_MODULE_SYMBOL(mbedtls_strerror),
    // SSL/TLS
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_init),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_free),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_setup),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_set_bio),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_set_hostname),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_handshake),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_read),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_write),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_close_notify),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_get_bytes_avail),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_get_verify_result),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_config_init),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_config_free),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_config_defaults),
    DEFINE_MODULE_SYMBOL(mbedtls_ssl_conf_authmode),
    // X.509
    DEFINE_MODULE_SYMBOL(mbedtls_x509_crt_verify_info),
    // Base64
    DEFINE_MODULE_SYMBOL(mbedtls_base64_encode),
    // Platform utilities
    DEFINE_MODULE_SYMBOL(mbedtls_platform_zeroize),
    MODULE_SYMBOL_TERMINATOR,
};

Module mbedtls_module = {
    .name = "mbedtls",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
