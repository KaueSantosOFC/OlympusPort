/* The engine log through a memory ring (log 214).
 *
 * g_gow3_log_file is a stdio stream whose writes only copy into a 1 MB ring; a writer thread moves
 * the ring to the SD card file. Writing (and committing) the SD card from the guest threads, which
 * log inside HLE calls with the global lock held, stopped every guest thread for 10-50 ms at a
 * time. A full ring drops what does not fit (counted) instead of waiting. The crash handler drains
 * the ring itself (gow3_log_drain).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include "four_core.h"
#include <string.h>
#include <stdint.h>
#include <switch.h>

#define RING_BYTES (1u << 20)
static char s_ring[RING_BYTES];
static uint64_t s_head, s_tail; /* bytes written / taken, ever */
static Mutex s_ring_lock;
static UEvent s_wake;
static Thread s_writer;
static FILE *s_real;
static volatile uint64_t s_dropped;

static ssize_t ring_write(void *cookie, const char *buf, size_t n) {
    (void)cookie;
    mutexLock(&s_ring_lock);
    const uint64_t used = s_head - s_tail;
    const size_t room = (size_t)(RING_BYTES - used);
    const size_t k = n < room ? n : room;
    const size_t at = (size_t)(s_head & (RING_BYTES - 1));
    const size_t first = k < RING_BYTES - at ? k : RING_BYTES - at;
    memcpy(s_ring + at, buf, first);
    memcpy(s_ring, buf + first, k - first);
    s_head += k;
    if (k < n) s_dropped += n - k;
    const bool wake = s_head - s_tail > RING_BYTES / 8;
    mutexUnlock(&s_ring_lock);
    if (wake) ueventSignal(&s_wake);
    return (ssize_t)n;
}

/* the ring to the file, in chunks taken under the ring lock and written without it */
static void drain(bool commit) {
    static char chunk[64 * 1024];
    for (;;) {
        mutexLock(&s_ring_lock);
        const uint64_t used = s_head - s_tail;
        const size_t k = used < sizeof(chunk) ? (size_t)used : sizeof(chunk);
        const size_t at = (size_t)(s_tail & (RING_BYTES - 1));
        const size_t first = k < RING_BYTES - at ? k : RING_BYTES - at;
        memcpy(chunk, s_ring + at, first);
        memcpy(chunk + first, s_ring, k - first);
        s_tail += k;
        mutexUnlock(&s_ring_lock);
        if (!k) break;
        fwrite(chunk, 1, k, s_real);
    }
    fflush(s_real);
    if (commit) fsdevCommitDevice("sdmc");
}

static void writer_main(void *arg) {
    (void)arg;
    uint64_t last_commit = 0;
    for (;;) {
        waitSingle(waiterForUEvent(&s_wake), 300000000LL); /* 0.3 s, or sooner when 1/8 full */
        const uint64_t now = armGetSystemTick();
        const bool commit = now - last_commit > armGetSystemTickFreq() * 2;
        if (commit) last_commit = now;
        drain(commit);
    }
}

void gow3_log_ring_kick(void) { if (s_real) ueventSignal(&s_wake); }
uint64_t gow3_log_ring_dropped(void) { return s_dropped; }

/* From the crash handler: everything to the file now (skipped if the ring lock is held) */
void gow3_log_drain(void) {
    if (!s_real) return;
    if (!mutexTryLock(&s_ring_lock)) return;
    mutexUnlock(&s_ring_lock);
    drain(true);
}

/* `real` (the SD card file) behind a ring stream; returns `real` itself if anything fails */
FILE *gow3_log_ring_open(FILE *real) {
    if (!real) return real;
    mutexInit(&s_ring_lock);
    ueventCreate(&s_wake, true);
    s_real = real;
    cookie_io_functions_t io = {NULL, ring_write, NULL, NULL};
    FILE *f = fopencookie(NULL, "w", io);
    if (!f) return real;
    setvbuf(f, NULL, _IOFBF, 8192);
    /* core 1 at the GPU thread's priority: it only copies and waits on the SD card */
    if (R_FAILED(threadCreate(&s_writer, writer_main, NULL, NULL, 0x8000, 0x2B, four_core_background(1))) || R_FAILED(threadStart(&s_writer))) {
        fclose(f);
        return real;
    }
    return f;
}
