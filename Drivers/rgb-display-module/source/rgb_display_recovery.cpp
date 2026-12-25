// SPDX-License-Identifier: Apache-2.0
#include "rgb_display_recovery.h"

#if RGB_DISPLAY_HAS_RECOVERY

#include <tactility/log.h>

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_intr_alloc.h>
#include <esp_lcd_panel_ops.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <hal/axi_dma_ll.h>
#include <hal/axi_icm_ll.h>
#include <hal/gdma_channel.h>
#include <hal/gdma_ll.h>
#include <hal/lcd_ll.h>
#include <soc/icm_sys_axi_ic_struct.h>
#include <soc/interrupts.h>
#include <soc/reg_base.h>
#include <soc/spi_mem_s_struct.h>

#include <atomic>
#include <cstdlib>
#include <inttypes.h>
#include <new>

#define TAG "RgbDisplay"

// A shared interrupt needs the same flags as the one of the panel
#if CONFIG_LCD_RGB_ISR_IRAM_SAFE
#define INTERRUPT_FLAGS (ESP_INTR_FLAG_SHARED | ESP_INTR_FLAG_LOWMED | ESP_INTR_FLAG_IRAM)
#else
#define INTERRUPT_FLAGS (ESP_INTR_FLAG_SHARED | ESP_INTR_FLAG_LOWMED)
#endif

struct RgbDisplayRecovery {
    esp_lcd_panel_handle_t panel;
    RgbDisplayRecoveredFn on_recovered;
    void* context;
    intr_handle_t interrupt;
    esp_timer_handle_t timer;
    std::atomic<bool> underrun;
    // Held during a restart and while a frame buffer is submitted
    SemaphoreHandle_t mutex;
};

static void IRAM_ATTR on_underrun(void* arg) {
    // The panel's handler logs every underrun. Under load that takes long enough to trigger the interrupt watchdog,
    // so this interrupt stays off until the restart.
    auto* lcd = LCD_LL_GET_HW(0);
    lcd->lc_dma_int_ena.val = lcd->lc_dma_int_ena.val & ~LCD_LL_EVENT_UNDERRUN;
    static_cast<RgbDisplayRecovery*>(arg)->underrun = true;
}

// An AXI DMA channel ignores a reset while a burst is in flight, which would leave old pixels at the start of the frame.
// This is the fix of ESP-IDF commit 14895d6d61a4.
static void reset_dma_channel() {
    auto* dma = AXI_DMA_LL_GET_HW(0);
    for (uint32_t channel = 0; channel < GDMA_LL_AXI_PAIRS_PER_GROUP; channel++) {
        if (dma->out[channel].conf.out_peri_sel.peri_out_sel_chn == SOC_GDMA_TRIG_PERIPH_LCD0) {
            axi_dma_ll_tx_abort(dma, channel, true);
            while (!axi_dma_ll_tx_is_reset_avail(dma, channel)) {
            }
            axi_dma_ll_tx_reset_channel(dma, channel);
            axi_dma_ll_tx_abort(dma, channel, false);
        }
    }
}

static void restart(void* arg) {
    auto* recovery = static_cast<RgbDisplayRecovery*>(arg);
    if (xSemaphoreTake(recovery->mutex, 0) != pdTRUE) {
        recovery->underrun = true; // Retries at the next VSYNC
        return;
    }
    reset_dma_channel();
    // Without DMA the panel underruns until it stops
    auto* lcd = LCD_LL_GET_HW(0);
    lcd_ll_stop(lcd);
    lcd_ll_clear_interrupt_status(lcd, LCD_LL_EVENT_UNDERRUN);
    recovery->underrun = false;
    // Enables the underrun interrupt and restarts the transmission at the first pixel of the current frame buffer
    if (esp_lcd_panel_init(recovery->panel) != ESP_OK) {
        LOG_E(TAG, "Failed to restart after an underrun");
    }
    recovery->on_recovered(recovery->context);
    xSemaphoreGive(recovery->mutex);
}

