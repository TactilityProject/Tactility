// SPDX-License-Identifier: Apache-2.0
// Replaces functions of the DVP driver (esp_driver_cam) at link time, see the --wrap options in CMakeLists.txt
#include "dvp_fixes.h"

#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_cam_ctlr_dvp_dma.h>
#include <esp_idf_version.h>
#include <esp_private/periph_ctrl.h>
#include <hal/cam_ll.h>
#include <soc/hp_sys_clkrst_struct.h>

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 2, 0)
#error "Check which fixes ESP-IDF has now"
#endif

// The DMA writes whole cache lines, so every descriptor must cover a multiple of the cache line size
static constexpr size_t DESCRIPTOR_BUFFER_SIZE = 3968;
static constexpr size_t TAIL_SIZE = 64;
// Frame buffers of the camera driver and the spare one of the DVP driver
static constexpr size_t MAX_BUFFERS = 3;

struct FrameStatus {
    const uint8_t* buffer;
    bool complete;
};

static FrameStatus frame_statuses[MAX_BUFFERS];
// Receives the data after the end of a frame that is too long
DRAM_DMA_ALIGNED_ATTR static uint8_t tail[TAIL_SIZE];

bool dvp_is_frame_complete(const uint8_t* buffer) {
    for (const auto& status : frame_statuses) {
        if (status.buffer == buffer) {
            return status.complete;
        }
    }
    return false;
}

extern "C" {

esp_err_t __real_esp_cam_ctlr_dvp_dma_init(esp_cam_ctlr_dvp_dma_t* dma, uint32_t burst_size, size_t size);
esp_err_t __real_esp_cam_ctlr_dvp_dma_reset(esp_cam_ctlr_dvp_dma_t* dma);
size_t __real_esp_cam_ctlr_dvp_dma_get_recv_size(esp_cam_ctlr_dvp_dma_t* dma);

esp_err_t __wrap_esp_cam_ctlr_dvp_dma_init(esp_cam_ctlr_dvp_dma_t* dma, uint32_t burst_size, size_t size) {
    for (auto& status : frame_statuses) {
        status = {};
    }

    // The default core clock is too slow for the pixel clock: use 120 MHz / 2
    PERIPH_RCC_ATOMIC() {
        HP_SYS_CLKRST.ref_120m_ctrl0.reg_ref_120m_clk_en = 1;
        HP_SYS_CLKRST.lcdcam_lcdcam_ctrl0.reg_lcdcam_clk_src_sel = 1;
        HAL_FORCE_MODIFY_U32_REG_FIELD(HP_SYS_CLKRST.lcdcam_lcdcam_ctrl0, reg_lcdcam_clk_div_num, 1);
        HAL_FORCE_MODIFY_U32_REG_FIELD(HP_SYS_CLKRST.lcdcam_lcdcam_ctrl0, reg_lcdcam_clk_div_denominator, 0);
        HAL_FORCE_MODIFY_U32_REG_FIELD(HP_SYS_CLKRST.lcdcam_lcdcam_ctrl0, reg_lcdcam_clk_div_numerator, 0);
    }

    // The size only determines the number of descriptors that are allocated
    const size_t descriptor_count = (size + DESCRIPTOR_BUFFER_SIZE - 1) / DESCRIPTOR_BUFFER_SIZE + 1;
    esp_err_t error = __real_esp_cam_ctlr_dvp_dma_init(dma, burst_size, descriptor_count * ESP_CAM_CTLR_DVP_DMA_DESC_BUFFER_MAX_SIZE);
    if (error != ESP_OK) {
        return error;
    }
    dma->size = size;
    return ESP_OK;
}

esp_err_t IRAM_ATTR __wrap_esp_cam_ctlr_dvp_dma_reset(esp_cam_ctlr_dvp_dma_t* dma) {
    // Data that is left from the previous frame would shift the next one
    cam_ll_fifo_reset(CAM_LL_GET_HW(0));
    return __real_esp_cam_ctlr_dvp_dma_reset(dma);
}

static void IRAM_ATTR set_descriptor(esp_cam_ctlr_dvp_dma_desc_t& descriptor, uint8_t* buffer, size_t size, esp_cam_ctlr_dvp_dma_desc_t* next) {
    descriptor.dw0.size = size;
    descriptor.dw0.length = 0;
    descriptor.dw0.err_eof = 0;
    descriptor.dw0.suc_eof = 0;
    descriptor.dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
    descriptor.buffer = buffer;
    descriptor.next = next;
}

esp_err_t IRAM_ATTR __wrap_esp_cam_ctlr_dvp_dma_start(esp_cam_ctlr_dvp_dma_t* dma, uint8_t* buffer, size_t size) {
    if (size > dma->size) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t count = 0;
    for (size_t offset = 0; offset < size; offset += DESCRIPTOR_BUFFER_SIZE) {
        const size_t remaining = size - offset;
        const size_t length = remaining < DESCRIPTOR_BUFFER_SIZE ? remaining : DESCRIPTOR_BUFFER_SIZE;
        set_descriptor(dma->desc[count], buffer + offset, length, &dma->desc[count + 1]);
        count++;
    }
    set_descriptor(dma->desc[count], tail, TAIL_SIZE, nullptr);
    dma->desc_count = count + 1;

    // The descriptors are in external RAM
    esp_err_t error = esp_cache_msync(dma->desc, dma->desc_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    if (error != ESP_OK) {
        return error;
    }
    return gdma_start(dma->dma_chan, reinterpret_cast<intptr_t>(dma->desc));
}

size_t IRAM_ATTR __wrap_esp_cam_ctlr_dvp_dma_get_recv_size(esp_cam_ctlr_dvp_dma_t* dma) {
    const size_t received = __real_esp_cam_ctlr_dvp_dma_get_recv_size(dma);
    const auto* buffer = static_cast<const uint8_t*>(dma->desc[0].buffer);
    for (auto& status : frame_statuses) {
        if (status.buffer == buffer || status.buffer == nullptr) {
            status = { .buffer = buffer, .complete = received == dma->size };
            break;
        }
    }
    return received;
}

}
