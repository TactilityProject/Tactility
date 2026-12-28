#include <app/manifest.h>
#include <app/signal.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/time.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <new>
#include <poll.h>
#include <unistd.h>

namespace coreutils::log {

constexpr size_t RING_CAPACITY = 2048;
constexpr size_t CHUNK_SIZE = 512;
constexpr int POLL_INTERVAL_MS = 50;

/** Hands lines from the log drain task to the app's task. It only holds what wasn't printed yet. */
struct Ring {
    Mutex mutex;
    size_t head = 0;
    size_t count = 0;
    /** Lines that were dropped, also when the callback couldn't get the mutex */
    std::atomic<size_t> dropped { 0 };
    char data[RING_CAPACITY];
};

static volatile sig_atomic_t stopRequested = 0;

static void onSignal(int) {
    stopRequested = 1;
}

/** Never waits, so logging isn't held up. Whole lines only: a line that doesn't fit, or arrives while the ring is busy, is dropped and counted. */
static void onLogLine(const char* line, size_t length, void* context) {
    auto* ring = static_cast<Ring*>(context);
    if (!mutex_try_lock(&ring->mutex, 0)) {
        ring->dropped++;
        return;
    }
    if (length > RING_CAPACITY - ring->count) {
        ring->dropped++;
    } else {
        size_t tail = (ring->head + ring->count) % RING_CAPACITY;
        for (size_t i = 0; i < length; i++) {
            ring->data[(tail + i) % RING_CAPACITY] = line[i];
        }
        ring->count += length;
    }
    mutex_unlock(&ring->mutex);
}

/** Writes at most one ring's worth, so the main loop keeps checking for input while logging is busy */
static void drain(Ring* ring) {
    char chunk[CHUNK_SIZE];
    size_t written = 0;
    while (written < RING_CAPACITY) {
        size_t length = 0;
        mutex_lock(&ring->mutex);
        length = ring->count < sizeof(chunk) ? ring->count : sizeof(chunk);
        for (size_t i = 0; i < length; i++) {
            chunk[i] = ring->data[(ring->head + i) % RING_CAPACITY];
        }
        ring->head = (ring->head + length) % RING_CAPACITY;
        ring->count -= length;
        mutex_unlock(&ring->mutex);

        const size_t dropped = ring->dropped.exchange(0);

        if (dropped > 0) {
            printf("[%zu log lines dropped]\n", dropped);
        }
        if (length == 0) {
            break;
        }
        if (fwrite(chunk, 1, length, stdout) != length) {
            // stdout is gone (the session that read it closed): nobody reads the log any more
            stopRequested = 1;
            return;
        }
        written += length;
    }
    fflush(stdout);
}

/**
 * Returns true when any key was typed or stdin is gone (closed, hung up, or no longer valid after the shell that
 * started this went away). Waits up to POLL_INTERVAL_MS otherwise, also when poll() returns early without an answer:
 * the main loop must never spin, or this task starves the idle task (task watchdog).
 */
static bool waitForInput() {
    pollfd descriptor = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    const size_t start = get_millis();
    const int result = poll(&descriptor, 1, POLL_INTERVAL_MS);
    if (result < 0 && errno != EINTR) {
        return true;
    }
    if (result <= 0) {
        const size_t elapsed = get_millis() - start;
        if (elapsed < static_cast<size_t>(POLL_INTERVAL_MS)) {
            usleep(static_cast<useconds_t>((POLL_INTERVAL_MS - elapsed) * 1000));
        }
        return false;
    }
    if (descriptor.revents & (POLLHUP | POLLERR | POLLNVAL)) {
        return true;
    }
    char input[16];
    // 0 (end of file) or an error: stdin is gone
    read(STDIN_FILENO, input, sizeof(input));
    return true;
}

static int32_t main(int, char*[]) {
    MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* ring = static_cast<Ring*>(memory_alloc_with_policy(sizeof(Ring), &policy));
    if (ring == nullptr) {
        fprintf(stderr, "log: out of memory\n");
        return 1;
    }
    new (ring) Ring();
    mutex_construct(&ring->mutex);

    stopRequested = 0;
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGHUP, onSignal);

    if (!log_subscribe(onLogLine, ring)) {
        fprintf(stderr, "log: too many log listeners\n");
        mutex_destruct(&ring->mutex);
        memory_free(ring);
        return 1;
    }

    while (!stopRequested) {
        if (waitForInput()) {
            break;
        }
        // On ESP32, the C library functions only deliver signals to loaded apps
        app_signal_deliver_pending();
        drain(ring);
    }

    log_unsubscribe(onLogLine, ring);
    mutex_destruct(&ring->mutex);
    memory_free(ring);
    return 0;
}

extern const ::AppManifest manifest = {
    .id = "log",
    .name = "log",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    .stack = { .depth = 4096, .desired_memory_capability = 0 },
};

} // namespace coreutils::log