// Prioritize RGB LCD reads across AXI-GDMA, AXI_IC, and the PSRAM controller (SPIMEM2).
static void configure_psram_qos_for_rgb() {
    auto* dma = AXI_DMA_LL_GET_HW(0);
    for (uint32_t channel = 0; channel < GDMA_LL_AXI_PAIRS_PER_GROUP; channel++) {
        if (dma->out[channel].conf.out_peri_sel.peri_out_sel_chn == SOC_GDMA_TRIG_PERIPH_LCD0) {
            axi_dma_ll_tx_set_priority(dma, channel, GDMA_LL_CHANNEL_MAX_PRIORITY);
        }
    }

    axi_icm_ll_set_gdma_qos_arbiter_prio(0, 15);
    axi_icm_ll_set_cache_qos_arbiter_prio(0, 0);
    axi_icm_ll_set_cpu_qos_arbiter_prio(0, 0);
    axi_icm_ll_set_dma2d_qos_arbiter_prio(0, 0);
    axi_icm_ll_set_gmac_qos_arbiter_prio(0, 0);
    axi_icm_ll_set_sdmmc_qos_arbiter_prio(0, 0);

    // Master indices: 0=CPU, 1=Cache, 2=DMA2D, 3=AXI-GDMA (LCD), 4=GMAC, 5=SDMMC
    auto* axi_ic = reinterpret_cast<axi_ic_dev_t*>(DR_REG_AXI_IC_BASE);
    axi_ic->clk_en.reg_clk_en = 1;

    axi_ic->ar_qos_value_0.reg_ar_qos_value_0 = 0;
    axi_ic->aw_qos_value_0.reg_aw_qos_value_0 = 0;
    axi_ic->ar_qos_sel_0.reg_ar_qos_sel_0 = 1;
    axi_ic->aw_qos_sel_0.reg_aw_qos_sel_0 = 1;

    axi_ic->ar_qos_value_1.reg_ar_qos_value_1 = 0;
    axi_ic->aw_qos_value_1.reg_aw_qos_value_1 = 0;
    axi_ic->ar_qos_sel_1.reg_ar_qos_sel_1 = 1;
    axi_ic->aw_qos_sel_1.reg_aw_qos_sel_1 = 1;

    axi_ic->ar_qos_value_2.reg_ar_qos_value_2 = 0;
    axi_ic->aw_qos_value_2.reg_aw_qos_value_2 = 0;
    axi_ic->ar_qos_sel_2.reg_ar_qos_sel_2 = 1;
    axi_ic->aw_qos_sel_2.reg_aw_qos_sel_2 = 1;

    axi_ic->ar_qos_value_3.reg_ar_qos_value_3 = 15;
    axi_ic->aw_qos_value_3.reg_aw_qos_value_3 = 0;
    axi_ic->ar_qos_sel_3.reg_ar_qos_sel_3 = 1;
    axi_ic->aw_qos_sel_3.reg_aw_qos_sel_3 = 1;

    axi_ic->ar_qos_value_4.reg_ar_qos_value_4 = 0;
    axi_ic->aw_qos_value_4.reg_aw_qos_value_4 = 0;
    axi_ic->ar_qos_sel_4.reg_ar_qos_sel_4 = 1;
    axi_ic->aw_qos_sel_4.reg_aw_qos_sel_4 = 1;

    axi_ic->ar_qos_value_5.reg_ar_qos_value_5 = 0;
    axi_ic->aw_qos_value_5.reg_aw_qos_value_5 = 0;
    axi_ic->ar_qos_sel_5.reg_ar_qos_sel_5 = 1;
    axi_ic->aw_qos_sel_5.reg_aw_qos_sel_5 = 1;

    // Keep slave outstanding queues shallow so pending requests stay in front of the QoS arbiter
    axi_ic->max_ost_aw_s_0.reg_max_ost_aw_s_0 = 2;
    axi_ic->max_ost_aw_s_1.reg_max_ost_aw_s_1 = 2;
    axi_ic->max_ost_aw_s_2.reg_max_ost_aw_s_2 = 2;
    axi_ic->max_ost_ar_s_0.reg_max_ost_ar_s_0 = 4;
    axi_ic->max_ost_ar_s_1.reg_max_ost_ar_s_1 = 4;
    axi_ic->max_ost_ar_s_2.reg_max_ost_ar_s_2 = 4;

    // Prioritize AXI reads (req0) over AXI writes (req1) inside the PSRAM controller
    SPIMEM2.mem_cache_fctrl.mem_arb_req0_pri = 1;
    SPIMEM2.mem_cache_fctrl.mem_arb_req1_pri = 0;
    SPIMEM2.mem_cache_fctrl.mem_arb_wei_en = 1;
    SPIMEM2.mem_cache_fctrl.mem_arb_req0_wei = 15;
    SPIMEM2.mem_cache_fctrl.mem_arb_req1_wei = 0;

    LOG_I(TAG, "PSRAM QoS configured for RGB LCD (ost_aw=%u, ost_ar=%u, lcd_qos=%u, spimem_fctrl=0x%" PRIx32 ")",
          (unsigned)axi_ic->max_ost_aw_s_0.reg_max_ost_aw_s_0,
          (unsigned)axi_ic->max_ost_ar_s_0.reg_max_ost_ar_s_0,
          (unsigned)axi_ic->ar_qos_value_3.reg_ar_qos_value_3,
          SPIMEM2.mem_cache_fctrl.val);
}

