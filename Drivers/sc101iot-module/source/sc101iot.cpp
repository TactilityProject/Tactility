// SPDX-License-Identifier: Apache-2.0
#include <drivers/sc101iot.h>

#include "dvp_fixes.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/camera.h>
#include <tactility/drivers/esp32_i2c_master.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#include <driver/gpio.h>
#include <driver/jpeg_encode.h>
#include <driver/ppa.h>
#include <esp_heap_caps.h>
#include <esp_video_device.h>
#include <esp_video_init.h>
#include <esp_video_ioctl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <new>

#define TAG "SC101IOT"

#define GET_CONFIG(device) (static_cast<const Sc101iotConfig*>((device)->config))

// Registers have 16 bit addresses: this one selects the high byte
static constexpr uint8_t REG_PAGE = 0xF0;
// Register 0x3640
static constexpr uint8_t PIXEL_CLOCK_DELAY_PAGE = 0x36;
static constexpr uint8_t PIXEL_CLOCK_DELAY_REG = 0x40;
static constexpr uint8_t PIXEL_CLOCK_DELAY_MASK = 0x03;
static constexpr uint32_t I2C_FREQUENCY = 100000;
static constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(50);

static constexpr int VIDEO_BUFFER_COUNT = 2;
static constexpr uint32_t JPEG_FRAME_TIMEOUT_MS = 500;

static constexpr uint32_t SENSOR_WIDTH = 1280;
static constexpr uint32_t SENSOR_HEIGHT = 720;
static constexpr size_t SENSOR_FRAME_SIZE = SENSOR_WIDTH * SENSOR_HEIGHT * 2;

// Frames are smaller than photos, so more of the picture fits on the display
static constexpr uint32_t FRAME_DIVIDER = 2;
static constexpr uint32_t FRAME_WIDTH = SENSOR_WIDTH / FRAME_DIVIDER;
static constexpr uint32_t FRAME_HEIGHT = SENSOR_HEIGHT / FRAME_DIVIDER;
static constexpr size_t FRAME_SIZE = FRAME_WIDTH * FRAME_HEIGHT * 2;

