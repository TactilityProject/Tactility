#include "DrmDisplay.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/log.h>

#include <drm.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace linux_desktop {

constexpr auto* TAG = "DrmDisplay";
constexpr int MAX_CARDS = 8;

namespace {

template<typename T>
uint64_t to_pointer(T* pointer) {
    return reinterpret_cast<uint64_t>(pointer);
}

bool find_connected_screen(int fd, uint32_t* connector_id, uint32_t* crtc_id, drm_mode_modeinfo* mode, uint32_t* width_mm) {
    // The first call reports the counts, the second fills the arrays
    drm_mode_card_res resources = {};
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) != 0 || resources.count_connectors == 0) {
        return false;
    }
    std::vector<uint32_t> connectors(resources.count_connectors);
    std::vector<uint32_t> crtcs(resources.count_crtcs);
    std::vector<uint32_t> encoders(resources.count_encoders);
    std::vector<uint32_t> framebuffers(resources.count_fbs);
    resources.connector_id_ptr = to_pointer(connectors.data());
    resources.crtc_id_ptr = to_pointer(crtcs.data());
    resources.encoder_id_ptr = to_pointer(encoders.data());
    resources.fb_id_ptr = to_pointer(framebuffers.data());
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) != 0) {
        return false;
    }

    for (uint32_t i = 0; i < resources.count_connectors; i++) {
        drm_mode_get_connector connector = {};
        connector.connector_id = connectors[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) != 0 || connector.connection != 1 || connector.count_modes == 0) {
            continue;
        }
        std::vector<drm_mode_modeinfo> modes(connector.count_modes);
        std::vector<uint32_t> connector_encoders(connector.count_encoders);
        std::vector<uint32_t> properties(connector.count_props);
        std::vector<uint64_t> property_values(connector.count_props);
        connector.modes_ptr = to_pointer(modes.data());
        connector.encoders_ptr = to_pointer(connector_encoders.data());
        connector.props_ptr = to_pointer(properties.data());
        connector.prop_values_ptr = to_pointer(property_values.data());
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) != 0 || connector.count_modes == 0) {
            continue;
        }
        modes.resize(std::min<size_t>(modes.size(), connector.count_modes));
        connector_encoders.resize(std::min<size_t>(connector_encoders.size(), connector.count_encoders));

        const auto preferred = std::find_if(modes.begin(), modes.end(), [](const drm_mode_modeinfo& candidate) {
            return (candidate.type & DRM_MODE_TYPE_PREFERRED) != 0;
        });
        *mode = preferred != modes.end() ? *preferred : modes[0];

        // The CRTC that drives the connector now, or else the first that one of its encoders can use
        uint32_t crtc = 0;
        if (connector.encoder_id != 0) {
            drm_mode_get_encoder encoder = {};
            encoder.encoder_id = connector.encoder_id;
            if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) == 0) {
                crtc = encoder.crtc_id;
            }
        }
        for (size_t e = 0; crtc == 0 && e < connector_encoders.size(); e++) {
            drm_mode_get_encoder encoder = {};
            encoder.encoder_id = connector_encoders[e];
            if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) != 0) {
                continue;
            }
            for (uint32_t c = 0; c < resources.count_crtcs; c++) {
                if ((encoder.possible_crtcs & (1U << c)) != 0) {
                    crtc = crtcs[c];
                    break;
                }
            }
        }
        if (crtc != 0) {
            *connector_id = connectors[i];
            *crtc_id = crtc;
            *width_mm = connector.mm_width;
            return true;
        }
    }
    return false;
}

bool create_frame_buffer(DrmDisplay* display) {
    drm_mode_create_dumb create = {};
    create.width = display->width;
    create.height = display->height;
    create.bpp = 16;
    if (ioctl(display->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
        LOG_E(TAG, "Failed to create the frame buffer: %s", strerror(errno));
        return false;
    }
    display->handle = create.handle;
    display->pitch = create.pitch;
    display->size = create.size;

    drm_mode_fb_cmd frame_buffer = {};
    frame_buffer.width = display->width;
    frame_buffer.height = display->height;
    frame_buffer.pitch = display->pitch;
    frame_buffer.bpp = 16;
    frame_buffer.depth = 16;
    frame_buffer.handle = display->handle;
    if (ioctl(display->fd, DRM_IOCTL_MODE_ADDFB, &frame_buffer) != 0) {
        LOG_E(TAG, "Failed to add the frame buffer: %s", strerror(errno));
        return false;
    }
    display->fb_id = frame_buffer.fb_id;

    drm_mode_map_dumb map = {};
    map.handle = display->handle;
    if (ioctl(display->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) {
        LOG_E(TAG, "Failed to map the frame buffer: %s", strerror(errno));
        return false;
    }
    void* pixels = mmap(nullptr, display->size, PROT_READ | PROT_WRITE, MAP_SHARED, display->fd, static_cast<off_t>(map.offset));
    if (pixels == MAP_FAILED) {
        LOG_E(TAG, "Failed to map the frame buffer: %s", strerror(errno));
        return false;
    }
    display->pixels = static_cast<uint8_t*>(pixels);
    memset(display->pixels, 0, display->size);
    return true;
}

bool set_crtc(int fd, uint32_t crtc_id, uint32_t fb_id, uint32_t* connector_id, const drm_mode_modeinfo& mode) {
    drm_mode_crtc crtc = {};
    crtc.crtc_id = crtc_id;
    crtc.fb_id = fb_id;
    crtc.set_connectors_ptr = to_pointer(connector_id);
    crtc.count_connectors = 1;
    crtc.mode = mode;
    crtc.mode_valid = 1;
    return ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc) == 0;
}

} // namespace

