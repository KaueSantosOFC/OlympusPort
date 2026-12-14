// gow3 (Switch): the libnx calls of the deko3d renderer. Kept apart because <switch.h> and
// shadPS4's common/types.h both define u128 (gow3_render_dk.cpp includes the latter).
#include <switch.h>
#include "gow3_dk_sys.h"

extern "C" {

uint64_t gow3_sys_ticks(void) {
    return armGetSystemTick();
}

uint64_t gow3_sys_ticks_to_ns(uint64_t ticks) {
    return armTicksToNs(ticks);
}

/* the cores the renderer's threads may use: the process's, without core 3 when sdmc:/switch/gow3/sem_nucleo3 keeps it
 * free (four_core.c, A181) */
extern "C" uint64_t four_core_mask(void);
extern "C" int four_core_background(int core);
uint64_t gow3_sys_core_mask(void) {
    return four_core_background(-1) == 3 ? four_core_mask() : (four_core_mask() & 0x7);
}

void* gow3_sys_window(void) {
    return nwindowGetDefault();
}

void* gow3_sys_thread_start(void (*entry)(void*), void* arg, size_t stack, int priority, int core) {
    Thread* t = new Thread;
    if (R_FAILED(threadCreate(t, entry, arg, nullptr, stack, priority, core)) || R_FAILED(threadStart(t))) {
        delete t;
        return nullptr;
    }
    return t;
}

/* As gow3_sys_thread_start, allowed on the cores of `mask` (the kernel moves it to an idle one) */
void* gow3_sys_thread_start_mask(void (*entry)(void*), void* arg, size_t stack, int priority, int core, unsigned mask) {
    Thread* t = new Thread;
    if (R_FAILED(threadCreate(t, entry, arg, nullptr, stack, priority, core))) {
        delete t;
        return nullptr;
    }
    svcSetThreadCoreMask(t->handle, core, mask);
    if (R_FAILED(threadStart(t))) {
        threadClose(t);
        delete t;
        return nullptr;
    }
    return t;
}

uint32_t gow3_sys_thread_handle(void* thread) {
    return thread ? static_cast<Thread*>(thread)->handle : 0;
}

void gow3_sys_thread_set_priority(void* thread, int priority) {
    if (thread) svcSetThreadPriority(static_cast<Thread*>(thread)->handle, priority);
}

void gow3_sys_thread_join(void* thread) {
    if (!thread) return;
    Thread* t = static_cast<Thread*>(thread);
    threadWaitForExit(t);
    threadClose(t);
    delete t;
}

} // extern "C"

extern "C" void gow3_sys_dcache_flush(void* address, size_t size) { armDCacheFlush(address, size); }

extern "C" void gow3_sys_sleep_us(int us) { svcSleepThread((int64_t)us * 1000); }
void gow3_sys_sleep_ms(int ms) {
    svcSleepThread(int64_t(ms) * 1000000);
}

/* The libnx Thread of the caller (TLS, no SVC): which thread runs shared renderer code */
extern "C" void* gow3_sys_thread_self(void) { return threadGetSelf(); }

/* the calling thread moved to one core (A205: the console pre-loading's UAM thread on core 1) */
extern "C" void gow3_sys_pin_current_thread(int core) {
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
}

/* A317 (issue #2): the GPU channel's error. deko3d's release library reads it in Queue::checkError and keeps only "in
 * error" (the debug one prints it); `channel` is the NvGpuChannel inside the DkQueue. The notification's info32, info16
 * and status, and the error info's 32 words (type, then info[31]); bit 1 of the result: the notification was read, bit
 * 2: the error info was */
extern "C" int gow3_sys_gpu_channel_error(void* channel, uint32_t* info32, uint16_t* info16, uint16_t* status, uint32_t error[32]) {
    static_assert(sizeof(NvError) == 32 * sizeof(uint32_t), "NvError");
    NvGpuChannel* c = static_cast<NvGpuChannel*>(channel);
    int got = 0;
    NvNotification n = {};
    if (R_SUCCEEDED(nvGpuChannelGetErrorNotification(c, &n))) {
        *info32 = n.info32, *info16 = n.info16, *status = n.status;
        got |= 1;
    }
    NvError e = {};
    if (R_SUCCEEDED(nvGpuChannelGetErrorInfo(c, &e))) {
        __builtin_memcpy(error, &e, sizeof(e));
        got |= 2;
    }
    return got;
}
