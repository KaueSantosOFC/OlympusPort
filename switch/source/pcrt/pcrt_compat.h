/* Forced include for the PC runtime sources (src/runtime_*.c) built for the Switch: their
 * console output goes to the game log, and a "STOP" no longer terminates the process. */
#ifndef PCRT_COMPAT_H
#define PCRT_COMPAT_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <setjmp.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>

typedef jmp_buf sigjmp_buf;
/* newlib's struct tm has no UTC offset: the console clock is treated as UTC */
#define tm_gmtoff tm_isdst * 0

int pcrt_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int pcrt_puts(const char *s);
void pcrt_exit(int code);

/* libSceVideodec's pictures decoded on core 3 (A221, hle_thread.c) */
void pcrt_video_offload(void (*fn)(void *), void *arg);
#define PCRT_VIDEO_OFFLOAD(fn, arg) pcrt_video_offload(fn, arg)
/* a picture written into the game's buffer: the renderer reloads the textures there (A224) */
void gow3_dk_mark_written(uint64_t address, uint64_t size);
#define PCRT_VIDEO_WRITTEN(ptr, size) gow3_dk_mark_written((uint64_t)(uintptr_t)(ptr), (uint64_t)(size))

#define printf pcrt_printf
#define puts pcrt_puts
#define exit pcrt_exit
#endif
