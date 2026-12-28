// SPDX-License-Identifier: Apache-2.0
#include <nanopb_module/module.h>

#include <pb_common.h>
#include <pb_decode.h>
#include <pb_encode.h>

extern "C" {

static const ModuleSymbol SYMBOLS[] = {
    // pb.h, used by the generated code of messages with callback fields
    DEFINE_MODULE_SYMBOL(pb_default_field_callback),
    // pb_common.h
    DEFINE_MODULE_SYMBOL(pb_field_iter_begin),
    DEFINE_MODULE_SYMBOL(pb_field_iter_begin_extension),
    DEFINE_MODULE_SYMBOL(pb_field_iter_begin_const),
    DEFINE_MODULE_SYMBOL(pb_field_iter_begin_extension_const),
    DEFINE_MODULE_SYMBOL(pb_field_iter_next),
    DEFINE_MODULE_SYMBOL(pb_field_iter_find),
    DEFINE_MODULE_SYMBOL(pb_field_iter_find_extension),
    // pb_decode.h
    DEFINE_MODULE_SYMBOL(pb_decode),
    DEFINE_MODULE_SYMBOL(pb_decode_ex),
    DEFINE_MODULE_SYMBOL(pb_release),
    DEFINE_MODULE_SYMBOL(pb_istream_from_buffer),
    DEFINE_MODULE_SYMBOL(pb_read),
    DEFINE_MODULE_SYMBOL(pb_decode_tag),
    DEFINE_MODULE_SYMBOL(pb_skip_field),
    DEFINE_MODULE_SYMBOL(pb_decode_varint),
    DEFINE_MODULE_SYMBOL(pb_decode_varint32),
    DEFINE_MODULE_SYMBOL(pb_decode_bool),
    DEFINE_MODULE_SYMBOL(pb_decode_svarint),
    DEFINE_MODULE_SYMBOL(pb_decode_fixed32),
    DEFINE_MODULE_SYMBOL(pb_decode_fixed64),
    DEFINE_MODULE_SYMBOL(pb_make_string_substream),
    DEFINE_MODULE_SYMBOL(pb_close_string_substream),
    // pb_encode.h
    DEFINE_MODULE_SYMBOL(pb_encode),
    DEFINE_MODULE_SYMBOL(pb_encode_ex),
    DEFINE_MODULE_SYMBOL(pb_get_encoded_size),
    DEFINE_MODULE_SYMBOL(pb_ostream_from_buffer),
    DEFINE_MODULE_SYMBOL(pb_write),
    DEFINE_MODULE_SYMBOL(pb_encode_tag_for_field),
    DEFINE_MODULE_SYMBOL(pb_encode_tag),
    DEFINE_MODULE_SYMBOL(pb_encode_varint),
    DEFINE_MODULE_SYMBOL(pb_encode_svarint),
    DEFINE_MODULE_SYMBOL(pb_encode_string),
    DEFINE_MODULE_SYMBOL(pb_encode_fixed32),
    DEFINE_MODULE_SYMBOL(pb_encode_fixed64),
    DEFINE_MODULE_SYMBOL(pb_encode_submessage),
    MODULE_SYMBOL_TERMINATOR
};

Module nanopb_module = {
    .name = "nanopb",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
