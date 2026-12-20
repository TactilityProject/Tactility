// SPDX-License-Identifier: Apache-2.0
#include <drivers/ov02c10.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/camera.h>
#include <tactility/drivers/esp32_i2c_master.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#include <driver/jpeg_encode.h>
#include <driver/ppa.h>
#include <esp_heap_caps.h>
#include <esp_video_device.h>
#include <esp_video_init.h>
#include <esp_video_ioctl.h>
#include <freertos/FreeRTOS.h>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <new>

#define TAG "OV02C10"

#define GET_CONFIG(device) (static_cast<const Ov02c10Config*>((device)->config))

static constexpr uint8_t REG_CHIP_ID[2] = { 0x30, 0x0A };
static constexpr uint8_t CHIP_ID[2] = { 0x56, 0x02 };
static constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(20);

static constexpr int VIDEO_BUFFER_COUNT = 2;
static constexpr uint32_t JPEG_FRAME_TIMEOUT_MS = 500;

// The sensor output has a border of a few pixels around this size
static constexpr uint32_t FRAME_WIDTH = 1280;
static constexpr uint32_t FRAME_HEIGHT = 720;
static constexpr size_t FRAME_SIZE = FRAME_WIDTH * FRAME_HEIGHT * 2;

struct Ov02c10Stream : CameraHandleData {
    int fd = -1;
    bool is_streaming = false;
    uint32_t sensor_width = 0;
    uint32_t sensor_height = 0;
    uint8_t* buffers[VIDEO_BUFFER_COUNT] = {};
    size_t buffer_lengths[VIDEO_BUFFER_COUNT] = {};
    int dequeued_buffer = -1;
    ppa_client_handle_t ppa = nullptr;
    jpeg_encoder_handle_t jpeg_encoder = nullptr;
    uint8_t* frame = nullptr;
    std::atomic<CameraRotation> rotation = CAMERA_ROTATION_0;
};

static bool is_sideways(CameraRotation rotation) {
    return rotation == CAMERA_ROTATION_90 || rotation == CAMERA_ROTATION_270;
}

static ppa_srm_rotation_angle_t to_ppa_rotation(CameraRotation rotation) {
    switch (rotation) {
        case CAMERA_ROTATION_90: return PPA_SRM_ROTATION_ANGLE_90;
        case CAMERA_ROTATION_180: return PPA_SRM_ROTATION_ANGLE_180;
        case CAMERA_ROTATION_270: return PPA_SRM_ROTATION_ANGLE_270;
        default: return PPA_SRM_ROTATION_ANGLE_0;
    }
}

// region CameraApi

static error_t close_stream(CameraHandle handle) {
    auto* stream = static_cast<Ov02c10Stream*>(handle);
    if (stream->jpeg_encoder != nullptr) {
        jpeg_del_encoder_engine(stream->jpeg_encoder);
    }
    if (stream->ppa != nullptr) {
        ppa_unregister_client(stream->ppa);
    }
    if (stream->fd >= 0) {
        // Other handles share the device, so a failed open must not stop their stream
        if (stream->is_streaming) {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            ioctl(stream->fd, VIDIOC_STREAMOFF, &type);
        }
        for (int i = 0; i < VIDEO_BUFFER_COUNT; i++) {
            if (stream->buffers[i] != nullptr) {
                munmap(stream->buffers[i], stream->buffer_lengths[i]);
            }
        }
        close(stream->fd);
    }
    heap_caps_free(stream->frame);
    delete stream;
    return ERROR_NONE;
}

// esp_video_init() can only run once. Callers must not open the camera from multiple tasks at the same time.
static error_t init_video(Device* device) {
    static bool initialized = false;
    if (initialized) {
        return ERROR_NONE;
    }

    esp_video_init_csi_config_t csi_config = {};
    csi_config.sccb_config.init_sccb = false;
    csi_config.sccb_config.i2c_handle = esp32_i2c_master_get_bus_handle(device_get_parent(device));
    csi_config.sccb_config.freq = 400000;
    csi_config.reset_pin = GPIO_NUM_NC;
    csi_config.pwdn_pin = GPIO_NUM_NC;
    if (csi_config.sccb_config.i2c_handle == nullptr) {
        LOG_E(TAG, "Failed to get the I2C bus");
        return ERROR_RESOURCE;
    }

    esp_video_init_config_t video_config = {};
    video_config.csi = &csi_config;
    esp_err_t error = esp_video_init(&video_config);
    if (error != ESP_OK) {
        LOG_E(TAG, "esp_video_init failed: %s", esp_err_to_name(error));
        return ERROR_RESOURCE;
    }
    initialized = true;
    return ERROR_NONE;
}

