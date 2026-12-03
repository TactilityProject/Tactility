// SPDX-License-Identifier: Apache-2.0
#include <development/protocol.h>

#include <json/Reader.hpp>
#include <json/Writer.hpp>

#include <cstring>

namespace {

constexpr uint16_t DEFAULT_COLUMNS = 80;
constexpr uint16_t DEFAULT_ROWS = 24;

uint16_t readDimension(json::Reader& reader, uint16_t fallback) {
    double value = 0;
    if (reader.peek() != json::Type::Number || !reader.read(value) || value < 1 || value > UINT16_MAX) {
        return fallback;
    }
    return static_cast<uint16_t>(value);
}

/** Ends the JSON of @a writer in @a out_line with a newline. @return the length of the line, or 0 when it didn't fit */
size_t finishLine(json::Writer& writer, char* out_line) {
    if (!writer.finish()) {
        return 0;
    }
    const size_t length = writer.size();
    out_line[length] = '\n';
    out_line[length + 1] = '\0';
    return length + 1;
}

} // namespace

DevelopmentHelloError development_protocol_parse_hello(const char* json, size_t length, DevelopmentHello* out_hello, const char** out_message) {
    DevelopmentHello hello {};
    hello.columns = DEFAULT_COLUMNS;
    hello.rows = DEFAULT_ROWS;
    bool hasProtocol = false;
    bool hasMode = false;
    bool hasClient = false;
    bool hasCommand = false;
    json::Reader reader(std::string_view(json, length));
    std::string_view key;
    reader.enterObject();
    while (reader.nextKey(key)) {
        if (key == "protocol") {
            hasProtocol = reader.read(hello.protocol);
        } else if (key == "mode") {
            hasMode = reader.read(hello.mode);
        } else if (key == "client") {
            hasClient = reader.read(hello.client);
        } else if (key == "command") {
            hasCommand = true;
            reader.read(hello.command);
        } else if (key == "columns") {
            hello.columns = readDimension(reader, DEFAULT_COLUMNS);
        } else if (key == "rows") {
            hello.rows = readDimension(reader, DEFAULT_ROWS);
        }
    }
    if (!reader.finish() || !hasProtocol || !hasMode || !hasClient) {
        *out_message = "malformed hello";
        return DevelopmentHelloError::Malformed;
    }

    if (hello.protocol != DEVELOPMENT_PROTOCOL_VERSION) {
        *out_message = "unsupported protocol version";
        return DevelopmentHelloError::UnsupportedProtocol;
    }
    if (strcmp(hello.mode, "shell") != 0 && strcmp(hello.mode, "sync") != 0 && strcmp(hello.mode, "app") != 0 && strcmp(hello.mode, "remote") != 0 && strcmp(hello.mode, "info") != 0) {
        *out_message = "unsupported mode";
        return DevelopmentHelloError::UnsupportedMode;
    }
    if (hasCommand && strcmp(hello.mode, "shell") != 0) {
        *out_message = "malformed hello";
        return DevelopmentHelloError::Malformed;
    }

    *out_hello = hello;
    *out_message = nullptr;
    return DevelopmentHelloError::None;
}

size_t development_protocol_format_status(const char* status, const char* message, char* out_line, size_t out_size) {
    if (out_size < 2) {
        return 0;
    }
    // One byte is held back for the newline
    json::Writer writer(out_line, out_size - 1);
    writer.beginObject();
    writer.member("status", status);
    if (message != nullptr) {
        writer.member("message", message);
    }
    writer.endObject();
    return finishLine(writer, out_line);
}

size_t development_protocol_format_info(const char* vendor, const char* name, const char* id, const char* version, char* out_line, size_t out_size) {
    if (out_size < 2) {
        return 0;
    }
    // One byte is held back for the newline
    json::Writer writer(out_line, out_size - 1);
    writer.beginObject();
    writer.member("status", "accepted");
    writer.key("info");
    writer.beginObject();
    writer.member("vendor", vendor);
    writer.member("name", name);
    writer.member("id", id);
    writer.member("version", version);
    writer.endObject();
    writer.endObject();
    return finishLine(writer, out_line);
}

DevelopmentFrameParseResult development_frame_parse(const uint8_t* data, size_t size, DevelopmentFrame* out_frame, size_t* out_consumed) {
    if (size < DEVELOPMENT_FRAME_HEADER_SIZE) {
        return DevelopmentFrameParseResult::Incomplete;
    }
    const uint16_t length = static_cast<uint16_t>((data[1] << 8) | data[2]);
    if (length > DEVELOPMENT_FRAME_PAYLOAD_MAX) {
        return DevelopmentFrameParseResult::Invalid;
    }
    if (size < DEVELOPMENT_FRAME_HEADER_SIZE + length) {
        return DevelopmentFrameParseResult::Incomplete;
    }
    out_frame->type = static_cast<DevelopmentFrameType>(data[0]);
    out_frame->payload = data + DEVELOPMENT_FRAME_HEADER_SIZE;
    out_frame->length = length;
    *out_consumed = DEVELOPMENT_FRAME_HEADER_SIZE + length;
    return DevelopmentFrameParseResult::Ok;
}

void development_frame_write_header(DevelopmentFrameType type, uint16_t length, uint8_t out_header[DEVELOPMENT_FRAME_HEADER_SIZE]) {
    out_header[0] = type;
    out_header[1] = static_cast<uint8_t>(length >> 8);
    out_header[2] = static_cast<uint8_t>(length & 0xFF);
}
