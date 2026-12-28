#if defined(ESP_PLATFORM)
#include <sdkconfig.h>
#endif

#if defined(ESP_PLATFORM)

#include <Tactility/PanicHandler.h>

#include <app_esp32/code_regions.h>

#include <esp_attr.h>
#include <esp_memory_utils.h>
#include <esp_private/cache_utils.h>
#include <esp_private/panic_internal.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
#include <esp_cpu.h>
#include <esp_cpu_utils.h>
#include <esp_debug_helpers.h>
#include <freertos/freertos_debug.h>
#include <xtensa/corebits.h>
#include <xtensa/xtruntime.h>
#elif defined(CONFIG_IDF_TARGET_ARCH_RISCV)
#include <riscv/rvruntime-frames.h>

// The walker below reads s0 as a frame pointer. GCC only guarantees this with
// -fno-omit-frame-pointer (set project-wide, excluding the bootloader, in the top-level
// CMakeLists.txt).
#endif

#if defined(CONFIG_IDF_TARGET_ESP32S31)
#include <soc/cache_struct.h>
#endif

#include <cstring>

extern "C" {

/**
 * This static variable survives a crash reboot.
 * It is reset by the Boot app.
 */
static RTC_NOINIT_ATTR CrashData crashData;

constexpr uint32_t EARLY_CRASH_MAGIC = 0x5afe0b00;
constexpr int64_t EARLY_CRASH_UPTIME_US = 60 * 1000 * 1000;

/** Survives a crash reboot, to detect boot loops */
struct EarlyCrashRecord {
    uint32_t magic;
    uint32_t count;
};

static RTC_NOINIT_ATTR EarlyCrashRecord earlyCrashRecord;

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA) && CONFIG_FREERTOS_WATCHPOINT_END_OF_STACK
/** FreeRTOS puts the watchpoint at the end of the stack of the running task in watchpoint 1, which sets bit 8 of DEBUGCAUSE */
static bool isStackWatchpoint() {
    uint32_t debug_cause;
    asm volatile("rsr.debugcause %0" : "=r"(debug_cause));
    return (debug_cause & DEBUGCAUSE_DBREAK_MASK) != 0 && (debug_cause & (1 << 8)) != 0;
}
#endif

#if defined(CONFIG_IDF_TARGET_ESP32S31)
/**
 * A cache error is reported by an interrupt on core 0, so the exception frame doesn't hold the access that failed.
 * @return the address that the cache refused, or 0 when there was no cache error
 */
static uint32_t getCacheErrorAddress() {
    const cache_l1_cache_acs_fail_int_st_reg_t status = { .val = CACHE.l1_cache_acs_fail_int_st.val };
    if (status.l1_icache1_fail_int_st) {
        return CACHE.l1_icache1_acs_fail_addr.val;
    }
    if (status.l1_icache0_fail_int_st) {
        return CACHE.l1_icache0_acs_fail_addr.val;
    }
    if (status.l1_dcache_fail_int_st) {
        return CACHE.l1_dcache_acs_fail_addr.val;
    }
    return 0;
}
#endif

static void recordTaskName(int core) {
    crashData.taskName[0] = '\0';
    TaskHandle_t task = xTaskGetCurrentTaskHandleForCore(core);
    const char* name = task != nullptr ? pcTaskGetName(task) : nullptr;
    if (name != nullptr) {
        strncpy(crashData.taskName, name, sizeof(crashData.taskName) - 1);
        crashData.taskName[sizeof(crashData.taskName) - 1] = '\0';
    }
}

static bool findCulprit(uint32_t pc) {
    uintptr_t offset = 0;
    if (!app_esp32_find_code_region(pc, crashData.culprit, sizeof(crashData.culprit), &offset)) {
        return false;
    }
    crashData.culpritOffset = offset;
    return true;
}

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
/**
 * Finds the outermost frame of an app task that is in an app binary, for a stack that can't be walked, e.g. after an overflow.
 * Other tasks can have old return addresses of an app on their stack.
 */
