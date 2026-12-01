// SPDX-License-Identifier: Apache-2.0
#include <tactility/posix_host.h>

#include <tactility/concurrent/thread.h>
#include <tactility/log.h>

#include "FreeRTOS.h"
#include "task.h"

#include <cassert>
#include <csignal>
#include <pthread.h>
#include <thread>

constexpr auto* TAG = "FreeRTOS";

static PosixHostMainFunction main_function = nullptr;

static void freertos_main_task(void*) {
    LOG_I(TAG, "starting app_main()");
    assert(main_function);
    main_function();
    LOG_I(TAG, "returned from app_main()");
    vTaskDelete(nullptr);
}

static void freertos_main() {
    BaseType_t task_result = xTaskCreate(
        freertos_main_task,
        "main",
        8192,
        nullptr,
        static_cast<UBaseType_t>(THREAD_PRIORITY_NORMAL),
        nullptr
    );

    assert(task_result == pdTRUE);

    // Blocks forever
    vTaskStartScheduler();
}

extern "C" void posix_host_start(PosixHostMainFunction function) {
    // The FreeRTOS POSIX port arms a process-wide SIGALRM timer for its tick and expects every one
    // of its task pthreads to have all signals but SIGINT blocked.
    // (see prvSetupSignalsAndSchedulerPolicy() in FreeRTOS-Kernel's Posix port.c)
    // A signal-generated SIGALRM can land on any thread in the process that doesn't block it.
    // The calling thread stays a plain OS thread (never a FreeRTOS task),
    // so without this it's eligible to catch a tick SIGALRM and freeze inside the scheduler's handler.
    // Block the same set here, before anything else, so it never can.
    sigset_t all_signals_except_sigint;
    sigfillset(&all_signals_except_sigint);
    sigdelset(&all_signals_except_sigint, SIGINT);
    pthread_sigmask(SIG_SETMASK, &all_signals_except_sigint, nullptr);

    log_set_direct_write_for_current_thread();

    // freertos_main() never returns, so this thread is detached rather than joined
    main_function = function;
    std::thread(freertos_main).detach();
}