RgbDisplayRecovery* rgb_display_recovery_create(esp_lcd_panel_handle_t panel, RgbDisplayRecoveredFn on_recovered, void* context) {
    void* memory = heap_caps_malloc(sizeof(RgbDisplayRecovery), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
        return nullptr;
    }
    auto* recovery = new (memory) RgbDisplayRecovery {
        .panel = panel,
        .on_recovered = on_recovered,
        .context = context,
        .interrupt = nullptr,
        .timer = nullptr,
        .underrun = false,
        .mutex = xSemaphoreCreateMutex()
    };
    if (recovery->mutex == nullptr) {
        heap_caps_free(memory);
        return nullptr;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = restart,
        .arg = recovery,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "rgb_recovery",
        .skip_unhandled_events = true
    };
    if (esp_timer_create(&timer_args, &recovery->timer) != ESP_OK) {
        vSemaphoreDelete(recovery->mutex);
        heap_caps_free(memory);
        return nullptr;
    }

    // Handlers of a shared interrupt run in the reverse order of their registration,
    // so this one runs before the handler of the panel clears the status.
    auto status_register = reinterpret_cast<uint32_t>(lcd_ll_get_interrupt_status_reg(LCD_LL_GET_HW(0)));
    if (esp_intr_alloc_intrstatus(ETS_LCD_CAM_INTR_SOURCE, INTERRUPT_FLAGS, status_register, LCD_LL_EVENT_UNDERRUN, on_underrun, recovery, &recovery->interrupt) != ESP_OK) {
        esp_timer_delete(recovery->timer);
        vSemaphoreDelete(recovery->mutex);
        heap_caps_free(memory);
        return nullptr;
    }

    configure_psram_qos_for_rgb();

    return recovery;
}

void rgb_display_recovery_destroy(RgbDisplayRecovery* recovery) {
    esp_intr_free(recovery->interrupt);
    recovery->underrun = false;
    esp_timer_stop_blocking(recovery->timer, portMAX_DELAY); // Fails when it isn't running
    esp_timer_delete(recovery->timer);
    vSemaphoreDelete(recovery->mutex);
    heap_caps_free(recovery);
}

void rgb_display_recovery_lock(RgbDisplayRecovery* recovery) {
    xSemaphoreTake(recovery->mutex, portMAX_DELAY);
}

void rgb_display_recovery_unlock(RgbDisplayRecovery* recovery) {
    xSemaphoreGive(recovery->mutex);
}

void IRAM_ATTR rgb_display_recovery_on_vsync(RgbDisplayRecovery* recovery) {
    if (recovery->underrun.exchange(false)) {
        esp_timer_start_once(recovery->timer, 0); // Fails when a restart is already pending
    }
}

#endif