static void recordCulpritFromStack(int core) {
    TaskHandle_t task = xTaskGetCurrentTaskHandleForCore(core);
    TaskSnapshot_t snapshot;
    // The stack can be in external RAM, which needs the cache
    if (strncmp(crashData.taskName, "app_", 4) != 0 || !spi_flash_cache_enabled() || vTaskGetSnapshot(task, &snapshot) != pdTRUE) {
        return;
    }
    const auto start = reinterpret_cast<uintptr_t>(pxTaskGetStackStart(task));
    for (uintptr_t address = reinterpret_cast<uintptr_t>(snapshot.pxEndOfStack) & ~3U; address >= start; address -= 4) {
        const uint32_t value = *reinterpret_cast<const uint32_t*>(address);
        // The top bits of a return address hold the window increment of the call, which is 2 for call8
        if ((value >> 30) == 2 && findCulprit(esp_cpu_process_stack_pc(value))) {
            return;
        }
    }
}
#endif

/** Finds the innermost frame of the crashed code that is in an app or kernel module binary */
static void recordCulprit(const panic_info_t* panicInfo) {
    crashData.culprit[0] = '\0';
    crashData.culpritOffset = 0;
#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
    // Walks from the exception frame, as the recorded callstack starts in this handler
    const auto* exc_frame = static_cast<const XtExcFrame*>(panicInfo->frame);
    if (exc_frame == nullptr) {
        return;
    }
    esp_backtrace_frame_t frame = {
        .pc = static_cast<uint32_t>(exc_frame->pc),
        .sp = static_cast<uint32_t>(exc_frame->a1),
        .next_pc = static_cast<uint32_t>(exc_frame->a0),
        .exc_frame = exc_frame
    };
    if (findCulprit(esp_cpu_process_stack_pc(frame.pc)) || !esp_stack_ptr_is_sane(frame.sp)) {
        return;
    }
    for (int i = 0; i < CRASH_DATA_CALLSTACK_LIMIT && frame.next_pc != 0; i++) {
        if (!esp_backtrace_get_next_frame(&frame) || !esp_stack_ptr_is_sane(frame.sp)) {
            return;
        }
        if (findCulprit(esp_cpu_process_stack_pc(frame.pc))) {
            return;
        }
    }
#else
    (void)panicInfo;
    for (uint8_t i = 0; i < crashData.callstackLength; i++) {
        if (findCulprit(crashData.callstack[i].pc)) {
            return;
        }
    }
#endif
}

static void recordEarlyCrash() {
    if (earlyCrashRecord.magic != EARLY_CRASH_MAGIC) {
        earlyCrashRecord.magic = EARLY_CRASH_MAGIC;
        earlyCrashRecord.count = 0;
    }
    if (esp_timer_get_time() < EARLY_CRASH_UPTIME_US) {
        earlyCrashRecord.count++;
    } else {
        earlyCrashRecord.count = 0;
    }
}

void __real_esp_panic_handler(void* info);