struct Sc101iotStream : CameraHandleData {
    int fd = -1;
    bool video_initialized = false;
    GpioDescriptor* reset_pin = nullptr;
    GpioDescriptor* power_down_pin = nullptr;
    GpioDescriptor* flash_pin = nullptr;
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

static CameraRotation get_mounted_rotation(const Sc101iotStream* stream) {
    return static_cast<CameraRotation>((stream->rotation + GET_CONFIG(stream->device)->rotation_offset) % 360);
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

static GpioDescriptor* acquire_output(const GpioPinSpec& spec) {
    return gpio_descriptor_acquire(spec.gpio_controller, spec.pin, spec.flags | GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
}

static bool power_on(Sc101iotStream* stream) {
    const auto* config = GET_CONFIG(stream->device);
    stream->reset_pin = acquire_output(config->pin_reset);
    stream->power_down_pin = acquire_output(config->pin_power_down);
    if (stream->reset_pin == nullptr || stream->power_down_pin == nullptr) {
        LOG_E(TAG, "Failed to acquire pins");
        return false;
    }

    if (gpio_descriptor_set_level(stream->reset_pin, true) != ERROR_NONE ||
        gpio_descriptor_set_level(stream->power_down_pin, false) != ERROR_NONE) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gpio_descriptor_set_level(stream->reset_pin, false) != ERROR_NONE) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    return true;
}

static bool has_flash(Device* device) {
    return GET_CONFIG(device)->pin_flash.gpio_controller != nullptr;
}

static bool acquire_flash(Sc101iotStream* stream) {
    const auto& spec = GET_CONFIG(stream->device)->pin_flash;
    if (spec.gpio_controller == nullptr) {
        return true;
    }
    stream->flash_pin = acquire_output(spec);
    if (stream->flash_pin == nullptr || gpio_descriptor_set_level(stream->flash_pin, false) != ERROR_NONE) {
        LOG_E(TAG, "Failed to acquire the flash pin");
        return false;
    }
    // Open drain: the pin only pulls the flash control line low
    return gpio_set_direction(static_cast<gpio_num_t>(spec.pin), GPIO_MODE_OUTPUT_OD) == ESP_OK;
}

static error_t set_flash(CameraHandle handle, bool enabled) {
    auto* stream = static_cast<Sc101iotStream*>(handle);
    if (stream->flash_pin == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return gpio_descriptor_set_level(stream->flash_pin, enabled);
}

static void power_off(Sc101iotStream* stream) {
    if (stream->flash_pin != nullptr) {
        gpio_descriptor_set_level(stream->flash_pin, false);
        gpio_descriptor_release(stream->flash_pin);
    }
    if (stream->power_down_pin != nullptr) {
        gpio_descriptor_set_level(stream->power_down_pin, true);
        gpio_descriptor_release(stream->power_down_pin);
    }
    if (stream->reset_pin != nullptr) {
        gpio_descriptor_set_level(stream->reset_pin, true);
        gpio_descriptor_release(stream->reset_pin);
    }
}

static error_t close_stream(CameraHandle handle) {
    auto* stream = static_cast<Sc101iotStream*>(handle);
    if (stream->jpeg_encoder != nullptr) {
        jpeg_del_encoder_engine(stream->jpeg_encoder);
    }
    if (stream->ppa != nullptr) {
        ppa_unregister_client(stream->ppa);
    }
    if (stream->fd >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(stream->fd, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < VIDEO_BUFFER_COUNT; i++) {
            if (stream->buffers[i] != nullptr) {
                munmap(stream->buffers[i], stream->buffer_lengths[i]);
            }
        }
        close(stream->fd);
    }
    if (stream->video_initialized) {
        esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_DVP);
    }
    power_off(stream);
    heap_caps_free(stream->frame);
    delete stream;
    return ERROR_NONE;
}

// esp_video supports one DVP camera. Callers must not open the camera more than once at the same time.
static error_t init_video(Device* device) {
    const auto* config = GET_CONFIG(device);
    const auto get_pin = [](const GpioPinSpec& spec) { return static_cast<gpio_num_t>(spec.pin); };

    esp_video_init_dvp_config_t dvp_config = {};
    dvp_config.sccb_config.init_sccb = false;
    dvp_config.sccb_config.i2c_handle = esp32_i2c_master_get_bus_handle(device_get_parent(device));
    dvp_config.sccb_config.freq = I2C_FREQUENCY;
    dvp_config.reset_pin = GPIO_NUM_NC;
    dvp_config.pwdn_pin = GPIO_NUM_NC;
    dvp_config.dvp_pin.data_width = CAM_CTLR_DATA_WIDTH_8;
    dvp_config.dvp_pin.data_io[0] = get_pin(config->pin_d0);
    dvp_config.dvp_pin.data_io[1] = get_pin(config->pin_d1);
    dvp_config.dvp_pin.data_io[2] = get_pin(config->pin_d2);
    dvp_config.dvp_pin.data_io[3] = get_pin(config->pin_d3);
    dvp_config.dvp_pin.data_io[4] = get_pin(config->pin_d4);
    dvp_config.dvp_pin.data_io[5] = get_pin(config->pin_d5);
    dvp_config.dvp_pin.data_io[6] = get_pin(config->pin_d6);
    dvp_config.dvp_pin.data_io[7] = get_pin(config->pin_d7);
    dvp_config.dvp_pin.vsync_io = get_pin(config->pin_vsync);
    dvp_config.dvp_pin.de_io = get_pin(config->pin_de);
    dvp_config.dvp_pin.pclk_io = get_pin(config->pin_pclk);
    dvp_config.dvp_pin.xclk_io = GPIO_NUM_NC;
    if (dvp_config.sccb_config.i2c_handle == nullptr) {
        LOG_E(TAG, "Failed to get the I2C bus");
        return ERROR_RESOURCE;
    }

    esp_video_init_config_t video_config = {};
    video_config.dvp = &dvp_config;
    esp_err_t error = esp_video_init_with_flags(&video_config, ESP_VIDEO_INIT_FLAGS_DVP);
    if (error != ESP_OK) {
        LOG_E(TAG, "Camera not found: %s", esp_err_to_name(error));
        return ERROR_NOT_FOUND;
    }
    return ERROR_NONE;
}

// The sensor settings of esp_cam_sensor delay the pixel clock too much for the ESP32-S31
static error_t remove_pixel_clock_delay(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    const uint8_t address = GET_CONFIG(device)->address;
    error_t error = i2c_controller_register8_set(i2c_controller, address, REG_PAGE, PIXEL_CLOCK_DELAY_PAGE, I2C_TIMEOUT);
    if (error != ERROR_NONE) {
        return error;
    }
    return i2c_controller_register8_reset_bits(i2c_controller, address, PIXEL_CLOCK_DELAY_REG, PIXEL_CLOCK_DELAY_MASK, I2C_TIMEOUT);
}

static bool start_video(Sc101iotStream* stream) {
    stream->fd = open(ESP_VIDEO_DVP_DEVICE_NAME, O_RDONLY);
    if (stream->fd < 0) {
        LOG_E(TAG, "Failed to open %s", ESP_VIDEO_DVP_DEVICE_NAME);
        return false;
    }

    v4l2_format format = {};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(stream->fd, VIDIOC_G_FMT, &format) != 0) {
        LOG_E(TAG, "Failed to get the format");
        return false;
    }
    if (format.fmt.pix.pixelformat != V4L2_PIX_FMT_UYVY || format.fmt.pix.width != SENSOR_WIDTH || format.fmt.pix.height != SENSOR_HEIGHT) {
        LOG_E(TAG, "Unexpected format: %ux%u", static_cast<unsigned>(format.fmt.pix.width), static_cast<unsigned>(format.fmt.pix.height));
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
    return true;
}

static bool create_converters(Sc101iotStream* stream) {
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
    auto* stream = new (std::nothrow) Sc101iotStream();
    if (stream == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    stream->device = device;

    if (!power_on(stream) || !acquire_flash(stream)) {
        close_stream(stream);
        return ERROR_RESOURCE;
    }

    error_t error = init_video(device);
    if (error != ERROR_NONE) {
        close_stream(stream);
        return error;
    }
    stream->video_initialized = true;

    if (remove_pixel_clock_delay(device) != ERROR_NONE || !create_converters(stream) || !start_video(stream)) {
        close_stream(stream);
        return ERROR_RESOURCE;
    }

    *out_handle = stream;
    return ERROR_NONE;
}

static error_t release_frame(CameraHandle handle) {
    auto* stream = static_cast<Sc101iotStream*>(handle);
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

static error_t dequeue_frame(Sc101iotStream* stream, uint32_t timeout_ms) {
    const TickType_t start_time = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    while (true) {
        const TickType_t elapsed = xTaskGetTickCount() - start_time;
        v4l2_buffer buffer;
        error_t error = dequeue_buffer(stream->fd, elapsed < timeout ? pdTICKS_TO_MS(timeout - elapsed) : 0, &buffer);
        if (error != ERROR_NONE) {
            return error;
        }
        stream->dequeued_buffer = static_cast<int>(buffer.index);
        if (dvp_is_frame_complete(stream->buffers[buffer.index])) {
            return ERROR_NONE;
        }

        error = release_frame(stream);
        if (error != ERROR_NONE) {
            return error;
        }
    }
}

/** Converts the dequeued frame to RGB565 with the requested rotation, and makes it smaller by the divider. */
static error_t convert_frame(Sc101iotStream* stream, uint32_t divider, uint8_t* output, uint32_t* out_width, uint32_t* out_height) {
    const CameraRotation rotation = get_mounted_rotation(stream);
    const uint32_t width = SENSOR_WIDTH / divider;
    const uint32_t height = SENSOR_HEIGHT / divider;
    *out_width = is_sideways(rotation) ? height : width;
    *out_height = is_sideways(rotation) ? width : height;

    ppa_srm_oper_config_t config = {};
    config.in.buffer = stream->buffers[stream->dequeued_buffer];
    config.in.pic_w = SENSOR_WIDTH;
    config.in.pic_h = SENSOR_HEIGHT;
    config.in.block_w = SENSOR_WIDTH;
    config.in.block_h = SENSOR_HEIGHT;
    config.in.srm_cm = PPA_SRM_COLOR_MODE_YUV422_UYVY;
    config.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
    config.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
    config.out.buffer = output;
    config.out.buffer_size = width * height * 2;
    config.out.pic_w = *out_width;
    config.out.pic_h = *out_height;
    config.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    config.rotation_angle = to_ppa_rotation(rotation);
    config.scale_x = 1.0f / static_cast<float>(divider);
    config.scale_y = 1.0f / static_cast<float>(divider);
    config.mode = PPA_TRANS_MODE_BLOCKING;
    esp_err_t error = ppa_do_scale_rotate_mirror(stream->ppa, &config);
    if (error != ESP_OK) {
        LOG_E(TAG, "Failed to convert a frame: %s", esp_err_to_name(error));
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

static error_t get_frame(CameraHandle handle, uint8_t** out_frame, size_t* out_length, uint32_t timeout_ms, uint32_t* out_width, uint32_t* out_height) {
    auto* stream = static_cast<Sc101iotStream*>(handle);
    error_t error = dequeue_frame(stream, timeout_ms);
    if (error != ERROR_NONE) {
        return error;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    error = convert_frame(stream, FRAME_DIVIDER, stream->frame, &width, &height);
    if (error != ERROR_NONE) {
        release_frame(handle);
        return error;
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
    return is_sideways(get_mounted_rotation(static_cast<Sc101iotStream*>(handle))) ? FRAME_HEIGHT : FRAME_WIDTH;
}

static uint32_t get_height(CameraHandle handle) {
    return is_sideways(get_mounted_rotation(static_cast<Sc101iotStream*>(handle))) ? FRAME_WIDTH : FRAME_HEIGHT;
}

static error_t set_rotation(CameraHandle handle, CameraRotation rotation) {
    static_cast<Sc101iotStream*>(handle)->rotation = rotation;
    return ERROR_NONE;
}

static error_t capture_jpeg(CameraHandle handle, uint8_t** out_jpeg, size_t* out_length, uint8_t quality) {
    auto* stream = static_cast<Sc101iotStream*>(handle);

    auto* photo = static_cast<uint8_t*>(heap_caps_malloc(SENSOR_FRAME_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_CACHE_ALIGNED));
    // The encoder doesn't check the size, so this must fit the largest possible JPEG
    jpeg_encode_memory_alloc_cfg_t memory_config = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
    size_t jpeg_size = 0;
    auto* jpeg = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(SENSOR_FRAME_SIZE, &memory_config, &jpeg_size));
    if (photo == nullptr || jpeg == nullptr) {
        heap_caps_free(photo);
        heap_caps_free(jpeg);
        return ERROR_OUT_OF_MEMORY;
    }

    jpeg_encode_cfg_t config = {};
    error_t error = dequeue_frame(stream, JPEG_FRAME_TIMEOUT_MS);
    if (error == ERROR_NONE) {
        error = convert_frame(stream, 1, photo, &config.width, &config.height);
        release_frame(handle);
    }

    uint32_t jpeg_length = 0;
    if (error == ERROR_NONE) {
        config.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
        config.sub_sample = JPEG_DOWN_SAMPLING_YUV420;
        config.image_quality = quality;
        esp_err_t encode_error = jpeg_encoder_process(stream->jpeg_encoder, &config, photo, SENSOR_FRAME_SIZE, jpeg, jpeg_size, &jpeg_length);
        if (encode_error != ESP_OK) {
            LOG_E(TAG, "Failed to encode a JPEG: %s", esp_err_to_name(encode_error));
            error = ERROR_RESOURCE;
        }
    }
    heap_caps_free(photo);
    if (error != ERROR_NONE) {
        heap_caps_free(jpeg);
        return error;
    }

    *out_jpeg = jpeg;
    *out_length = jpeg_length;
    return ERROR_NONE;
}

static const CameraApi sc101iot_camera_api = {
    .open = open_stream,
    .close = close_stream,
    .get_frame = get_frame,
    .release_frame = release_frame,
    .get_width = get_width,
    .get_height = get_height,
    .set_rotation = set_rotation,
    .capture_jpeg = capture_jpeg,
    .has_flash = has_flash,
    .set_flash = set_flash
};

// endregion

// region Driver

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

Driver sc101iot_driver = {
    .name = "sc101iot",
    .compatible = (const char*[]) { "smartsens,sc101iot", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &sc101iot_camera_api,
    .device_type = &CAMERA_TYPE,
    .internal = nullptr
};

}

// endregion
