/* libnx calls of the deko3d renderer (gow3_dk_sys.cpp) */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint64_t gow3_sys_ticks(void); /* system counter, 19.2 MHz */
uint64_t gow3_sys_ticks_to_ns(uint64_t ticks);
uint64_t gow3_sys_core_mask(void);
void* gow3_sys_window(void); /* nwindowGetDefault() */
/* A libnx thread (stack bytes, priority, core); NULL on failure */
void* gow3_sys_thread_start_mask(void (*entry)(void*), void* arg, size_t stack, int priority, int core, unsigned mask);
void gow3_sys_thread_set_priority(void* thread, int priority);
/* the kernel handle of a thread made by gow3_sys_thread_start*; 0 for NULL */
uint32_t gow3_sys_thread_handle(void* thread);
void* gow3_sys_thread_start(void (*entry)(void*), void* arg, size_t stack, int priority, int core);
void gow3_sys_thread_join(void* thread);
/* CPU data cache written back to memory (armDCacheFlush) */
void gow3_sys_dcache_flush(void* address, size_t size);
void gow3_sys_sleep_ms(int ms);
void gow3_sys_sleep_us(int us);
/* A317: the GPU channel's error (deko3d keeps only "in error"): notification info32/info16/status and the error
 * info's 32 words; bit 1 of the result: notification read, bit 2: error info read */
int gow3_sys_gpu_channel_error(void* channel, uint32_t* info32, uint16_t* info16, uint16_t* status, uint32_t error[32]);

#ifdef __cplusplus
}
#endif