void __wrap_esp_panic_handler(void* info) {

    const auto* panic_info = static_cast<const panic_info_t*>(info);
    const char* reason = panic_info->reason;

    switch (panic_info->exception) {
        // Watchdag timer issues are not consider real crashes: they trigger relatively often
        // and could cause a previous real crash to be overwritten by a watchdog timer warning during reboot.
        case PANIC_EXCEPTION_IWDT:
        case PANIC_EXCEPTION_TWDT:
            // A crash that the Boot app didn't show yet is kept
            if (!isRtcCrashDataValid()) {
                crashData.cause = panic_info->exception == PANIC_EXCEPTION_IWDT ? CrashCause::WatchdogInterrupt : CrashCause::WatchdogTask;
            }
            recordEarlyCrash();
            // Prints the callstack and restarts
            __real_esp_panic_handler(info);
            return;
        case PANIC_EXCEPTION_DEBUG:
            crashData.cause = CrashCause::Debug;
#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA) && CONFIG_FREERTOS_WATCHPOINT_END_OF_STACK
            if (isStackWatchpoint()) {
                crashData.cause = CrashCause::Fault;
                reason = "Stack overflow";
            }
#endif
            break;
        // We only care about 'real' crashes:
        case PANIC_EXCEPTION_ABORT: crashData.cause = CrashCause::Abort; break;
        case PANIC_EXCEPTION_FAULT:
        default: crashData.cause = CrashCause::Fault; break;
    }

    crashData.callstackLength = 0;
    crashData.callstackCorrupted = false;
    crashData.faultAddress = reinterpret_cast<uint32_t>(panic_info->addr);
#if defined(CONFIG_IDF_TARGET_ESP32S31)
    const uint32_t cache_error_address = getCacheErrorAddress();
    if (cache_error_address != 0) {
        crashData.faultAddress = cache_error_address;
    }
#endif

    // g_panic_abort_details carries the actual assert()/abort() message when present; panic_info->reason
    // is ESP-IDF's generic description otherwise (e.g. "IllegalInstruction").
    // On RISC-V an abort()/assert() surfaces as an illegal-instruction *fault* (not
    // PANIC_EXCEPTION_ABORT), so also prefer the recorded abort details for faults.
    if (g_panic_abort && g_panic_abort_details != nullptr && g_panic_abort_details[0] != '\0') {
        reason = g_panic_abort_details;
    }
    crashData.reason[0] = '\0';
    if (reason != nullptr) {
        strncpy(crashData.reason, reason, sizeof(crashData.reason) - 1);
        crashData.reason[sizeof(crashData.reason) - 1] = '\0';
    }

#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
    // Xtensa's register-windowing hardware lets ESP-IDF walk the stack via
    // esp_backtrace_get_start()/esp_backtrace_get_next_frame().
    esp_backtrace_frame_t frame = {
        .pc = 0,
        .sp = 0,
        .next_pc = 0,
        .exc_frame = nullptr
    };

    esp_backtrace_get_start(&frame.pc, &frame.sp, &frame.next_pc);
    crashData.callstack[0].pc = frame.pc;
#if CRASH_DATA_INCLUDES_SP
    crashData.callstack[0].sp = frame.sp;
#endif
    crashData.callstackLength++;

    uint32_t processed_pc = esp_cpu_process_stack_pc(frame.pc);
    bool pc_is_valid = esp_ptr_executable((void *)processed_pc);

    /* Ignore the first corrupted PC in case of InstrFetchProhibited on Xtensa */
    if (frame.exc_frame && ((XtExcFrame *)frame.exc_frame)->exccause == EXCCAUSE_INSTR_PROHIBITED) {
        pc_is_valid = true;
    }

    crashData.callstackCorrupted = !(esp_stack_ptr_is_sane(frame.sp) && pc_is_valid);

    while (
        frame.next_pc != 0 &&
        !crashData.callstackCorrupted
        && crashData.callstackLength < CRASH_DATA_CALLSTACK_LIMIT
    ) {
        if (esp_backtrace_get_next_frame(&frame)) {
            // Validate the current frame
            uint32_t processed_frame_pc = esp_cpu_process_stack_pc(frame.pc);
            bool frame_pc_is_valid = esp_ptr_executable((void *)processed_frame_pc);

            if (!esp_stack_ptr_is_sane(frame.sp) || !frame_pc_is_valid) {
                crashData.callstackCorrupted = true;
                break;
            }
            crashData.callstack[crashData.callstackLength].pc = frame.pc;
#if CRASH_DATA_INCLUDES_SP
            crashData.callstack[crashData.callstackLength].sp = frame.sp;
#endif
            crashData.callstackLength++;
        } else {
            crashData.callstackCorrupted = true;
            break;
        }
    }
#elif defined(CONFIG_IDF_TARGET_ARCH_RISCV)
    // RISC-V has no register-windowing hardware, so the stack has to be walked by hand via the
    // frame-pointer (s0) chain. Algorithm ported from esp-rs/esp-hal's esp-backtrace crate
    // (Apache-2.0): https://github.com/esp-rs/esp-hal/blob/main/esp-backtrace/src/riscv.rs
    //
    // s0 for a frame points just past that frame's saved {ra, s0} pair: the caller's return
    // address is at fp-4, the caller's own frame pointer at fp-8.
    const auto* exc_frame = static_cast<const RvExcFrame*>(panic_info->frame);

    // mepc is the exact faulting instruction, not a return address, so it's used directly rather
    // than read from the stack like the rest of the walk.
    crashData.callstack[0].pc = exc_frame->mepc;
#if CRASH_DATA_INCLUDES_SP
    crashData.callstack[0].sp = exc_frame->sp;
#endif
    crashData.callstackLength++;

    uint32_t fp = exc_frame->s0;

    crashData.callstackCorrupted = !(esp_stack_ptr_is_sane(exc_frame->sp) && esp_ptr_executable(reinterpret_cast<void*>(exc_frame->mepc)));

    while (
        !crashData.callstackCorrupted
        && crashData.callstackLength < CRASH_DATA_CALLSTACK_LIMIT
    ) {
        // esp_stack_ptr_is_sane() also requires 16-byte alignment, a property of sp at call
        // boundaries but not of a frame pointer (fp only needs word alignment). esp_ptr_in_dram()
        // is the same range check without that assumption.
        //
        // Checked against fp-8, not just fp: the record about to be read is [fp-8, fp), and an fp
        // near the very start of the DRAM range can itself pass esp_ptr_in_dram() while fp-8
        // underflows below it, so validate the whole record before dereferencing any of it.
        //
        // Every task's root frame is vPortTaskWrapper() (FreeRTOS-Kernel/portable/riscv/port.c),
        // which marks itself `.cfi_undefined ra`: no valid frame exists below it, so an invalid fp
        // here is the expected end of the walk once at least one real frame has been captured, not
        // corruption. An invalid fp on the very first iteration is a real problem.
        if (!esp_ptr_in_dram(reinterpret_cast<void*>(fp - 8)) || !esp_ptr_in_dram(reinterpret_cast<void*>(fp)) || (fp & 0x3) != 0) {
            crashData.callstackCorrupted = (crashData.callstackLength <= 1);
            break;
        }

        uint32_t ra = *reinterpret_cast<const uint32_t*>(fp - 4);
        uint32_t prev_fp = *reinterpret_cast<const uint32_t*>(fp - 8);

        // A zero return address marks the outermost frame (startup code zero-initialises it).
        if (ra == 0) {
            break;
        }

        if (!esp_ptr_executable(reinterpret_cast<void*>(ra))) {
            crashData.callstackCorrupted = (crashData.callstackLength <= 1);
            break;
        }

        crashData.callstack[crashData.callstackLength].pc = ra;
#if CRASH_DATA_INCLUDES_SP
        crashData.callstack[crashData.callstackLength].sp = fp;
#endif
        crashData.callstackLength++;

        fp = prev_fp;
    }
#endif // CONFIG_IDF_TARGET_ARCH_XTENSA / CONFIG_IDF_TARGET_ARCH_RISCV

    // TODO: Handle corrupted logic

    recordTaskName(panic_info->core);
    recordCulprit(panic_info);
#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
    if (crashData.culprit[0] == '\0') {
        recordCulpritFromStack(panic_info->core);
    }
#endif
    recordEarlyCrash();

    __real_esp_panic_handler(info);
}

} // extern "C"