bool drm_display_open(DrmDisplay* display) {
    drm_mode_modeinfo mode = {};
    for (int card = 0; card < MAX_CARDS && display->fd < 0; card++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", card);
        const int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (find_connected_screen(fd, &display->connector_id, &display->crtc_id, &mode, &display->width_mm)) {
            display->fd = fd;
            LOG_I(TAG, "Using %s at %ux%u", path, mode.hdisplay, mode.vdisplay);
        } else {
            close(fd);
        }
    }
    if (display->fd < 0) {
        LOG_E(TAG, "No DRM card with a connected screen");
        return false;
    }
    display->width = mode.hdisplay;
    display->height = mode.vdisplay;

    drm_mode_crtc saved = {};
    saved.crtc_id = display->crtc_id;
    if (ioctl(display->fd, DRM_IOCTL_MODE_GETCRTC, &saved) == 0 && saved.mode_valid) {
        display->saved_fb_id = saved.fb_id;
        display->saved_mode = saved.mode;
        display->has_saved_mode = true;
    }

    if (!create_frame_buffer(display) || !set_crtc(display->fd, display->crtc_id, display->fb_id, &display->connector_id, mode)) {
        LOG_E(TAG, "Failed to show the frame buffer: %s", strerror(errno));
        drm_display_close(display);
        return false;
    }
    return true;
}

void drm_display_restore_console(DrmDisplay* display) {
    if (display->fd >= 0 && display->has_saved_mode) {
        set_crtc(display->fd, display->crtc_id, display->saved_fb_id, &display->connector_id, display->saved_mode);
    }
}

void drm_display_close(DrmDisplay* display) {
    if (display->fd < 0) {
        return;
    }
    drm_display_restore_console(display);
    if (display->pixels != nullptr) {
        munmap(display->pixels, display->size);
        display->pixels = nullptr;
    }
    if (display->fb_id != 0) {
        ioctl(display->fd, DRM_IOCTL_MODE_RMFB, &display->fb_id);
        display->fb_id = 0;
    }
    if (display->handle != 0) {
        drm_mode_destroy_dumb destroy = {};
        destroy.handle = display->handle;
        ioctl(display->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        display->handle = 0;
    }
    close(display->fd);
    display->fd = -1;
}

} // namespace linux_desktop

// region Driver

namespace {

#define GET_DISPLAY(device) (static_cast<linux_desktop::DrmDisplay*>(const_cast<void*>((device)->config)))

error_t draw_bitmap(Device* device, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    auto* display = GET_DISPLAY(device);
    const int32_t width = x_end - x_start;
    const auto* source = static_cast<const uint8_t*>(color_data);
    for (int32_t y = y_start; y < y_end; y++) {
        memcpy(display->pixels + y * display->pitch + x_start * 2, source, width * 2);
        source += width * 2;
    }
    // Drivers that scan out the buffer directly ignore this, others (e.g. USB displays) need it
    drm_clip_rect clip = {
        static_cast<unsigned short>(x_start), static_cast<unsigned short>(y_start),
        static_cast<unsigned short>(x_end), static_cast<unsigned short>(y_end)
    };
    drm_mode_fb_dirty_cmd dirty = {};
    dirty.fb_id = display->fb_id;
    dirty.num_clips = 1;
    dirty.clips_ptr = reinterpret_cast<uint64_t>(&clip);
    ioctl(display->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
    return ERROR_NONE;
}

DisplayColorFormat get_color_format(Device*) {
    return DISPLAY_COLOR_FORMAT_RGB565;
}

uint16_t get_resolution_x(Device* device) {
    return GET_DISPLAY(device)->width;
}

uint16_t get_resolution_y(Device* device) {
    return GET_DISPLAY(device)->height;
}

error_t reset(Device*) { return ERROR_NONE; }
error_t init(Device*) { return ERROR_NONE; }
error_t start(Device*) { return ERROR_NONE; }
error_t stop(Device*) { return ERROR_NONE; }

const DisplayApi drm_display_api = {
    .capabilities = 0,
    .reset = reset,
    .init = init,
    .draw_bitmap = draw_bitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = nullptr,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = nullptr,
    .get_mirror_y = nullptr,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = nullptr,
    .disp_on_off = nullptr,
    .disp_sleep = nullptr,
    .get_color_format = get_color_format,
    .get_resolution_x = get_resolution_x,
    .get_resolution_y = get_resolution_y,
    .get_frame_buffer = nullptr,
    .get_frame_buffer_count = nullptr,
    .get_backlight = nullptr,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

} // namespace

extern "C" {

Driver drm_display_driver = {
    .name = "drm-display",
    .compatible = (const char*[]) { "tactility,drm-display", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &drm_display_api,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr,
};

}

// endregion
