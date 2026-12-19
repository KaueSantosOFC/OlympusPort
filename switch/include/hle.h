/* NID-based HLE registry for the recompiled game's imports.
 *
 * Import indexes are specific to one eboot build; NIDs ("6UgtwV+0zb4#libkernel") are not. At load
 * time the import name table is matched against every registered NID, and x64_dispatch calls the
 * handler for that import index before the legacy index chain in x64ctx.c.
 */
#ifndef HLE_H
#define HLE_H

#include <stdint.h>
#include <stdbool.h>
#include "x64ctx.h"

/* A handler reads guest arguments from ctx (System V: rdi, rsi, rdx, rcx, r8, r9) and returns rax */
typedef uint64_t (*HleFn)(X64Ctx *ctx);

typedef struct {
    const char *nid; /* "NID#library" exactly as in the import table */
    HleFn fn;
} HleExport;

/* Build the index -> handler table from the image's import names (call before running guest code) */
void hle_registry_init(const char (*names)[128], uint64_t count);
HleFn hle_lookup(uint64_t import_index);

/* Threads (hle_thread.c) */
extern const HleExport g_hle_thread_exports[];
extern const uint64_t g_hle_thread_export_count;

typedef struct {
    uint64_t main_tls_image, main_tls_filesz, main_tls_memsz, main_tls_align;
    struct { uint64_t image, filesz, memsz; } module_tls[8]; /* by TLS module id */
} HleTlsInfo;

/* The calling host thread becomes guest thread "main" running ctx; `hosts` host threads (one per
 * CPU core, the caller included) run guest threads */
void hle_thread_init_main(X64Ctx *ctx, const HleTlsInfo *tls, int hosts);
/* The HLE lock (recursive): everything but recompiled code runs under it */
void hle_lock(void);
void hle_unlock(void);
/* Release it completely around a blocking host call (returns the depth for hle_relock) */
int hle_unlock_all(void);
/* The lock for threads outside the scheduler (GPU thread); not recursive */
void hle_lock_foreign(void);
void hle_unlock_foreign(void);
void hle_relock(int depth);
/* Run a blocking host call (SD card reads) on the IO thread; the calling guest thread waits
 * switched out, its core runs other guest threads meanwhile */
void hle_offload(void (*fn)(void *), void *arg);
/* NID#module of an import (for logs) */
const char *hle_import_name(uint64_t import_index);
/* Sleep that yields the core to other guest threads when called from one */
void hle_sleep_ns(uint64_t ns);
/* Imports that touch no shared state (string, memory and math functions, the allocator) run
 * without the HLE lock */
bool hle_import_is_pure(uint64_t import_index);
/* Preemption point for x64_dispatch: lets other runnable guest threads run */
void hle_thread_preempt(void);
void hle_thread_preempt_spin(void);
void hle_thread_preempt_urgent(void);
bool hle_thread_sleep(uint64_t deadline_ns, bool urgent);
extern volatile uint64_t g_hle_urgent_tick;
extern volatile uint64_t g_rt_wait_ns, g_rt_wait_longest_ns, g_rt_lock_ns;
extern volatile uint32_t g_rt_wait_longest_site;
void hle_set_urgent(int on); /* live_cmd "urgent 0|1" */
int hle_thread_pin(const char *prefix, int host); /* live_cmd "pin <prefix> <host|-1>" */
int hle_lock_hold_top(uint64_t ticks[3], uint32_t sites[3]);
bool hle_lock_held_by_host(int index);
bool hle_on_guest_host(void); /* a scheduler host thread (guest code runs on it) */
void hle_set_main_keep(int on); /* live_cmd "mainkeep 1|0" */
void hle_set_kick(int on); /* live_cmd "hkick 0|1|2" (A330, A331) */
void hle_set_lock_spin(uint32_t us); /* live_cmd "tspin <us>" (A331) */
const char *hle_thread_where(int *host);
/* Release / retake the global guest lock around host calls that block */
void hle_guest_unlock(void);
/* Block the current guest thread until hle_thread_wake_all() or the deadline (ns, 0 = none).
 * Returns false when the deadline had already passed. Callers re-check their condition. */
bool hle_thread_wait(uint64_t deadline_ns);
void hle_thread_wake_all(void);
uint64_t hle_now_ns(void);
/* errno of the running guest thread (what __error() returns) */
int32_t *hle_thread_errno(void);
/* skip_cutscenes: skips a playing cinematic video (called on every flip) */
void runtime_file_skip_video_tick(X64Ctx *ctx);
/* Context of the running guest thread (NULL before hle_thread_init_main) */
X64Ctx *hle_thread_current_ctx(void);
/* Lowest address of the running coroutine's host stack (0 for the main thread) */
uintptr_t hle_thread_host_stack_lo(void);
/* Profiler: host threads and the guest thread each runs (NULL when idle) */
int hle_host_count(void);
uint32_t hle_host_handle(int i); /* kernel handle of the host thread */
const char *hle_host_thread_name(int i);

/* libc: formatted I/O, conversions, Dinkumware math entry points (hle_libc.c) */
extern const HleExport g_hle_libc_exports[];
extern const uint64_t g_hle_libc_export_count;

/* Controller (hle_pad.c) */
extern const HleExport g_hle_pad_exports[];
extern const uint64_t g_hle_pad_export_count;

/* Event queue user events (hle_gnm.c) */
extern const HleExport g_hle_equeue_exports[];
extern const uint64_t g_hle_equeue_export_count;

/* Files, clocks, system modules (hle_file.c) */
extern const HleExport g_hle_file_exports[];
extern const uint64_t g_hle_file_export_count;
void hle_guest_lock(void);

/* Imports served by the PC runtime sources (source/pcrt/pcrt_bridge.c) */
uint64_t hle_pc_init(const char (*names)[128], uint64_t count);
bool hle_pc_call(uint64_t import_index, X64Ctx *ctx, uint64_t *ret);

typedef struct { uint64_t created, running, exited, switches, offloaded, lock_waits, lock_wait_ticks; } ThreadStats;
/* Who waits on the HLE lock and who holds it (log 205: hosts stood on it 150-300 ms a second):
 * sites 0..1023 are imports, then the ones below; ticks of the system counter, totals */
enum { HLE_SITE_OTHER = 1024, HLE_SITE_SCHED, HLE_SITE_RELOCK, HLE_SITE_GPU, HLE_SITE_COUNT };
void hle_lock_site(uint32_t site); /* the next hle_lock on this host is charged to `site` */
void hle_lock_sites(const uint64_t **wait, const uint64_t **hold, const uint64_t **count);
/* how long an idle scheduler host spins before sleeping (us); 0: sleeps at once */
void hle_set_idle_spin(uint32_t us);
void hle_set_sched_mode(int mode); /* live_cmd "sched N" (hle_thread.c) */
int hle_thread_prio_report(char *buf, size_t size);
const ThreadStats *hle_thread_stats(void);

#endif