/** After a full power cycle (e.g. the board's power controller cutting the rails) the RTC no-init area holds random bytes */
static bool isTerminatedPrintableString(const char* text, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        const auto character = static_cast<unsigned char>(text[i]);
        if (character == '\0') {
            return true;
        }
        if (character < 0x20 && character != '\t' && character != '\n') {
            return false;
        }
    }
    // No terminator within the buffer, so the panic handler never wrote this value.
    return false;
}

bool isRtcCrashDataValid() {
    const auto cause = static_cast<uint8_t>(crashData.cause);
    // The wrapper records watchdog exceptions without a reason or callstack,
    // so those records aren't reportable crashes.
    if (cause != static_cast<uint8_t>(CrashCause::Abort) &&
        cause != static_cast<uint8_t>(CrashCause::Fault) &&
        cause != static_cast<uint8_t>(CrashCause::Debug)) {
        return false;
    }
    if (crashData.callstackLength > CRASH_DATA_CALLSTACK_LIMIT) {
        return false;
    }

    return isTerminatedPrintableString(crashData.reason, sizeof(crashData.reason)) &&
        isTerminatedPrintableString(crashData.taskName, sizeof(crashData.taskName)) &&
        isTerminatedPrintableString(crashData.culprit, sizeof(crashData.culprit));
}

void resetRtcCrashData() {
    crashData.cause = CrashCause::Unknown;
    crashData.faultAddress = 0;
    crashData.callstackLength = 0;
    crashData.callstackCorrupted = false;
    crashData.reason[0] = '\0';
    crashData.taskName[0] = '\0';
    crashData.culprit[0] = '\0';
    crashData.culpritOffset = 0;
}

const CrashData& getRtcCrashData() { return crashData; }

uint32_t getRtcEarlyCrashCount() {
    return earlyCrashRecord.magic == EARLY_CRASH_MAGIC ? earlyCrashRecord.count : 0;
}

void resetRtcEarlyCrashCount() {
    earlyCrashRecord.magic = 0;
    earlyCrashRecord.count = 0;
}

#endif