static bool start_video(Ov02c10Stream* stream) {
    stream->fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (stream->fd < 0) {
        LOG_E(TAG, "Failed to open %s", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
        return false;
    }

    v4l2_format format = {};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(stream->fd, VIDIOC_G_FMT, &format) != 0) {
        LOG_E(TAG, "Failed to get the format");
        return false;
    }
    format.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(stream->fd, VIDIOC_S_FMT, &format) != 0) {
        LOG_E(TAG, "Failed to set the format");
        return false;
    }
    stream->sensor_width = format.fmt.pix.width;
    stream->sensor_height = format.fmt.pix.height;
    if (stream->sensor_width < FRAME_WIDTH || stream->sensor_height < FRAME_HEIGHT) {
        LOG_E(TAG, "Unexpected size: %ux%u", static_cast<unsigned>(stream->sensor_width), static_cast<unsigned>(stream->sensor_height));
        return false;
    }

    v4l2_requestbuffers request = {};
    request.count = VIDEO_BUFFER_COUNT;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (ioctl(stream->fd, VIDIOC_REQBUFS, &request) != 0) {
        LOG_E(TAG, "Failed to request buffers");
        return false;
    }

    for (int i = 0; i < VIDEO_BUFFER_COUNT; i++) {
        v4l2_buffer buffer = {};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = i;
        if (ioctl(stream->fd, VIDIOC_QUERYBUF, &buffer) != 0) {
            LOG_E(TAG, "Failed to query buffer %d", i);
            return false;
        }
        void* memory = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, stream->fd, buffer.m.offset);
        if (memory == MAP_FAILED) {
            LOG_E(TAG, "Failed to map buffer %d", i);
            return false;
        }
        stream->buffers[i] = static_cast<uint8_t*>(memory);
        stream->buffer_lengths[i] = buffer.length;
        if (ioctl(stream->fd, VIDIOC_QBUF, &buffer) != 0) {
            LOG_E(TAG, "Failed to queue buffer %d", i);
            return false;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(stream->fd, VIDIOC_STREAMON, &type) != 0) {
        LOG_E(TAG, "Failed to start streaming");
        return false;
    }
    stream->is_streaming = true;
    return true;
}

static bool create_converters(Ov02c10Stream* stream) {
    stream->frame = static_cast<uint8_t*>(heap_caps_malloc(FRAME_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_CACHE_ALIGNED));
    if (stream->frame == nullptr) {
        LOG_E(TAG, "Failed to allocate a frame");
        return false;
    }

    ppa_client_config_t ppa_config = {};
    ppa_config.oper_type = PPA_OPERATION_SRM;
    ppa_config.max_pending_trans_num = 1;
    if (ppa_register_client(&ppa_config, &stream->ppa) != ESP_OK) {
        LOG_E(TAG, "Failed to register the PPA client");
        return false;
    }

    jpeg_encode_engine_cfg_t jpeg_config = {};
    jpeg_config.timeout_ms = 1000;
    if (jpeg_new_encoder_engine(&jpeg_config, &stream->jpeg_encoder) != ESP_OK) {
        LOG_E(TAG, "Failed to create the JPEG encoder");
        return false;
    }
    return true;
}

