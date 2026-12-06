// SPDX-License-Identifier: Apache-2.0
#include <json_stream_module/module.h>

#include <json/error.h>
#include <json/reader.h>
#include <json/writer.h>

extern "C" {

static const ModuleSymbol SYMBOLS[] = {
    // json/error.h
    DEFINE_MODULE_SYMBOL(json_error_message),
    // json/reader.h
    DEFINE_MODULE_SYMBOL(json_source_file),
    DEFINE_MODULE_SYMBOL(json_reader_init),
    DEFINE_MODULE_SYMBOL(json_reader_init_memory),
    DEFINE_MODULE_SYMBOL(json_reader_enter_object),
    DEFINE_MODULE_SYMBOL(json_reader_next_key),
    DEFINE_MODULE_SYMBOL(json_reader_enter_array),
    DEFINE_MODULE_SYMBOL(json_reader_next_item),
    DEFINE_MODULE_SYMBOL(json_reader_peek),
    DEFINE_MODULE_SYMBOL(json_reader_read_bool),
    DEFINE_MODULE_SYMBOL(json_reader_read_int32),
    DEFINE_MODULE_SYMBOL(json_reader_read_int64),
    DEFINE_MODULE_SYMBOL(json_reader_read_uint32),
    DEFINE_MODULE_SYMBOL(json_reader_read_uint64),
    DEFINE_MODULE_SYMBOL(json_reader_read_double),
    DEFINE_MODULE_SYMBOL(json_reader_read_string),
    DEFINE_MODULE_SYMBOL(json_reader_read_string_truncated),
    DEFINE_MODULE_SYMBOL(json_reader_read_string_chunks),
    DEFINE_MODULE_SYMBOL(json_reader_read_null),
    DEFINE_MODULE_SYMBOL(json_reader_skip),
    DEFINE_MODULE_SYMBOL(json_reader_leave),
    DEFINE_MODULE_SYMBOL(json_reader_finish),
    DEFINE_MODULE_SYMBOL(json_reader_get_error),
    DEFINE_MODULE_SYMBOL(json_reader_get_error_message),
    DEFINE_MODULE_SYMBOL(json_reader_get_offset),
    DEFINE_MODULE_SYMBOL(json_key_equals),
    // json/writer.h
    DEFINE_MODULE_SYMBOL(json_sink_file),
    DEFINE_MODULE_SYMBOL(json_writer_init),
    DEFINE_MODULE_SYMBOL(json_writer_init_memory),
    DEFINE_MODULE_SYMBOL(json_writer_begin_object),
    DEFINE_MODULE_SYMBOL(json_writer_end_object),
    DEFINE_MODULE_SYMBOL(json_writer_begin_array),
    DEFINE_MODULE_SYMBOL(json_writer_end_array),
    DEFINE_MODULE_SYMBOL(json_writer_key),
    DEFINE_MODULE_SYMBOL(json_writer_bool),
    DEFINE_MODULE_SYMBOL(json_writer_int64),
    DEFINE_MODULE_SYMBOL(json_writer_uint64),
    DEFINE_MODULE_SYMBOL(json_writer_double),
    DEFINE_MODULE_SYMBOL(json_writer_string),
    DEFINE_MODULE_SYMBOL(json_writer_string_n),
    DEFINE_MODULE_SYMBOL(json_writer_null),
    DEFINE_MODULE_SYMBOL(json_writer_finish),
    DEFINE_MODULE_SYMBOL(json_writer_get_error),
    DEFINE_MODULE_SYMBOL(json_writer_get_error_message),
    DEFINE_MODULE_SYMBOL(json_writer_get_size),
    MODULE_SYMBOL_TERMINATOR
};

Module json_stream_module = {
    .name = "json-stream",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
