// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"

#include <string.h>

static size_t memory_read(void* source, uint8_t* buffer, size_t length) {
    struct JpegMemorySource* memory = source;
    const size_t available = memory->size - memory->position;
    if (length > available) {
        length = available;
    }
    if (buffer != NULL) {
        memcpy(buffer, memory->data + memory->position, length);
    }
    memory->position += length;
    return length;
}

static size_t file_read(void* source, uint8_t* buffer, size_t length) {
    FILE* file = source;
    if (buffer != NULL) {
        return fread(buffer, 1, length, file);
    }
    return fseek(file, (long)length, SEEK_CUR) == 0 ? length : 0;
}

void jpeg_reader_init_memory(struct JpegReader* reader, struct JpegMemorySource* source, const void* data, size_t size) {
    source->data = data;
    source->size = size;
    source->position = 0;
    reader->read = memory_read;
    reader->source = source;
}

void jpeg_reader_init_file(struct JpegReader* reader, FILE* file) {
    reader->read = file_read;
    reader->source = file;
}

static bool read_bytes(const struct JpegReader* reader, uint8_t* buffer, size_t length) {
    return reader->read(reader->source, buffer, length) == length;
}

static bool is_sof_marker(uint8_t marker) {
    // C4 (DHT), C8 (JPG extension) and CC (DAC) share the range but aren't frame headers
    return marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
}

static bool is_progressive_sof(uint8_t marker) {
    return marker == 0xC2 || marker == 0xC6 || marker == 0xCA || marker == 0xCE;
}

error_t jpeg_read_header(const struct JpegReader* reader, struct JpegHeader* out_header) {
    uint8_t buffer[16];
    if (!read_bytes(reader, buffer, 2) || buffer[0] != 0xFF || buffer[1] != 0xD8) {
        return ERROR_INVALID_ARGUMENT;
    }

    for (;;) {
        // A marker is one or more 0xFF bytes followed by the marker code
        if (!read_bytes(reader, buffer, 1) || buffer[0] != 0xFF) {
            return ERROR_INVALID_ARGUMENT;
        }
        uint8_t marker;
        do {
            if (!read_bytes(reader, &marker, 1)) {
                return ERROR_INVALID_ARGUMENT;
            }
        } while (marker == 0xFF);

        // Markers without a length field
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            // EOI or SOS before the frame header
            return ERROR_INVALID_ARGUMENT;
        }

        if (!read_bytes(reader, buffer, 2)) {
            return ERROR_INVALID_ARGUMENT;
        }
        const size_t length = ((size_t)buffer[0] << 8) | buffer[1];
        if (length < 2) {
            return ERROR_INVALID_ARGUMENT;
        }

        if (!is_sof_marker(marker)) {
            if (reader->read(reader->source, NULL, length - 2) != length - 2) {
                return ERROR_INVALID_ARGUMENT;
            }
            continue;
        }

        // Precision (1), height (2), width (2), component count (1), then per component: id (1), sampling (1), table (1)
        if (length < 2 + 6 + 3 || !read_bytes(reader, buffer, 6 + 3)) {
            return ERROR_INVALID_ARGUMENT;
        }
        const int height = (buffer[1] << 8) | buffer[2];
        const int width = (buffer[3] << 8) | buffer[4];
        if (width == 0 || height == 0 || buffer[5] == 0) {
            return ERROR_INVALID_ARGUMENT;
        }
        const uint8_t sampling = buffer[7];
        if ((sampling >> 4) == 0 || (sampling & 0x0F) == 0) {
            return ERROR_INVALID_ARGUMENT;
        }
        // The descriptors of the other components must be complete
        const size_t component_count = buffer[5];
        if (length != 2 + 6 + 3 * component_count) {
            return ERROR_INVALID_ARGUMENT;
        }
        for (size_t remaining = 3 * (component_count - 1); remaining > 0;) {
            const size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
            if (!read_bytes(reader, buffer, chunk)) {
                return ERROR_INVALID_ARGUMENT;
            }
            remaining -= chunk;
        }
        out_header->info.width = width;
        out_header->info.height = height;
        out_header->info.progressive = is_progressive_sof(marker);
        out_header->baseline = marker == 0xC0;
        out_header->mcu_width = (sampling >> 4) * 8;
        out_header->mcu_height = (sampling & 0x0F) * 8;
        return ERROR_NONE;
    }
}