static error_t open_stream(Device* device, CameraHandle* out_handle) {
    error_t error = init_video(device);
    if (error != ERROR_NONE) {
        return error;
    }

    auto* stream = new (std::nothrow) Ov02c10Stream();
    if (stream == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    stream->device = device;

    if (!create_converters(stream) || !start_video(stream)) {
        close_stream(stream);
        return ERROR_RESOURCE;
    }

    *out_handle = stream;
    return ERROR_NONE;
}

static error_t release_frame(CameraHandle handle) {
    auto* stream = static_cast<Ov02c10Stream*>(handle);
    if (stream->dequeued_buffer < 0) {
        return ERROR_INVALID_STATE;
    }

    v4l2_buffer buffer = {};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = stream->dequeued_buffer;
    stream->dequeued_buffer = -1;
    if (ioctl(stream->fd, VIDIOC_QBUF, &buffer) != 0) {
        LOG_E(TAG, "Failed to queue a buffer: %d", errno);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

/** Waits with VIDIOC_DQBUF, because poll() on an esp_video device always waits for the full timeout. */
static error_t dequeue_buffer(int fd, uint32_t timeout_ms, v4l2_buffer* buffer) {
    timeval timeout = {};
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;
    *buffer = {};
    buffer->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer->memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout) != 0 || ioctl(fd, VIDIOC_DQBUF, buffer) != 0) {
        if (errno == ETIMEDOUT) {
            return ERROR_TIMEOUT;
        }
        LOG_E(TAG, "Failed to get a frame: %d", errno);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

static error_t get_frame(CameraHandle handle, uint8_t** out_frame, size_t* out_length, uint32_t timeout_ms, uint32_t* out_width, uint32_t* out_height) {
    auto* stream = static_cast<Ov02c10Stream*>(handle);

    v4l2_buffer buffer;
    error_t dequeue_error = dequeue_buffer(stream->fd, timeout_ms, &buffer);
    if (dequeue_error != ERROR_NONE) {
        return dequeue_error;
    }
    stream->dequeued_buffer = static_cast<int>(buffer.index);

    const CameraRotation rotation = stream->rotation;
    const uint32_t width = is_sideways(rotation) ? FRAME_HEIGHT : FRAME_WIDTH;
    const uint32_t height = is_sideways(rotation) ? FRAME_WIDTH : FRAME_HEIGHT;

    ppa_srm_oper_config_t config = {};
    config.in.buffer = stream->buffers[buffer.index];
    config.in.pic_w = stream->sensor_width;
    config.in.pic_h = stream->sensor_height;
    config.in.block_w = FRAME_WIDTH;
    config.in.block_h = FRAME_HEIGHT;
    config.in.block_offset_x = (stream->sensor_width - FRAME_WIDTH) / 2;
    config.in.block_offset_y = (stream->sensor_height - FRAME_HEIGHT) / 2;
    config.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    config.out.buffer = stream->frame;
    config.out.buffer_size = FRAME_SIZE;
    config.out.pic_w = width;
    config.out.pic_h = height;
    config.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    config.rotation_angle = to_ppa_rotation(rotation);
    config.scale_x = 1.0f;
    config.scale_y = 1.0f;
    config.mode = PPA_TRANS_MODE_BLOCKING;
    esp_err_t error = ppa_do_scale_rotate_mirror(stream->ppa, &config);
    if (error != ESP_OK) {
        LOG_E(TAG, "Failed to convert a frame: %s", esp_err_to_name(error));
        release_frame(handle);
        return ERROR_RESOURCE;
    }

    *out_frame = stream->frame;
    *out_length = FRAME_SIZE;
    if (out_width != nullptr) {
        *out_width = width;
    }
    if (out_height != nullptr) {
        *out_height = height;
    }
    return ERROR_NONE;
}

static uint32_t get_width(CameraHandle handle) {
    return is_sideways(static_cast<Ov02c10Stream*>(handle)->rotation) ? FRAME_HEIGHT : FRAME_WIDTH;
}

static uint32_t get_height(CameraHandle handle) {
    return is_sideways(static_cast<Ov02c10Stream*>(handle)->rotation) ? FRAME_WIDTH : FRAME_HEIGHT;
}

static error_t set_rotation(CameraHandle handle, CameraRotation rotation) {
    static_cast<Ov02c10Stream*>(handle)->rotation = rotation;
    return ERROR_NONE;
}

static error_t capture_jpeg(CameraHandle handle, uint8_t** out_jpeg, size_t* out_length, uint8_t quality) {
    auto* stream = static_cast<Ov02c10Stream*>(handle);

    // The encoder doesn't check the size, so this must fit the largest possible JPEG
    jpeg_encode_memory_alloc_cfg_t memory_config = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
    size_t jpeg_size = 0;
    auto* jpeg = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(FRAME_SIZE, &memory_config, &jpeg_size));
    if (jpeg == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    uint8_t* frame = nullptr;
    size_t frame_length = 0;
    jpeg_encode_cfg_t config = {};
    error_t error = get_frame(handle, &frame, &frame_length, JPEG_FRAME_TIMEOUT_MS, &config.width, &config.height);
    if (error != ERROR_NONE) {
        heap_caps_free(jpeg);
        return error;
    }
    config.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
    config.sub_sample = JPEG_DOWN_SAMPLING_YUV420;
    config.image_quality = quality;
    uint32_t jpeg_length = 0;
    esp_err_t encode_error = jpeg_encoder_process(stream->jpeg_encoder, &config, frame, frame_length, jpeg, jpeg_size, &jpeg_length);
    release_frame(handle);
    if (encode_error != ESP_OK) {
        LOG_E(TAG, "Failed to encode a JPEG: %s", esp_err_to_name(encode_error));
        heap_caps_free(jpeg);
        return ERROR_RESOURCE;
    }

    *out_jpeg = jpeg;
    *out_length = jpeg_length;
    return ERROR_NONE;
}

static const CameraApi ov02c10_camera_api = {
    .open = open_stream,
    .close = close_stream,
    .get_frame = get_frame,
    .release_frame = release_frame,
    .get_width = get_width,
    .get_height = get_height,
    .set_rotation = set_rotation,
    .capture_jpeg = capture_jpeg
};

// endregion

// region Driver

static error_t probe(Device* device) {
    uint8_t chip_id[2] = {};
    error_t error = i2c_controller_write_read(device_get_parent(device), GET_CONFIG(device)->address, REG_CHIP_ID, sizeof(REG_CHIP_ID), chip_id, sizeof(chip_id), I2C_TIMEOUT);
    if (error != ERROR_NONE) {
        return error;
    }
    return chip_id[0] == CHIP_ID[0] && chip_id[1] == CHIP_ID[1] ? ERROR_NONE : ERROR_NOT_FOUND;
}

static error_t start(Device* device) {
    if (device_get_type(device_get_parent(device)) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

static error_t stop(Device*) {
    return ERROR_NONE;
}

extern "C" {

Driver ov02c10_driver = {
    .name = "ov02c10",
    .compatible = (const char*[]) { "ovti,ov02c10", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = probe,
    .api = &ov02c10_camera_api,
    .device_type = &CAMERA_TYPE,
    .internal = nullptr
};

}

// endregion
