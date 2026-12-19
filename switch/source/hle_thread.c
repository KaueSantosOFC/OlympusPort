/* Guest threads and synchronization (libkernel pthread/semaphore subset used by GoW3).
 *
 * Guest threads are coroutines (own X64Ctx, guest stack, host stack and TLS/TCB; PS4 TLS is
 * variant II: fs:0 points at the TCB, static TLS sits right below it) run by a few host threads,
 * one per CPU core, so recompiled game code runs in parallel. Kernel threads per guest thread are
 * not used: they would need a mapped stack each, and the emulator's stack region only fits a
 * handful of them.
 *
 * Everything outside game code (HLE imports, this scheduler, the synchronization objects below)
 * runs under one recursive lock, the "HLE lock"; recompiled code runs without it. A guest thread
 * that blocks or is preempted switches to its host's scheduler loop with the lock held, and the
 * loop hands the lock to the next thread it resumes. Switches happen at blocking calls (mutex,
 * condition, semaphore, sleep, join) and periodically from x64_dispatch.
 *
 * Semantics (error codes, attribute objects, lazily initialized handles) follow the PC port's
 * src/runtime_thread.c, runtime_mutex.c, runtime_sema.c and runtime_rwlock.c.
 */
#include <stdint.h>
#include "four_core.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <setjmp.h>
#include <stdint.h>
#include <switch.h>
#include "../include/hle.h"

#define ERR(n) ((uint64_t)(int64_t)(int32_t)(0x80020000u | (n)))
#define EPERM 1
#define ESRCH 3
#define EDEADLK 11
#define ENOMEM 12
#define EBUSY 16
#define EINVAL 22
#define ETIMEDOUT 60

#define DEFAULT_GUEST_STACK (1024 * 1024)
#define HOST_STACK (1024 * 1024)
#define DEFAULT_PRIO 700
#define MAX_KEYS 256

/* ------------------------------------------------------------------------------------------
 * Threads
 * ------------------------------------------------------------------------------------------ */

typedef struct {
    uint32_t magic;
    int detached, policy, prio, inherit;
    uint64_t stack, affinity;
} ThreadAttr;
#define ATTR_MAGIC 0x41545452u

typedef struct { uint64_t x[12]; uint64_t sp; double d[8]; } CoroRegs;
void coro_switch(CoroRegs *save, const CoroRegs *load);
void coro_start(void);

enum { T_READY, T_WAITING, T_DONE };

typedef struct GuestThread {
    X64Ctx own_ctx;
    X64Ctx *ctx;
    CoroRegs regs;
    uint8_t *host_stack;
    int state;
    uint64_t wake_at;
    const void *wait_on;     /* the object it waits on (wait_on/wake_obj); NULL: anything wakes it */
    struct GuestThread *next;
    uint8_t *guest_stack;
    uint8_t *tls_block;
    uint64_t *tcb;
    uint8_t *module_tls[8];
    uint64_t entry, arg, result;
    int finished, detached, prio;
    uint64_t affinity;
    jmp_buf exit_jump;
    char name[32];
    uint64_t specific[MAX_KEYS];
    int32_t guest_errno;
    int on_cpu;      /* running on a host (registers not saved) */
    int pin;         /* host index it must run on, or -1 */
    uint32_t hosts;  /* with pin -1: the hosts it may run on (bit per host; 0 = any), live_cmd "hosts" (A188) */
    int lock_depth;  /* HLE lock depth while switched out */
    int low;         /* the game's job workers: run when nothing else can (SpartanPort #813) */
    int urgent;      /* in a deadline sleep that must end on time (the audio output's pacing) */
    int rt;          /* has made urgent sleeps (the audio thread): not preempted in turn, taken first */
    uint32_t last_site; /* the HLE call it last took the lock for (what a wait was in) */
    uint64_t run_since; /* when a host last took it (ns): an rt thread keeps its host only RT_SLICE_NS */
} GuestThread;

/* ------------------------------------------------------------------------------------------
 * Host threads and the HLE lock
 * ------------------------------------------------------------------------------------------ */

#define MAX_HOSTS 4 /* the 4th on core 3 when the process has it (A183, four-core mode) */
#define HOST_LOOP_STACK (64 * 1024)

typedef struct Host {
    int id;
    CoroRegs loop_regs;      /* the scheduler loop while a guest thread runs */
    GuestThread *volatile cur;
    int depth;               /* HLE lock depth of the code running on this host */
    volatile int idle;
    Thread thread;
    Handle handle;
    uint8_t *loop_stack;
    uint32_t site;           /* what the next hle_lock is for (hle_lock_site) */
    int yield_any;           /* the thread leaving was spinning: give the host to another first */
    int no_spin;             /* A261: above the GPU thread's priority, an idle spin would take its core */
    CondVar cv;              /* A330: what this host waits on while idle (one waiter: a wake-up is for it) */
    CondVar *wait_cv;        /* the one it waits on now (s_cv with "hkick 0") */
    int wait_kind;           /* how it waits while idle (s_kick when it began): 0 s_cv, 1 cv, 2 wake_word (A331) */
    volatile int32_t wake_word; /* A331: bumped by a kick; the idle host waits on it with the HLE lock released */
} Host;

static Host s_hosts[MAX_HOSTS];
static int s_host_count = 1;
static GuestThread *s_main_thread;    /* defined with the scheduler's switches below */
void gow3_stage_lock(uint64_t ticks); /* x64ctx.c (A260) */
static __thread Host *t_host;
static Mutex s_lock;
static CondVar s_cv;
static Host *volatile s_lock_owner;

/* The host running the caller, read from TLS on every call: a coroutine can resume on another
 * host after any switch, so the compiler must not reuse a value read before it */
static __attribute__((noipa)) Host *host_self(void) { return t_host; }

static GuestThread *s_threads; /* all threads, circular scan order */
static HleTlsInfo s_tls;
static volatile int s_alive;
static ThreadStats s_stats;
static uint32_t s_next_key = 1;

#define t_self (host_self()->cur)

const ThreadStats *hle_thread_stats(void) { return &s_stats; }

/* per site: ticks waited for the lock, ticks it was held from that site, acquisitions */
static uint64_t s_site_wait[HLE_SITE_COUNT], s_site_hold[HLE_SITE_COUNT], s_site_count[HLE_SITE_COUNT];
static uint32_t s_owner_site = HLE_SITE_OTHER;
static uint64_t s_owner_since;
void hle_lock_site(uint32_t site) {
    Host *h = host_self();
    if (h) h->site = site < HLE_SITE_COUNT ? site : HLE_SITE_OTHER;
}
void hle_lock_sites(const uint64_t **wait, const uint64_t **hold, const uint64_t **count) {
    *wait = s_site_wait, *hold = s_site_hold, *count = s_site_count;
}
/* lock just taken (outermost) for `site`, after waiting `waited` ticks */
static inline void lock_taken(uint32_t site, uint64_t waited) {
    if (site >= HLE_SITE_COUNT) site = HLE_SITE_OTHER;
    s_site_wait[site] += waited;
    s_site_count[site]++;
    s_owner_site = site;
    s_owner_since = armGetSystemTick();
}
/* the three longest single holds since the watchdog last read them, one per site (log 214: the
 * audio thread stood 36-156 ms on the lock) */
static uint64_t s_hold_top[3];
static uint32_t s_hold_top_site[3];
static inline void hold_note(uint32_t site, uint64_t ticks) {
    int slot = -1;
    for (int i = 0; i < 3; i++) if (s_hold_top[i] && s_hold_top_site[i] == site) slot = i;
    if (slot >= 0) {
        if (ticks <= s_hold_top[slot]) return;
        s_hold_top[slot] = ticks;
    } else {
        int low = 0;
        for (int i = 1; i < 3; i++) if (s_hold_top[i] < s_hold_top[low]) low = i;
        if (ticks <= s_hold_top[low]) return;
        s_hold_top[low] = ticks, s_hold_top_site[low] = site;
    }
}
static inline void lock_released(void) {
    const uint64_t held = armGetSystemTick() - s_owner_since;
    s_site_hold[s_owner_site] += held;
    if (held > 19200) hold_note(s_owner_site, held); /* over 1 ms */
}
bool hle_on_guest_host(void) { return host_self() != NULL; }
/* the calling guest thread's name and host, for logs ("?" off the hosts) */
const char *hle_thread_where(int *host) {
    Host *h = host_self();
    if (host) *host = h ? h->id : -1;
    return h && h->cur ? h->cur->name : "?";
}

/* whether the HLE lock is held by scheduler host `index` (read without the lock: a hint) */
bool hle_lock_held_by_host(int index) {
    Host *const owner = (Host *)s_lock_owner;
    return index >= 0 && index < s_host_count && owner == &s_hosts[index];
}

/* copies and clears the longest holds (ticks, site); the watchdog reads it without the lock */
int hle_lock_hold_top(uint64_t ticks[3], uint32_t sites[3]) {
    int n = 0;
    for (int i = 0; i < 3; i++) {
        ticks[i] = s_hold_top[i], sites[i] = s_hold_top_site[i];
        s_hold_top[i] = 0;
        n += ticks[i] != 0;
    }
    return n;
}

/* A331: a contended take spins this many ticks before it sleeps in the kernel (live_cmd "tspin <us>"; 0: sleeps at
 * once). A thread asleep on a libnx mutex is handed it by the unlock and owns it before it runs again: the lock then
 * stays taken for that thread's whole wake-up */
static volatile uint32_t s_lock_spin_ticks = 0;
void hle_set_lock_spin(uint32_t us) { s_lock_spin_ticks = (us > 100 ? 100 : us) * 192 / 10; }
static inline void lock_slow(void) {
    const uint32_t n = s_lock_spin_ticks;
    if (n) {
        const uint64_t until = armGetSystemTick() + n;
        do {
            __asm__ volatile("yield");
            if (!__atomic_load_n((const volatile uint32_t *)&s_lock, __ATOMIC_RELAXED) && mutexTryLock(&s_lock)) return;
        } while (armGetSystemTick() < until);
    }
    mutexLock(&s_lock);
}

void hle_lock(void) {
    Host *h = host_self();
    if (!h) return; /* host threads outside the scheduler (present, watchdog) never take it */
    if (s_lock_owner == h) { h->depth++; return; }
    uint64_t waited = 0;
    if (!mutexTryLock(&s_lock)) { /* contention: how long hosts stand still on the lock */
        const uint64_t t0 = armGetSystemTick();
        lock_slow();
        waited = armGetSystemTick() - t0;
        s_stats.lock_waits++;
        s_stats.lock_wait_ticks += waited;
    }
    s_lock_owner = h;
    h->depth = 1;
    lock_taken(h->site ? h->site : HLE_SITE_OTHER, waited); /* 0: never set (import 0 is not hot) */
    if (h->cur) {
        h->cur->last_site = h->site ? h->site : HLE_SITE_OTHER;
        if (h->cur->rt && waited) g_rt_lock_ns += armTicksToNs(waited);
        if (waited && h->cur == s_main_thread) gow3_stage_lock(waited); /* A260 */
    }
    h->site = HLE_SITE_OTHER;
}

void hle_unlock(void) {
    Host *h = host_self();
    if (!h || s_lock_owner != h) return;
    if (--h->depth == 0) {
        lock_released();
        s_lock_owner = NULL;
        mutexUnlock(&s_lock);
    }
}

/* Release the lock completely around a blocking host call that touches no shared state (the
 * guest thread stays on this host meanwhile); returns the depth to restore */
int hle_unlock_all(void) {
    Host *h = host_self();
    if (!h || s_lock_owner != h) return 0;
    int depth = h->depth;
    h->depth = 0;
    lock_released();
    s_lock_owner = NULL;
    mutexUnlock(&s_lock);
    return depth;
}

void hle_relock(int depth) {
    if (!depth) return;
    Host *h = host_self();
    uint64_t waited = 0;
    if (!mutexTryLock(&s_lock)) {
        const uint64_t t0 = armGetSystemTick();
        lock_slow();
        waited = armGetSystemTick() - t0;
        s_stats.lock_waits++;
        s_stats.lock_wait_ticks += waited;
    }
    s_lock_owner = h;
    h->depth = depth;
    lock_taken(HLE_SITE_RELOCK, waited);
}

/* For host threads that are not scheduler hosts (the GPU thread): not recursive, and never
 * held across anything that takes the lock again */
static Host s_foreign;
void hle_lock_foreign(void) {
    const uint64_t t0 = armGetSystemTick();
    mutexLock(&s_lock);
    s_lock_owner = &s_foreign;
    lock_taken(HLE_SITE_GPU, armGetSystemTick() - t0);
}
void hle_unlock_foreign(void) {
    lock_released();
    s_lock_owner = NULL;
    mutexUnlock(&s_lock);
}

/* Kept for host code that brackets blocking calls */
void hle_guest_lock(void) { hle_lock(); }
void hle_guest_unlock(void) { hle_unlock(); }

static uint64_t now_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* Bumped whenever a thread is made ready (wake_obj, wake_all): an idle host spinning before it
 * sleeps sees work arrive without waiting on the condition variable (log 210) */
static volatile uint32_t s_ready_seq;
/* how long an idle host spins (us) before it sleeps; live_cmd "hspin N" (0: sleep at once) */
static volatile uint32_t s_idle_spin_us = 40;
void hle_set_idle_spin(uint32_t us) { s_idle_spin_us = us > 2000 ? 2000 : us; }
/* which runnable thread a host takes (live_cmd "sched N", log 213):
 * 0 the job workers only when no other thread can run (SpartanPort #813). A thread leaving a spin
 *   loop was taken again at once when it is not a worker: the main thread spinning on its workers'
 *   jobs (f_0x1a5e30, f_0x19b5d0: a third of its time in fights) never gave its host to them
 * 1 as 0, but a thread leaving a spin loop lets any other runnable thread have the host first
 * 2 as 1, every thread alike in turn (the workers not below the others)
 * 3 as 1, the game's priorities (lowest value first, in turn among equals; the game changes them
 *   ~3800 times a second in fights) */
static volatile int s_sched_mode = 1; /* default since log 214: +14%, +2%, +22% in fights against 0 */
/* Deadline sleeps that must end on time (log 214): the game's audio thread paces its output with
 * them, and with every host busy it ran 40-110 ms late (audout queue empty: pops). While one
 * waits, g_hle_urgent_tick holds its deadline (system ticks); guest code checks it every 256
 * calls (x64_preempt_point) and the host that sees it due hands itself to that thread, and host
 * loops take such a thread first. live_cmd "urgent 0|1" */
volatile uint64_t g_hle_urgent_tick;
/* live_cmd "mainkeep 1|0" (log 214): the main thread (pinned to host 0, it builds every frame)
 * keeps its host in the turns of preemption; it still gives it up when it waits or spins */
/* A260: the main thread's time off its host, per stage of the game's frame (x64ctx.c gow3_stage): blocked from its
 * switch-out until something made it ready, then ready until a host resumed it. Lock held. */
static uint64_t s_main_ready_tick;
void gow3_stage_offcpu(uint64_t blocked, uint64_t ready, uint32_t site); /* x64ctx.c */
static inline void mark_ready(GuestThread *t) {
    t->state = T_READY;
    if (t == s_main_thread && !s_main_ready_tick) s_main_ready_tick = armGetSystemTick();
}
static volatile int s_main_keep = 1; /* default since log 214: +5% overall, +12% in the heavy part of a fight */
void hle_set_main_keep(int on) { s_main_keep = on != 0; }
static volatile int s_urgent_on = 1;
void hle_set_urgent(int on) { s_urgent_on = on != 0; if (!on) g_hle_urgent_tick = 0; }
void hle_set_sched_mode(int mode) { s_sched_mode = mode < 0 ? 0 : mode > 3 ? 3 : mode; }

/* How an idle host waits and is woken (live_cmd "hkick 0|1|2").
 * 0: every idle host waited on one condition variable tied to the HLE lock, and a thread made ready woke whichever
 *    host the kernel picked. When that host could not take it (the main thread is pinned to host 0, brbDriver to 2,
 *    the workers run on 0 and 2), it slept again and the thread waited for its host's timeout, the earliest
 *    sleeper's deadline: the game's own short polls (post_np_activity's usleep(100), ~3500 a second) kept those short.
 * 1 (A330): each host has its own condition variable, and a thread made ready (or left ready by a host that switched
 *    to another) wakes an idle host that may take it: its pinned one, else the highest-numbered, host 0 last.
 * 2 (A331, default): as 1, the host waiting on its own word (svcWaitForAddress) with the lock released. Signalled, a
 *    condition variable makes the kernel give the sleeping host the HLE lock at once (at the signaller's unlock),
 *    before that host runs again: the thread that readied the work (the main thread, signalling its job semaphores)
 *    then stood on its next hle_lock for the host's whole wake-up, and host 1 waits for core 1 behind the GPU thread
 *    (0x2B over the hosts' 0x2C). With the 100 us poll made 2 ms long the main thread's lock wait went from 0.5 to
 *    1.7 ms a frame and the cave lost 6% with 0 and 1 (49.2 fps), none with 2 (52.9). Now the host takes the lock
 *    once it runs */
static volatile int s_kick = 2;
void hle_set_kick(int on) { s_kick = on < 0 ? 0 : on > 2 ? 2 : on; }
static inline bool may_take(const GuestThread *t, const Host *h);
/* Lock held */
static inline void kick_host(Host *h) {
    h->idle = 2; /* woken: not counted again */
    if (h->wait_kind == 2) {
        __atomic_fetch_add(&h->wake_word, 1, __ATOMIC_RELEASE);
        svcSignalToAddress((void *)&h->wake_word, SignalType_Signal, 0, 1);
        return;
    }
    condvarWakeAll(h->wait_cv); /* its own: one waiter; s_cv (a host from before an "hkick" change): all of them */
}
static void kick_for(const GuestThread *t) {
    if (t->pin >= 0 && t->pin < s_host_count) {
        Host *h = &s_hosts[t->pin];
        if (h->idle == 1) kick_host(h);
        return;
    }
    for (int i = s_host_count - 1; i >= 0; i--) /* host 0 (the main thread's) last */
        if (s_hosts[i].idle == 1 && may_take(t, &s_hosts[i])) {
            kick_host(&s_hosts[i]);
            return;
        }
}
static void kick_all(void) {
    for (int i = 0; i < s_host_count; i++)
        if (s_hosts[i].idle == 1) kick_host(&s_hosts[i]);
    condvarWakeAll(&s_cv);
}

/* Lock held: ready the threads waiting on `obj`, and those waiting on anything (log 209: every
 * semaphore signal of the job system readied EVERY waiting thread, sleepers included, ~110 thousand
 * HLE lock entries a second, 13.6% of all samples standing on the lock in crowded fights) */
static void wake_obj(const void *obj) {
    int readied = 0, idle = 0;
    for (GuestThread *t = s_threads; t; t = t->next)
        if (t->state == T_WAITING && (t->wait_on == obj || !t->wait_on)) {
            mark_ready(t);
            readied++;
            if (t->rt && s_urgent_on) g_hle_urgent_tick = 1; /* due now: a host hands itself over */
            if (s_kick) kick_for(t);
        }
    if (readied) s_ready_seq++;
    if (s_kick) return;
    for (int i = 0; i < s_host_count; i++) idle += s_hosts[i].idle;
    for (int i = 0; i < readied && i < idle; i++) condvarWakeOne(&s_cv);
}

/* Lock held */
static void wake_all(void) {
    int readied = 0, idle = 0;
    for (GuestThread *t = s_threads; t; t = t->next)
        if (t->state == T_WAITING) {
            mark_ready(t);
            readied++;
            if (t->rt && s_urgent_on) g_hle_urgent_tick = 1;
            if (s_kick) kick_for(t);
        }
    if (readied) s_ready_seq++;
    if (s_kick) return;
    for (int i = 0; i < s_host_count; i++) idle += s_hosts[i].idle;
    /* one idle host per thread that can now run, not every host for every wakeup */
    for (int i = 0; i < readied && i < idle; i++) condvarWakeOne(&s_cv);
}

/* Lock held: leave the current guest thread (its state says whether it can run again) and
 * return when a host resumes it, with the lock held at the depth it had */
/* the audio (rt) thread's waits other than its pacing sleeps, and its stalls on the HLE lock
 * (log 214: it went 55-250 ms between two audio periods), read by hle_audio.c */
volatile uint64_t g_rt_wait_ns, g_rt_wait_longest_ns, g_rt_lock_ns;
volatile uint32_t g_rt_wait_longest_site;
static void switch_out(void) {
    Host *h = host_self();
    GuestThread *self = h->cur;
    const bool timed = self->rt && !self->urgent;
    const uint64_t t0 = timed ? now_ns() : 0;
    self->lock_depth = h->depth;
    h->depth = 1;
    const bool is_main = self == s_main_thread;
    const uint64_t t_out = is_main ? armGetSystemTick() : 0;
    if (is_main) s_main_ready_tick = self->state == T_READY ? t_out : 0; /* preempted or yielding: ready at once */
    coro_switch(&self->regs, &h->loop_regs);
    h = host_self();
    h->depth = self->lock_depth;
    if (is_main) {
        /* A260: blocked until made ready (a wake, or its deadline: a sleep's end is when it could run), then ready */
        const uint64_t t_in = armGetSystemTick();
        uint64_t ready = s_main_ready_tick ? s_main_ready_tick : t_in;
        if (self->wake_at) {
            const uint64_t due = armNsToTicks(self->wake_at);
            if (due >= t_out && due < ready) ready = due;
        }
        if (ready < t_out) ready = t_out;
        if (ready > t_in) ready = t_in;
        s_main_ready_tick = 0;
        gow3_stage_offcpu(ready - t_out, t_in - ready, self->last_site);
    }
    if (timed) {
        const uint64_t dt = now_ns() - t0;
        g_rt_wait_ns += dt;
        if (dt > g_rt_wait_longest_ns) { g_rt_wait_longest_ns = dt; g_rt_wait_longest_site = self->last_site; }
    }
}

/* live_cmd "h0excl 1" (A183): host 0 only for the threads pinned to it (the main thread): a worker running there is
 * not interrupted when main becomes ready (the hosts switch coroutines cooperatively), so main waited behind it */
/* A261: a mask of such hosts, live_cmd "hexcl <mask>" (h0excl = bit 0): "hexcl 2" leaves host 1 to the audio pinned
 * there, so with "hprio 1 0x2A" nothing else takes core 1 from the GPU thread */
static volatile int s_h0_exclusive = 0;
static int s_workers_hosts = 1; /* WorkerThread* on hosts 0 and 2 (A189); 0 with sdmc:/switch/gow3/workers_todos_hosts */
void hle_set_h0_exclusive(int on) { s_h0_exclusive = (s_h0_exclusive & ~1) | (on != 0); }
void hle_set_exclusive_hosts(int mask) { s_h0_exclusive = mask & 7; }
/* live_cmd "hprio <host> <prio>" (A261): a host thread's priority (0x2C as created). Host 1 shares core 1 with the GPU
 * thread (0x2B): above it (0x2A) the guest threads there (the audio, with "pin brbDriver 1") take the core when they
 * need it and the GPU thread gets the rest */
int hle_set_host_priority(int host, int prio) {
    if (host < 0 || host >= s_host_count || prio < 0x1C || prio > 0x3F) return -1;
    s_hosts[host].no_spin = prio < 0x2B;
    return (int)svcSetThreadPriority(s_hosts[host].handle, prio);
}
static inline bool may_take(const GuestThread *t, const Host *h) {
    return t->pin == h->id ||
           (t->pin < 0 && (!t->hosts || (t->hosts >> h->id & 1)) && !((s_h0_exclusive >> h->id & 1) && s_host_count > 2));
}

static bool runnable(GuestThread *t, Host *h, uint64_t now) {
    if (t->state == T_WAITING && t->wake_at && now >= t->wake_at) t->state = T_READY;
    return t->state == T_READY && !t->on_cpu && may_take(t, h);
}

/* Scheduler loop of a host; runs with the lock held (depth 1), except while waiting for work */
static void host_loop(Host *h) {
    GuestThread *cursor = NULL;
    for (;;) {
        GuestThread *prev = h->cur;
        if (prev) {
            prev->on_cpu = 0;
            h->cur = NULL;
            if (prev->state != T_DONE) cursor = prev;
        }
        uint64_t now = now_ns(), earliest = UINT64_MAX;
        GuestThread *pick = NULL;
        const int mode = s_sched_mode;
        /* a thread that yielded out of a spin loop waits for one that can make progress */
        GuestThread *skip = mode && h->yield_any && prev && prev->state != T_DONE ? prev : NULL;
        h->yield_any = 0;
        if (s_urgent_on && g_hle_urgent_tick && armGetSystemTick() >= g_hle_urgent_tick) {
            for (GuestThread *t = s_threads; t && !pick; t = t->next)
                if (t->rt && runnable(t, h, now)) pick = t;
            if (pick) g_hle_urgent_tick = 0;
        }
        if (s_threads && !pick) {
            /* modes 0, 1: the first runnable thread from the cursor on, a worker only when no
             * other is; 2: the first; 3: the best priority, the first of equals */
            GuestThread *start = cursor && cursor->next ? cursor->next : s_threads, *t = start, *low = NULL;
            do {
                if (t != skip && runnable(t, h, now)) {
                    if (mode == 3) {
                        if (!pick || t->prio < pick->prio) pick = t;
                    } else if (mode == 2 || !t->low) {
                        pick = t;
                        break;
                    } else if (!low) {
                        low = t;
                    }
                }
                if (t->state == T_WAITING && t->wake_at && t->wake_at < earliest) earliest = t->wake_at;
                t = t->next ? t->next : s_threads;
            } while (t != start);
            if (!pick) pick = low;
            if (!pick && skip && runnable(skip, h, now)) pick = skip;
        }
        if (pick) {
            /* A330: the thread this host left (preempted or yielding) can still run: an idle host that may take it
             * runs it now, not at its next timeout */
            if (s_kick && prev && prev != pick && prev->state == T_READY) kick_for(prev);
            pick->on_cpu = 1;
            pick->run_since = now;
            h->cur = pick;
            s_stats.switches++;
            coro_switch(&h->loop_regs, &pick->regs);
            continue;
        }
        /* Nothing to run here: wait for a wakeup or the earliest deadline. Waits without a
         * deadline are woken every few milliseconds (spurious wakeups are allowed) */
        uint64_t wait = earliest == UINT64_MAX ? 2000000ULL : (earliest > now ? earliest - now : 0);
        if (!wait) continue;
        /* spin a moment first, without the lock: a job handed to the workers right after (the
         * engine's job system signals a semaphore per job) runs now instead of after a condition
         * variable wake-up (log 210: ~12% idle in fights while the main thread waited on jobs) */
        const uint32_t spin_us = h->no_spin ? 0 : s_idle_spin_us;
        if (spin_us) {
            const uint32_t seq = s_ready_seq;
            const uint64_t until = now + (uint64_t)spin_us * 1000 < now + wait ? now + (uint64_t)spin_us * 1000 : now + wait;
            lock_released();
            s_lock_owner = NULL;
            mutexUnlock(&s_lock);
            while (s_ready_seq == seq && now_ns() < until) __asm__ volatile("yield");
            if (!mutexTryLock(&s_lock)) lock_slow();
            s_lock_owner = h;
            lock_taken(HLE_SITE_SCHED, 0);
            if (s_ready_seq != seq) continue;
            now = now_ns();
            wait = earliest == UINT64_MAX ? 2000000ULL : (earliest > now ? earliest - now : 0);
            if (!wait) continue;
        }
        h->idle = 1;
        const int kind = s_kick;
        h->wait_kind = kind;
        bool timed_out;
        if (kind == 2) {
            const int32_t seq = h->wake_word; /* a kick from here on changes it: the wait below returns at once */
            lock_released();
            s_lock_owner = NULL;
            mutexUnlock(&s_lock);
            const Result r = svcWaitForAddress((void *)&h->wake_word, ArbitrationType_WaitIfEqual, seq, (s64)wait);
            if (!mutexTryLock(&s_lock)) lock_slow();
            s_lock_owner = h;
            timed_out = R_VALUE(r) == KERNELRESULT(TimedOut);
        } else {
            h->wait_cv = kind ? &h->cv : &s_cv;
            lock_released(); /* the wait gives the lock up: not "held by the scheduler" (log 212) */
            s_lock_owner = NULL;
            const Result r = condvarWaitTimeout(h->wait_cv, &s_lock, wait);
            s_lock_owner = h;
            timed_out = R_FAILED(r);
        }
        lock_taken(HLE_SITE_SCHED, 0);
        h->idle = 0;
        if (timed_out && earliest == UINT64_MAX) {
            for (GuestThread *t = s_threads; t; t = t->next)
                if (t->state == T_WAITING && !t->wake_at) mark_ready(t);
        }
    }
}

static void host_loop_entry(Host *h) { host_loop(h); }

static void host_thread_main(void *arg) {
    Host *h = (Host *)arg;
    t_host = h;
    mutexLock(&s_lock);
    s_lock_owner = h;
    h->depth = 1;
    host_loop(h);
}

/* Lock held: give the host to another thread that can run, if there is one */
static void yield_now(void) {
    uint64_t now = now_ns();
    Host *h = host_self();
    for (GuestThread *t = s_threads; t; t = t->next) {
        if (t != h->cur && runnable(t, h, now)) {
            switch_out();
            return;
        }
    }
}

/* Lock held. Wait for a state change. Returns false once deadline (ns) passed. */
static bool wait_change(uint64_t deadline) {
    if (deadline && now_ns() >= deadline) return false;
    GuestThread *self = t_self;
    self->state = T_WAITING;
    self->wake_at = deadline;
    self->wait_on = NULL;
    switch_out();
    self->state = T_READY;
    return true; /* callers re-check their condition; an expired deadline is reported next call */
}

/* As wait_change, woken only by a change of `obj` (wake_obj), wake_all or the deadline */
static bool wait_on(const void *obj, uint64_t deadline) {
    if (deadline && now_ns() >= deadline) return false;
    GuestThread *self = t_self;
    self->state = T_WAITING;
    self->wake_at = deadline;
    self->wait_on = obj;
    switch_out();
    self->state = T_READY;
    self->wait_on = NULL;
    return true;
}
/* sleepers wait on this: only their deadline (or a wake_all) ends the wait */
static const char k_sleep_obj = 0;

/* Lock held: a sleep until `deadline` (ns) that only the deadline ends (no wake-up by every
 * semaphore signal: the audio thread's sleeps were woken ~4000 times a second for nothing);
 * `urgent` (the main audio port's pacing only: log 214, every port's thread made rt starved the
 * game to 2 fps when new sound streams started) when s_urgent_on. Returns false once the
 * deadline passed. */
bool hle_thread_sleep(uint64_t deadline, bool urgent) {
    if (deadline && now_ns() >= deadline) return false;
    GuestThread *self = t_self;
    self->state = T_WAITING;
    self->wake_at = deadline;
    self->wait_on = &k_sleep_obj;
    if (urgent && s_urgent_on) {
        self->urgent = 1;
        self->rt = 1;
        const uint64_t tick = armNsToTicks(deadline);
        if (!g_hle_urgent_tick || tick < g_hle_urgent_tick) g_hle_urgent_tick = tick;
    }
    switch_out();
    self->state = T_READY;
    self->wait_on = NULL;
    if (self->urgent) {
        self->urgent = 0;
        g_hle_urgent_tick = 0;
    }
    return true;
}

int32_t *hle_thread_errno(void) { return &t_self->guest_errno; }

/* ------------------------------------------------------------------------------------------
 * Blocking host calls off the scheduler hosts. A guest thread that read the SD card with fread
 * held its host thread for the whole read: the other guest threads of that core stood still
 * (SceFiosIO in svcSendSyncRequest was ~20% of all samples in gameplay, log 139). The call runs
 * on the IO thread instead while the guest thread waits switched out, and the host runs others.
 * ------------------------------------------------------------------------------------------ */
typedef struct OffloadJob {
    void (*fn)(void *);
    void *arg;
    GuestThread *waiter;
    volatile int done;
    struct OffloadJob *next;
} OffloadJob;
/* A queue of such calls and the host thread that runs them: the IO one (reads) and, since A194, the audio
 * decoder's (libSceAjm batches, sceAjmBatchStartBuffer: ~17% of a core in the crowded fights, on the audio thread's
 * host 2, the workers' one too) */
typedef struct OffloadQueue {
    OffloadJob *head, *tail;
    Mutex lock;
    CondVar cv;
    Thread thread;
    volatile int started;
    uint64_t busy_ns; /* time spent in the calls (the AJM queue's statistics) */
} OffloadQueue;
static OffloadQueue s_io_q, s_ajm_q, s_video_q;
/* the profiler's view of the audio decoder's queue (x64ctx.c, A288) */
static volatile int s_ajm_busy;
uint32_t hle_ajm_thread_handle(void) { return s_ajm_q.started ? s_ajm_q.thread.handle : 0; }
int hle_ajm_thread_busy(void) { return s_ajm_busy; }

static void offload_main(void *arg) {
    OffloadQueue *q = arg;
    for (;;) {
        mutexLock(&q->lock);
        while (!q->head) condvarWait(&q->cv, &q->lock);
        OffloadJob *job = q->head;
        q->head = job->next;
        if (!q->head) q->tail = NULL;
        mutexUnlock(&q->lock);
        const uint64_t t0 = now_ns();
        if (q == &s_ajm_q) s_ajm_busy = 1;
        job->fn(job->arg);
        s_ajm_busy = 0;
        q->busy_ns += now_ns() - t0;
        hle_lock_foreign();
        job->done = 1;
        if (job->waiter->state == T_WAITING) mark_ready(job->waiter);
        s_ready_seq++; /* a host spinning idle takes it at once */
        /* A195: the audio thread (rt) back first: its host's guest thread gives way at its next preemption point
         * (A194 in the menu: 0.46 ms average wait for ~0.08 ms of decoding, 54 ms the longest), and every idle host
         * woken (the one waking may not be the waiter's: brbDriver is pinned to host 2) */
        if (job->waiter->rt && s_urgent_on) g_hle_urgent_tick = 1; /* due now, as wake_obj does */
        kick_all();
        hle_unlock_foreign();
    }
}

static int offload_start(OffloadQueue *q, int prio, int core) {
    mutexInit(&q->lock);
    condvarInit(&q->cv);
    if (R_SUCCEEDED(threadCreate(&q->thread, offload_main, q, NULL, 0x10000, prio, core)) && R_SUCCEEDED(threadStart(&q->thread)))
        q->started = 1;
    return q->started;
}

static void io_start(void) {
    /* core 2 (the shader compile thread's, idle once the cache is warm), above the guest hosts:
     * the thread mostly waits on the SD card */
    offload_start(&s_io_q, 0x2B, four_core_background(2));
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[THREAD] thread de IO %s\n", s_io_q.started ? "ativa (leituras fora dos nucleos do jogo)" : "indisponivel");
        gow3_log_flush();
    }
}

/* Lock state as any HLE call: runs fn on the queue's thread while the calling guest thread waits switched out
 * and its host runs others */
static void offload_run(OffloadQueue *q, void (*fn)(void *), void *arg) {
    Host *h = host_self();
    const int held = s_lock_owner == h;
    if (!held) hle_lock();
    OffloadJob job = {fn, arg, h->cur, 0, NULL};
    mutexLock(&q->lock);
    if (q->tail) q->tail->next = &job;
    else q->head = &job;
    q->tail = &job;
    condvarWakeOne(&q->cv);
    mutexUnlock(&q->lock);
    s_stats.offloaded++;
    while (!job.done) wait_change(0);
    if (!held) hle_unlock();
}

void hle_offload(void (*fn)(void *), void *arg) {
    Host *h = host_self();
    if (!s_io_q.started || !h || !h->cur) {
        int depth = hle_unlock_all();
        fn(arg);
        hle_relock(depth);
        return;
    }
    offload_run(&s_io_q, fn, arg);
}

/* The audio decoder's batches (A194, pcrt_ajm.c): on core 3 when the four-core mode gives it, at 0x3A (below
 * the system's threads, above the shader compiles' 0x3B: a compile does not hold the sound back). Decoding is
 * pure work on the batch's buffers under the decoder's own mutex, no HLE lock: core 3's low priority cannot hold
 * the game's hosts (as a guest host there did, A184). live_cmd "ajmasync N": batches of N jobs or more go there
 * (0: none, all decoded by the calling thread as before) */
/* A195: off by default. A194 in the fight (A/B "ajmasync 1 | 0"): 25.99 against 25.87 fps, 389 audio faults
 * against 3: a batch took ~2x the time on core 3 (1.8 against 0.9 ms, the system's threads and audio service
 * there) and the audio thread, waiting for each one, fell behind */
volatile int g_ajm_async_min = 0;
/* A263: live_cmd "ajmq <core> <prio>": the decoder queue's thread moved (started there if it was not). Core 1 above the
 * GPU thread (0x2A) takes the decoding (~0.15-0.3 core in the fights, Pos050) off host 2, where brbDriver shares core 2
 * with the workers: the audio thread waits switched out and host 2 runs workers meanwhile. Core 3 (A194) took twice
 * as long per batch (the system's threads there) and the audio fell behind. */
static int s_ajm_core = 3;
int hle_ajm_queue_place(int core, int prio) {
    if (core < 0 || core > 3 || prio < 0x1C || prio > 0x3F) return -1;
    s_ajm_core = core;
    if (!s_ajm_q.started) return offload_start(&s_ajm_q, prio, core) ? 0 : -2;
    const Result r1 = svcSetThreadCoreMask(s_ajm_q.thread.handle, core, 1u << core);
    const Result r2 = svcSetThreadPriority(s_ajm_q.thread.handle, prio);
    return (int)(r1 ? r1 : r2);
}
void pcrt_ajm_frames(uint64_t *frames, uint64_t *channel); /* pcrt_ajm.c */
static uint64_t s_ajm_batches, s_ajm_jobs, s_ajm_sent, s_ajm_wait_ns, s_ajm_wait_max_ns, s_ajm_local_ns, s_ajm_since;
static void ajm_queue_start(void) {
    /* A266: every batch on core 1 above the GPU thread by default (A265 in the Pos050 fight, with drawfast: 25.78 against
     * 24.24 fps, audio faults 51 against 185). sdmc:/switch/gow3/ajm_local: decoded by the calling thread as before
     * (live_cmd "ajmasync 0"; "ajmq <core> <prio>" moves the queue) */
    FILE *local = fopen("sdmc:/switch/gow3/ajm_local", "r");
    if (local) fclose(local);
    /* A295: core 0, above the hosts (0x2A), where the game's main thread waits for the GPU thread a part of each frame:
     * the decoding no longer preempts the GPU thread, the bottleneck in the Olympus city fight (2026-12-08, A293, A/B in
     * one session "ajmq 1 0x2A | ajmq 0 0x2A": 25.88 / 27.22 fps, the draws 17.4 / 16.0 us, audio faults 0 / 5 in 170 s,
     * the same 207 ms/s of decoding; the Chamber of Flame 29.76 / 29.99, 0 / 0). Core 3 was worse: at 0x2A (A290) audio
     * faults up to 46 and a sustained thread of ours above the system's froze the HOME menu before (A186/A187); at
     * 0x3B 1733 faults. sdmc:/switch/gow3/ajm_nucleo1: core 1 above the GPU thread (A266); ajm_nucleo3: core 3 at 0x3B */
    FILE *core1 = fopen("sdmc:/switch/gow3/ajm_nucleo1", "r");
    if (core1) fclose(core1);
    FILE *core3 = fopen("sdmc:/switch/gow3/ajm_nucleo3", "r");
    if (core3) fclose(core3);
    const int ajm_core = core1 ? 1 : core3 && four_core_background(-1) == 3 ? 3 : 0;
    if (!local && offload_start(&s_ajm_q, ajm_core == 3 ? 0x3B : 0x2A, ajm_core)) {
        s_ajm_core = ajm_core;
        g_ajm_async_min = 1;
    } else if (four_core_background(-1) == 3) {
        offload_start(&s_ajm_q, 0x3A, 3); /* available to "ajmasync N" */
    }
    /* the cutscenes' H.264 pictures (A221): on core 3, the game's thread waiting switched out meanwhile */
    if (four_core_background(-1) == 3) offload_start(&s_video_q, 0x3A, 3);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[AUDIO] decodificacao (libSceAjm) %s\n",
                g_ajm_async_min ? (s_ajm_core == 3 ? "no nucleo 3 (fila a 0x3B, ajm_nucleo3)" : s_ajm_core == 0 ? "no nucleo 0 (fila a 0x2A, A295)" : "no nucleo 1 (fila acima da thread de GPU, A266)")
                : s_ajm_q.started ? "na thread do jogo (nucleo 3 disponivel: ajmasync)" : "na thread do jogo");
        gow3_log_flush();
    }
}
/* A video picture (runtime_videodec.c): decoded on core 3 when the four-core mode gives it, else here */
static uint64_t s_video_pictures, s_video_ns, s_video_since;
volatile uint64_t g_gow3_video_pictures; /* every decode call since the start (the renderer's dk_video_diag, A231) */
void pcrt_video_offload(void (*fn)(void *), void *arg) {
    g_gow3_video_pictures++;
    Host *h = host_self();
    const uint64_t t0 = now_ns();
    if (s_video_q.started && h && h->cur && s_lock_owner != h) offload_run(&s_video_q, fn, arg);
    else fn(arg);
    const uint64_t t1 = now_ns();
    s_video_pictures++;
    s_video_ns += t1 - t0;
    if (!s_video_since) s_video_since = t1;
    if (t1 - s_video_since >= 10000000000ull && g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[VIDEO] 10 s: %llu chamadas de decodificacao, %.1f ms em media cada (%s)\n",
                (unsigned long long)s_video_pictures, s_video_pictures ? s_video_ns / 1e6 / s_video_pictures : 0.0,
                s_video_q.started ? "nucleo 3" : "na thread do jogo");
        gow3_log_flush();
        s_video_pictures = s_video_ns = 0;
        s_video_since = t1;
    }
}

void pcrt_ajm_offload(void (*fn)(void *), void *arg, unsigned jobs) {
    Host *h = host_self();
    const uint64_t t0 = now_ns();
    const int min = g_ajm_async_min;
    const int sent = s_ajm_q.started && min > 0 && jobs >= (unsigned)min && h && h->cur && s_lock_owner != h;
    if (sent) offload_run(&s_ajm_q, fn, arg);
    else fn(arg);
    const uint64_t t1 = now_ns();
    /* statistics, roughly (several hosts may count at once): every 10 s in the log */
    s_ajm_batches++;
    s_ajm_jobs += jobs;
    if (sent) {
        s_ajm_sent++;
        s_ajm_wait_ns += t1 - t0;
        if (t1 - t0 > s_ajm_wait_max_ns) s_ajm_wait_max_ns = t1 - t0;
    } else {
        s_ajm_local_ns += t1 - t0;
    }
    if (!s_ajm_since) s_ajm_since = t1;
    if (t1 - s_ajm_since >= 10000000000ull) {
        const double s = (double)(t1 - s_ajm_since) / 1e9;
        static uint64_t last_busy, last_frames, last_chans;
        const uint64_t busy = s_ajm_q.busy_ns;
        uint64_t frames, chans;
        pcrt_ajm_frames(&frames, &chans);
        char line[400];
        snprintf(line, sizeof(line),
                 "[AUDIO] ajm %.0f s: %.0f lotes/s, %.0f jobs/s; na thread do jogo %.1f ms/s; enviados %.0f/s, decodificacao no nucleo %d %.1f ms/s, "
                 "espera media %.0f us, maior %.1f ms (ajmasync %d); ATRAC9 %.0f quadros/s, %.0f quadros x canais/s",
                 s, (double)s_ajm_batches / s, (double)s_ajm_jobs / s, (double)s_ajm_local_ns / 1e6 / s, (double)s_ajm_sent / s,
                 s_ajm_core, (double)(busy - last_busy) / 1e6 / s, s_ajm_sent ? (double)s_ajm_wait_ns / 1e3 / (double)s_ajm_sent : 0.0,
                 (double)s_ajm_wait_max_ns / 1e6, min, (double)(frames - last_frames) / s, (double)(chans - last_chans) / s);
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "%s\n", line);
            gow3_log_flush();
        }
        extern void gpu_live_note(const char *prefix, const char *message); /* gpu_gl.c: live.txt */
        gpu_live_note("", line);
        last_busy = busy;
        last_frames = frames;
        last_chans = chans;
        s_ajm_batches = s_ajm_jobs = s_ajm_sent = s_ajm_wait_ns = s_ajm_wait_max_ns = s_ajm_local_ns = 0;
        s_ajm_since = t1;
    }
}

/* A short host wait that leaves the core to other guest threads when called from one */
void hle_sleep_ns(uint64_t ns) {
    Host *h = host_self();
    if (!h || !h->cur || s_lock_owner != h) {
        svcSleepThread((s64)ns);
        return;
    }
    const uint64_t deadline = now_ns() + ns;
    while (wait_on(&k_sleep_obj, deadline)) {
    }
}


bool hle_thread_wait(uint64_t deadline_ns) { return wait_change(deadline_ns); }
void hle_thread_wake_all(void) { wake_all(); }
uint64_t hle_now_ns(void) { return now_ns(); }

static uint64_t deadline_after_us(uint64_t usec) { return now_ns() + usec * 1000ULL; }

static void setup_tls(GuestThread *t) {
    uint64_t align = s_tls.main_tls_align ? s_tls.main_tls_align : 16;
    uint64_t off = (s_tls.main_tls_memsz + align - 1) & ~(align - 1);
    size_t total = off + 0x100;
    t->tls_block = memalign(64, (total + 63) & ~(size_t)63);
    memset(t->tls_block, 0, total);
    if (s_tls.main_tls_filesz)
        memcpy(t->tls_block, (const void*)(uintptr_t)(t->ctx->image_base + s_tls.main_tls_image), s_tls.main_tls_filesz);
    static uint64_t dtv[3];
    t->tcb = (uint64_t*)(t->tls_block + off);
    t->tcb[0] = (uint64_t)(uintptr_t)t->tcb; /* tcb_self: fs:0 */
    t->tcb[1] = (uint64_t)(uintptr_t)dtv;
    t->tcb[2] = (uint64_t)(uintptr_t)t;
    /* PS4 code reads the TCB through fs; the PC toolchain that built boot-linked.bin moved
     * those accesses to gs (Linux keeps fs for the host), so both bases point at it */
    t->ctx->fs_base = (uint64_t)(uintptr_t)t->tcb;
    t->ctx->gs_base = t->ctx->fs_base;
}

/* The calling host thread runs the main guest thread (pinned to it: main.c continues on this
 * thread when the game returns); `hosts` host threads run guest threads in total. */
void hle_thread_init_main(X64Ctx *ctx, const HleTlsInfo *tls, int hosts) {
    s_tls = *tls;
    mutexInit(&s_lock);
    condvarInit(&s_cv);
    for (int i = 0; i < MAX_HOSTS; i++) condvarInit(&s_hosts[i].cv), s_hosts[i].wait_cv = &s_cv;
    GuestThread *t = calloc(1, sizeof(*t));
    t->ctx = ctx;
    t->prio = DEFAULT_PRIO;
    t->affinity = 0x7f;
    t->state = T_READY;
    t->pin = 0;
    t->on_cpu = 1;
    snprintf(t->name, sizeof(t->name), "main");
    setup_tls(t);
    s_threads = t;
    s_main_thread = t;
    s_alive = 1;
    io_start();
    ajm_queue_start();

    s_host_count = hosts < 1 ? 1 : hosts > MAX_HOSTS ? MAX_HOSTS : hosts;
    {
        FILE *f = fopen("sdmc:/switch/gow3/workers_todos_hosts", "r");
        if (f) { fclose(f); s_workers_hosts = 0; }
    }
    Host *h0 = &s_hosts[0];
    h0->id = 0;
    h0->handle = envGetMainThreadHandle();
    h0->cur = t;
    t_host = h0;
    /* the main host thread's scheduler loop gets its own stack: the main guest thread keeps
     * running on the host's original one */
    h0->loop_stack = memalign(16, HOST_LOOP_STACK);
    memset(&h0->loop_regs, 0, sizeof(h0->loop_regs));
    h0->loop_regs.x[0] = (uint64_t)(uintptr_t)h0;
    h0->loop_regs.x[1] = (uint64_t)(uintptr_t)host_loop_entry;
    h0->loop_regs.x[11] = (uint64_t)(uintptr_t)coro_start;
    h0->loop_regs.sp = ((uint64_t)(uintptr_t)h0->loop_stack + HOST_LOOP_STACK) & ~15ULL;
    for (int i = 1; i < s_host_count; i++) {
        Host *h = &s_hosts[i];
        h->id = i;
        /* host 3 shares the system core: the lowest priority, time-sliced, so the system always gets it (A185) */
        if (R_FAILED(threadCreate(&h->thread, host_thread_main, h, NULL, HOST_LOOP_STACK, i == 3 ? 0x3B : 0x2C, i)) ||
            R_FAILED(threadStart(&h->thread))) {
            s_host_count = i;
            break;
        }
        h->handle = h->thread.handle;
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[THREAD] threads guest em %d nucleo(s)\n", s_host_count);
        gow3_log_flush();
    }
}

static void preempt(bool spinning) {
    Host *h = host_self();
    if (s_alive <= 1 || !h) return;
    /* look without the lock first: most of the time every runnable thread already has a host.
     * A thread that is not a worker gives the host only to another such thread, unless it is
     * spinning (waiting on something a worker may hold) */
    if (!spinning && s_main_keep && h->cur && h->cur == s_main_thread) return;
    /* the audio thread keeps its host for a slice after it was taken, never longer */
    #define RT_SLICE_NS 4000000ULL
    if (!spinning && s_urgent_on && h->cur && h->cur->rt && now_ns() - h->cur->run_since < RT_SLICE_NS) return;
    const int mode = s_sched_mode;
    const bool any = spinning || (h->cur && h->cur->low) || mode == 2;
    const int cur_prio = h->cur ? h->cur->prio : 0x7fffffff;
    uint64_t now = now_ns();
    bool other = false;
    for (GuestThread *t = s_threads; t && !other; t = t->next)
        other = t != h->cur && !t->on_cpu && may_take(t, h) &&
                (mode == 3 ? (spinning || t->prio <= cur_prio) : (any || !t->low)) &&
                (t->state == T_READY || (t->state == T_WAITING && t->wake_at && now >= t->wake_at));
    if (!other) return;
    /* only when the lock is free: waiting on it just to hand the host over cost the main thread
     * more than the yield gives (log 209: main standing on the lock inside f_0x1a5e30's spin, the
     * wait for its workers' jobs); a spin loop comes back here every 4096 turns */
    if (s_lock_owner != h) {
        if (!mutexTryLock(&s_lock)) return;
        s_lock_owner = h;
        h->depth = 1;
        lock_taken(HLE_SITE_SCHED, 0);
    } else {
        h->depth++;
    }
    h->yield_any = spinning;
    yield_now();
    h = host_self();
    h->yield_any = 0;
    hle_unlock();
}

/* live_cmd "pin <name prefix> <host|-1>" (log 214): the threads whose name starts with the prefix
 * run only on that host (-1: any). The GPU thread shares core 1 with host 1 above its priority and
 * stops it 25-35 ms a frame; the main thread has always been on host 0. Returns how many matched. */
int hle_thread_pin(const char *prefix, int host) {
    if (!prefix || !prefix[0] || host >= s_host_count) return 0;
    const size_t n = strlen(prefix);
    int matched = 0;
    mutexLock(&s_lock);
    for (GuestThread *t = s_threads; t; t = t->next)
        if (t->state != T_DONE && !strncmp(t->name, prefix, n)) { t->pin = host < 0 ? -1 : host; matched++; }
    mutexUnlock(&s_lock);
    return matched;
}

/* live_cmd "hosts <name prefix> <mask>" (A188): the threads whose name starts with the prefix run only on the hosts
 * of the mask (bit per host; 0: any). For the game's workers 5 = hosts 0 and 2: host 1 shares core 1 with the GPU
 * thread, which stops it for tens of ms while it records, and a worker holding a parallel-for item there kept main
 * spinning (the opening fight: ~24% of main). On host 0 they run while main waits for them (its spin yields). */
int hle_thread_hosts(const char *prefix, uint32_t mask) {
    if (!prefix || !prefix[0]) return 0;
    const size_t n = strlen(prefix);
    int matched = 0;
    mutexLock(&s_lock);
    for (GuestThread *t = s_threads; t; t = t->next)
        if (t->state != T_DONE && !strncmp(t->name, prefix, n)) { t->hosts = mask & ((1u << s_host_count) - 1); matched++; }
    mutexUnlock(&s_lock);
    return matched;
}

/* "name=prio ..." of the guest threads, for the watchdog; 0 when the lock is busy (it never waits) */
int hle_thread_prio_report(char *buf, size_t size) {
    if (!size || !mutexTryLock(&s_lock)) return 0;
    size_t at = 0;
    buf[0] = 0;
    for (GuestThread *t = s_threads; t && at + 48 < size; t = t->next)
        if (t->state != T_DONE)
            at += (size_t)snprintf(buf + at, size - at, " %s=%d%s%s", t->name, t->prio, t->low ? "(w)" : "", t->rt ? "(rt)" : "");
    if (at + 48 < size) {
        int pinned = 0;
        for (GuestThread *t = s_threads; t; t = t->next) pinned += t->state != T_DONE && t->pin >= 0;
        at += (size_t)snprintf(buf + at, size - at, " | fixas em host: %d", pinned);
    }
    mutexUnlock(&s_lock);
    return 1;
}

/* From guest code (x64_dispatch): let other runnable threads take this host for a while */
void hle_thread_preempt(void) { preempt(false); }

/* From guest code once g_hle_urgent_tick is due: hand this host to the urgent thread now (the
 * host loop takes it first); waits for the lock, which is held only briefly */
void hle_thread_preempt_urgent(void) {
    Host *h = host_self();
    if (!s_urgent_on || s_alive <= 1 || !h || !h->cur || h->cur->rt) return;
    const uint64_t now = now_ns();
    bool due = false;
    for (GuestThread *t = s_threads; t && !due; t = t->next)
        due = t->rt && !t->on_cpu && may_take(t, h) &&
              (t->state == T_READY || (t->urgent && t->state == T_WAITING && t->wake_at && now >= t->wake_at));
    if (!due) { g_hle_urgent_tick = 0; return; }
    if (s_lock_owner != h) {
        mutexLock(&s_lock);
        s_lock_owner = h;
        h->depth = 1;
        lock_taken(HLE_SITE_SCHED, 0);
    } else {
        h->depth++;
    }
    h->yield_any = 0;
    yield_now();
    hle_unlock();
}
/* From a spin loop's back-edge (x64_spin_yield) */
void hle_thread_preempt_spin(void) { preempt(true); }

/* Run guest code at `target` (absolute) from inside an HLE call and come back. */
static void guest_call_nested(X64Ctx *ctx, uint64_t target) {
    uint64_t saved_rsp = ctx->rsp, saved_rip = ctx->rip;
    ctx->rsp = (ctx->rsp - 128) & ~15ULL;
    ctx->rsp -= 8;
    *(uint64_t*)(uintptr_t)ctx->rsp = 0xDEADBEEFULL;
    x64_dispatch(ctx, target);
    ctx->rsp = saved_rsp;
    ctx->rip = saved_rip;
}

/* Entered from a host loop with the HLE lock held; guest code runs without it */
static void coro_main(GuestThread *t) {
    s_stats.running++;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[THREAD] '%s' iniciou (entry=0x%llx)\n", t->name,
                (unsigned long long)(t->entry - t->ctx->image_base));
        gow3_log_flush();
    }
    hle_unlock();
    if (setjmp(t->exit_jump) == 0) {
        t->ctx->rdi = t->arg;
        x64_call(t->ctx, t->entry - t->ctx->image_base);
        t->result = t->ctx->rax;
    }
    /* back under the lock at depth 1 (scePthreadExit jumps here from inside an HLE call) */
    hle_lock();
    host_self()->depth = 1;
    t->finished = 1;
    t->state = T_DONE;
    s_alive--;
    s_stats.running--;
    s_stats.exited++;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[THREAD] '%s' terminou\n", t->name);
        gow3_log_flush();
    }
    wake_all();
    switch_out(); /* never comes back: this thread is never ready again */
}

static ThreadAttr *attr_of(uint64_t slot) {
    if (!slot) return NULL;
    ThreadAttr *a = (ThreadAttr*)(uintptr_t)*(uint64_t*)(uintptr_t)slot;
    return (a && a->magic == ATTR_MAGIC) ? a : NULL;
}

static uint64_t attr_init(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    ThreadAttr *a = calloc(1, sizeof(*a));
    if (!a) return ERR(ENOMEM);
    *a = (ThreadAttr){ATTR_MAGIC, 0, 1, DEFAULT_PRIO, 0, DEFAULT_GUEST_STACK, 0x7f};
    *(uint64_t*)(uintptr_t)ctx->rdi = (uint64_t)(uintptr_t)a;
    return 0;
}
static uint64_t attr_destroy(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->magic = 0;
    free(a);
    *(uint64_t*)(uintptr_t)ctx->rdi = 0;
    return 0;
}
static uint64_t attr_set_stack(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->stack = ctx->rsi < 0x4000 ? 0x4000 : ctx->rsi;
    return 0;
}
static uint64_t attr_set_detach(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->detached = (int)ctx->rsi;
    return 0;
}
static uint64_t attr_set_policy(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->policy = (int)ctx->rsi;
    return 0;
}
static uint64_t attr_set_inherit(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->inherit = (int)ctx->rsi;
    return 0;
}
static uint64_t attr_set_param(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a || !ctx->rsi) return ERR(EINVAL);
    a->prio = *(const int32_t*)(uintptr_t)ctx->rsi;
    return 0;
}
static uint64_t attr_set_affinity(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a) return ERR(EINVAL);
    a->affinity = ctx->rsi;
    return 0;
}
static uint64_t attr_get_affinity(X64Ctx *ctx) {
    ThreadAttr *a = attr_of(ctx->rdi);
    if (!a || !ctx->rsi) return ERR(EINVAL);
    *(uint64_t*)(uintptr_t)ctx->rsi = a->affinity;
    return 0;
}
static uint64_t attr_get(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t || !ctx->rsi) return ERR(EINVAL);
    ThreadAttr *a = calloc(1, sizeof(*a));
    if (!a) return ERR(ENOMEM);
    *a = (ThreadAttr){ATTR_MAGIC, t->detached, 1, t->prio, 0, DEFAULT_GUEST_STACK, t->affinity};
    *(uint64_t*)(uintptr_t)ctx->rsi = (uint64_t)(uintptr_t)a;
    return 0;
}

static uint64_t thread_create(X64Ctx *ctx) {
    uint64_t out = ctx->rdi, entry = ctx->rdx, argument = ctx->rcx;
    const char *name = (const char*)(uintptr_t)ctx->r8;
    ThreadAttr *a = attr_of(ctx->rsi);
    if (!out || !entry) return ERR(EINVAL);
    GuestThread *t = calloc(1, sizeof(*t));
    if (!t) return ERR(ENOMEM);
    uint64_t stack = a ? a->stack : DEFAULT_GUEST_STACK;
    t->guest_stack = memalign(64, stack);
    if (!t->guest_stack) { free(t); return ERR(ENOMEM); }
    t->ctx = &t->own_ctx;
    x64_ctx_init(t->ctx, ctx->image_base, t->guest_stack, stack);
    t->ctx->dispatch_table = ctx->dispatch_table;
    t->ctx->dispatch_count = ctx->dispatch_count;
    t->entry = entry;
    t->arg = argument;
    t->detached = a ? a->detached : 0;
    t->prio = a ? a->prio : DEFAULT_PRIO;
    t->affinity = a ? a->affinity : 0x7f;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "thread");
    /* the five job workers take their queue with a bare spinlock: given the host first, they
     * spin while the lock holder or the main, sound and file threads wait (SpartanPort #813:
     * workers below normal priority, 4-thread PCs 19-32 -> 97-120 FPS) */
    t->low = !strncmp(t->name, "WorkerThread", 12);
    setup_tls(t);
    t->host_stack = memalign(16, HOST_STACK);
    if (!t->host_stack) {
        free(t->guest_stack); free(t->tls_block); free(t);
        return ERR(ENOMEM);
    }
    memset(&t->regs, 0, sizeof(t->regs));
    t->regs.x[0] = (uint64_t)(uintptr_t)t;          /* x19: argument */
    t->regs.x[1] = (uint64_t)(uintptr_t)coro_main;  /* x20: entry */
    t->regs.x[11] = (uint64_t)(uintptr_t)coro_start; /* x30: first "return" */
    t->regs.sp = ((uint64_t)(uintptr_t)t->host_stack + HOST_STACK) & ~15ULL;
    /* the audio thread on host 2, away from core 1 where the GPU thread stops host 1 for 25-35 ms
     * a frame (log 214: -56% audio faults); "pin brbDriver -1" lets it run anywhere again */
    t->pin = !strcmp(t->name, "brbDriver") && s_host_count > 2 ? 2 : -1;
    /* the game's workers on hosts 0 and 2 (A189): on host 1 the GPU thread (core 1, above the hosts' priority) stops
     * them while it records, with a parallel-for item in hand, and main spins (live A/B "hosts WorkerThread 7 | 5":
     * Hades view 18.2 -> 20.9 fps, opening fight 21.0 -> 21.9); sdmc:/switch/gow3/workers_todos_hosts: any host */
    if (s_host_count == 3 && !strncmp(t->name, "WorkerThread", 12) && s_workers_hosts) t->hosts = 5;
    t->state = T_READY;
    /* append after the creator so scheduling order follows creation order */
    GuestThread **tail = &s_threads;
    while (*tail) tail = &(*tail)->next;
    *tail = t;
    s_alive++;
    s_stats.created++;
    *(uint64_t*)(uintptr_t)out = (uint64_t)(uintptr_t)t;
    kick_all(); /* idle hosts can start it */
    return 0;
}

static uint64_t thread_self(X64Ctx *ctx) { (void)ctx; return (uint64_t)(uintptr_t)t_self; }

static uint64_t thread_join(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t) return ERR(ESRCH);
    if (t == t_self) return ERR(EDEADLK);
    while (!t->finished) wait_change(0);
    if (ctx->rsi) *(uint64_t*)(uintptr_t)ctx->rsi = t->result;
    return 0;
}

static uint64_t thread_detach(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t) return ERR(ESRCH);
    t->detached = 1;
    return 0;
}

static uint64_t thread_exit(X64Ctx *ctx) {
    GuestThread *t = t_self;
    t->result = ctx->rdi;
    if (t->ctx != &t->own_ctx) return 0; /* main thread: nothing to unwind to */
    longjmp(t->exit_jump, 1);
}

static uint64_t thread_yield(X64Ctx *ctx) {
    (void)ctx;
    yield_now();
    return 0;
}

static uint64_t thread_equal(X64Ctx *ctx) { return ctx->rdi == ctx->rsi; }

static uint64_t thread_get_prio(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t || !ctx->rsi) return ERR(EINVAL);
    *(int32_t*)(uintptr_t)ctx->rsi = __atomic_load_n(&t->prio, __ATOMIC_RELAXED);
    return 0;
}
static uint64_t thread_set_prio(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t) return ERR(ESRCH);
    __atomic_store_n(&t->prio, (int)ctx->rsi, __ATOMIC_RELAXED); /* lock-free (hle.c) */
    return 0;
}
static uint64_t thread_set_affinity(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t) return ERR(ESRCH);
    t->affinity = ctx->rsi;
    return 0;
}
static uint64_t thread_get_affinity(X64Ctx *ctx) {
    GuestThread *t = (GuestThread*)(uintptr_t)ctx->rdi;
    if (!t || !ctx->rsi) return ERR(EINVAL);
    *(uint64_t*)(uintptr_t)ctx->rsi = t->affinity;
    return 0;
}

static uint64_t kernel_usleep(X64Ctx *ctx) {
    uint64_t usec = (uint32_t)ctx->rdi;
    if (!usec) { yield_now(); return 0; }
    uint64_t deadline = deadline_after_us(usec);
    while (wait_on(&k_sleep_obj, deadline) && now_ns() < deadline) {}
    return 0;
}

/* __tls_get_addr(tls_index *): {module, offset}. Module 1 is the executable's static TLS. */
static uint64_t tls_get_addr(X64Ctx *ctx) {
    const uint64_t *index = (const uint64_t*)(uintptr_t)ctx->rdi;
    GuestThread *t = t_self;
    if (!index || !t) return 0;
    uint64_t module = index[0], offset = index[1];
    if (module == 1) {
        uint64_t align = s_tls.main_tls_align ? s_tls.main_tls_align : 16;
        uint64_t off = (s_tls.main_tls_memsz + align - 1) & ~(align - 1);
        return (uint64_t)(uintptr_t)t->tcb - off + offset;
    }
    if (module >= 8 || !s_tls.module_tls[module].memsz) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[TLS] modulo %llu desconhecido (offset 0x%llx)\n",
                    (unsigned long long)module, (unsigned long long)offset);
            gow3_log_flush();
        }
        return 0;
    }
    if (!t->module_tls[module]) {
        uint8_t *b = calloc(1, s_tls.module_tls[module].memsz);
        if (s_tls.module_tls[module].filesz)
            memcpy(b, (const void*)(uintptr_t)(ctx->image_base + s_tls.module_tls[module].image), s_tls.module_tls[module].filesz);
        t->module_tls[module] = b;
    }
    return (uint64_t)(uintptr_t)t->module_tls[module] + offset;
}

/* ------------------------------------------------------------------------------------------
 * Mutexes (handles are pointers stored in the guest's ScePthreadMutex; 0/1 = static initializer,
 * 2 = destroyed)
 * ------------------------------------------------------------------------------------------ */

enum { MUTEX_ERRORCHECK = 1, MUTEX_RECURSIVE = 2, MUTEX_NORMAL = 3, MUTEX_ADAPTIVE = 4 };

typedef struct { int type; } MutexAttr;
/* owner and waiters are atomics: lock/unlock without contention run without the HLE lock */
typedef struct { uint32_t magic; int type; GuestThread *owner; int count; int waiters; } GMutex;
#define MUTEX_MAGIC 0x4d555458u

static uint64_t mutexattr_init(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    MutexAttr *a = calloc(1, sizeof(*a));
    if (!a) return ERR(ENOMEM);
    a->type = MUTEX_ERRORCHECK;
    *(uint64_t*)(uintptr_t)ctx->rdi = (uint64_t)(uintptr_t)a;
    return 0;
}
static uint64_t mutexattr_settype(X64Ctx *ctx) {
    MutexAttr *a = ctx->rdi ? (MutexAttr*)(uintptr_t)*(uint64_t*)(uintptr_t)ctx->rdi : NULL;
    int type = (int)ctx->rsi;
    if (!a || type < 1 || type > 4) return ERR(EINVAL);
    a->type = type;
    return 0;
}
static uint64_t mutexattr_setprotocol(X64Ctx *ctx) {
    if (!ctx->rdi || (int)ctx->rsi < 0 || (int)ctx->rsi > 2) return ERR(EINVAL);
    return 0;
}
static uint64_t mutexattr_destroy(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    free((void*)(uintptr_t)*(uint64_t*)(uintptr_t)ctx->rdi);
    *(uint64_t*)(uintptr_t)ctx->rdi = 0;
    return 0;
}

static GMutex *new_mutex(int type) {
    GMutex *m = calloc(1, sizeof(*m));
    if (m) { m->magic = MUTEX_MAGIC; m->type = type; }
    return m;
}

static uint64_t mutex_init(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    MutexAttr *a = ctx->rsi ? (MutexAttr*)(uintptr_t)*(uint64_t*)(uintptr_t)ctx->rsi : NULL;
    GMutex *m = new_mutex(a ? a->type : MUTEX_ERRORCHECK);
    if (!m) return ERR(ENOMEM);
    *(uint64_t*)(uintptr_t)ctx->rdi = (uint64_t)(uintptr_t)m;
    return 0;
}

static GMutex *mutex_of(uint64_t slot, uint64_t *err) {
    if (!slot) { *err = ERR(EINVAL); return NULL; }
    uint64_t v = __atomic_load_n((uint64_t*)(uintptr_t)slot, __ATOMIC_ACQUIRE);
    if (v == 2) { *err = ERR(EINVAL); return NULL; }
    if (v < 2) {
        /* static initializer: the first thread to install its mutex wins */
        GMutex *m = new_mutex(MUTEX_ERRORCHECK);
        if (!m) { *err = ERR(ENOMEM); return NULL; }
        if (!__atomic_compare_exchange_n((uint64_t*)(uintptr_t)slot, &v, (uint64_t)(uintptr_t)m, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            free(m);
            if (v == 2) { *err = ERR(EINVAL); return NULL; }
            m = (GMutex*)(uintptr_t)v;
            if (m->magic != MUTEX_MAGIC) { *err = ERR(EINVAL); return NULL; }
        }
        return m;
    }
    GMutex *m = (GMutex*)(uintptr_t)v;
    if (m->magic != MUTEX_MAGIC) { *err = ERR(EINVAL); return NULL; }
    return m;
}

static bool mutex_try_take(GMutex *m, GuestThread *self) {
    GuestThread *expected = NULL;
    return __atomic_compare_exchange_n(&m->owner, &expected, self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* Without the HLE lock when the mutex is free; contended waits take it (wait_change needs it) */
static uint64_t mutex_acquire(GMutex *m, bool block) {
    GuestThread *self = t_self;
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
        if (m->type == MUTEX_RECURSIVE) { m->count++; return 0; }
        return block ? ERR(EDEADLK) : ERR(EBUSY);
    }
    if (!mutex_try_take(m, self)) {
        if (!block) return ERR(EBUSY);
        hle_lock();
        __atomic_fetch_add(&m->waiters, 1, __ATOMIC_SEQ_CST);
        /* an unlock that missed the waiter count is caught by this retry (seq_cst on both) */
        while (!mutex_try_take(m, self)) wait_on(m, 0);
        __atomic_fetch_sub(&m->waiters, 1, __ATOMIC_SEQ_CST);
        hle_unlock();
    }
    m->count = 1;
    return 0;
}

/* Lock may or may not be held */
static void mutex_release(GMutex *m) {
    __atomic_store_n(&m->owner, NULL, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&m->waiters, __ATOMIC_SEQ_CST)) {
        hle_lock();
        wake_obj(m);
        hle_unlock();
    }
}

static uint64_t mutex_lock(X64Ctx *ctx) {
    uint64_t err = 0;
    GMutex *m = mutex_of(ctx->rdi, &err);
    return m ? mutex_acquire(m, true) : err;
}
static uint64_t mutex_trylock(X64Ctx *ctx) {
    uint64_t err = 0;
    GMutex *m = mutex_of(ctx->rdi, &err);
    return m ? mutex_acquire(m, false) : err;
}
static uint64_t mutex_unlock(X64Ctx *ctx) {
    uint64_t err = 0;
    GMutex *m = mutex_of(ctx->rdi, &err);
    if (!m) return err;
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != t_self) return ERR(EPERM);
    if (--m->count == 0) mutex_release(m);
    return 0;
}
static uint64_t mutex_destroy(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    uint64_t v = *(uint64_t*)(uintptr_t)ctx->rdi;
    if (v == 2) return ERR(EINVAL);
    if (v < 2) return 0;
    GMutex *m = (GMutex*)(uintptr_t)v;
    if (__atomic_load_n(&m->owner, __ATOMIC_ACQUIRE)) return ERR(EBUSY);
    m->magic = 0;
    free(m);
    *(uint64_t*)(uintptr_t)ctx->rdi = 2;
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Condition variables
 * ------------------------------------------------------------------------------------------ */

typedef struct { uint32_t magic; int waiters, signals; } GCond;
#define COND_MAGIC 0x434f4e44u

static GCond *cond_of(uint64_t slot) {
    if (!slot) return NULL;
    uint64_t v = *(uint64_t*)(uintptr_t)slot;
    if (v < 2) {
        GCond *c = calloc(1, sizeof(*c));
        if (!c) return NULL;
        c->magic = COND_MAGIC;
        *(uint64_t*)(uintptr_t)slot = (uint64_t)(uintptr_t)c;
        return c;
    }
    GCond *c = (GCond*)(uintptr_t)v;
    return c->magic == COND_MAGIC ? c : NULL;
}

static uint64_t cond_init(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    *(uint64_t*)(uintptr_t)ctx->rdi = 0;
    return cond_of(ctx->rdi) ? 0 : ERR(ENOMEM);
}
static uint64_t cond_destroy(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    uint64_t v = *(uint64_t*)(uintptr_t)ctx->rdi;
    if (v >= 2) { GCond *c = (GCond*)(uintptr_t)v; c->magic = 0; free(c); }
    *(uint64_t*)(uintptr_t)ctx->rdi = 2;
    return 0;
}

static uint64_t cond_wait_common(X64Ctx *ctx, uint64_t deadline) {
    GCond *c = cond_of(ctx->rdi);
    uint64_t err = 0;
    GMutex *m = mutex_of(ctx->rsi, &err);
    if (!c || !m) return err ? err : ERR(EINVAL);
    GuestThread *self = t_self;
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self) return ERR(EPERM);
    int saved = m->count;
    m->count = 0;
    c->waiters++;
    mutex_release(m);
    uint64_t result = 0;
    while (!c->signals) {
        if (!wait_on(c, deadline)) { result = ERR(ETIMEDOUT); break; }
    }
    if (!result) c->signals--;
    c->waiters--;
    __atomic_fetch_add(&m->waiters, 1, __ATOMIC_SEQ_CST);
    while (!mutex_try_take(m, self)) wait_on(m, 0);
    __atomic_fetch_sub(&m->waiters, 1, __ATOMIC_SEQ_CST);
    m->count = saved;
    return result;
}
static uint64_t cond_wait(X64Ctx *ctx) { return cond_wait_common(ctx, 0); }
static uint64_t cond_timedwait(X64Ctx *ctx) { return cond_wait_common(ctx, deadline_after_us((uint32_t)ctx->rdx)); }
static uint64_t cond_signal(X64Ctx *ctx) {
    GCond *c = cond_of(ctx->rdi);
    if (!c) return ERR(EINVAL);
    if (c->waiters > c->signals) { c->signals++; wake_obj(c); }
    return 0;
}
static uint64_t cond_broadcast(X64Ctx *ctx) {
    GCond *c = cond_of(ctx->rdi);
    if (!c) return ERR(EINVAL);
    if (c->waiters > c->signals) { c->signals = c->waiters; wake_obj(c); }
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Reader/writer locks
 * ------------------------------------------------------------------------------------------ */

typedef struct { uint32_t magic; int readers; GuestThread *writer; } GRwlock;
#define RW_MAGIC 0x52574c4bu

static GRwlock *rw_of(uint64_t slot) {
    if (!slot) return NULL;
    uint64_t v = *(uint64_t*)(uintptr_t)slot;
    if (v < 2) {
        GRwlock *r = calloc(1, sizeof(*r));
        if (!r) return NULL;
        r->magic = RW_MAGIC;
        *(uint64_t*)(uintptr_t)slot = (uint64_t)(uintptr_t)r;
        return r;
    }
    GRwlock *r = (GRwlock*)(uintptr_t)v;
    return r->magic == RW_MAGIC ? r : NULL;
}
static uint64_t rw_init(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    *(uint64_t*)(uintptr_t)ctx->rdi = 0;
    return rw_of(ctx->rdi) ? 0 : ERR(ENOMEM);
}
static uint64_t rw_destroy(X64Ctx *ctx) {
    if (!ctx->rdi) return ERR(EINVAL);
    uint64_t v = *(uint64_t*)(uintptr_t)ctx->rdi;
    if (v >= 2) { GRwlock *r = (GRwlock*)(uintptr_t)v; r->magic = 0; free(r); }
    *(uint64_t*)(uintptr_t)ctx->rdi = 2;
    return 0;
}
static uint64_t rw_read(X64Ctx *ctx, bool block) {
    GRwlock *r = rw_of(ctx->rdi);
    if (!r) return ERR(EINVAL);
    while (r->writer) {
        if (r->writer == t_self) return ERR(EDEADLK);
        if (!block) return ERR(EBUSY);
        wait_on(r, 0);
    }
    r->readers++;
    return 0;
}
static uint64_t rw_write(X64Ctx *ctx, bool block) {
    GRwlock *r = rw_of(ctx->rdi);
    if (!r) return ERR(EINVAL);
    while (r->writer || r->readers) {
        if (r->writer == t_self) return ERR(EDEADLK);
        if (!block) return ERR(EBUSY);
        wait_on(r, 0);
    }
    r->writer = t_self;
    return 0;
}
static uint64_t rw_rdlock(X64Ctx *ctx) { return rw_read(ctx, true); }
static uint64_t rw_tryrdlock(X64Ctx *ctx) { return rw_read(ctx, false); }
static uint64_t rw_wrlock(X64Ctx *ctx) { return rw_write(ctx, true); }
static uint64_t rw_trywrlock(X64Ctx *ctx) { return rw_write(ctx, false); }
static uint64_t rw_unlock(X64Ctx *ctx) {
    GRwlock *r = rw_of(ctx->rdi);
    if (!r) return ERR(EINVAL);
    if (r->writer == t_self) r->writer = NULL;
    else if (r->readers > 0) r->readers--;
    else return ERR(EPERM);
    wake_obj(r);
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Semaphores (sceKernel*Sema), once, thread-specific keys
 * ------------------------------------------------------------------------------------------ */

/* A253: count and waiters atomic; wait and signal without the HLE lock when nobody has to sleep or be woken (the
 * mutexes' scheme): in the fights the job system's semaphores (~4600 signals and waits a second) stood ~50 ms/s on
 * the lock, the main thread among them */
typedef struct { int used; int32_t count, max, waiters; } Sema;
#define MAX_SEMAS 256
static Sema s_semas[MAX_SEMAS];

static uint64_t sema_create(X64Ctx *ctx) {
    int32_t initial = (int32_t)ctx->rcx, maximum = (int32_t)ctx->r8;
    if (!ctx->rdi || initial < 0 || maximum <= 0 || initial > maximum) return ERR(EINVAL);
    for (int i = 1; i < MAX_SEMAS; i++) {
        if (!s_semas[i].used) {
            s_semas[i] = (Sema){1, initial, maximum, 0};
            *(uint32_t*)(uintptr_t)ctx->rdi = (uint32_t)i;
            return 0;
        }
    }
    return ERR(ENOMEM);
}
static Sema *sema_of(uint64_t id) { return (id > 0 && id < MAX_SEMAS && s_semas[id].used) ? &s_semas[id] : NULL; }
static bool sema_try_take(Sema *s, int32_t need) {
    int32_t c = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    while (c >= need)
        if (__atomic_compare_exchange_n(&s->count, &c, c - need, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return true;
    return false;
}
/* live_cmd "semalock 1": the whole call under the HLE lock, as before A253 (for A/B) */
volatile int g_sema_locked = 0;
/* Without the HLE lock (hle.c s_lockfree_nids) unless it has to wait */
static uint64_t sema_wait_impl(X64Ctx *ctx) {
    Sema *s = sema_of((uint32_t)ctx->rdi);
    int32_t need = (int32_t)ctx->rsi;
    uint32_t *timeout = (uint32_t*)(uintptr_t)ctx->rdx;
    if (!s) return ERR(ESRCH);
    if (need <= 0 || need > s->max) return ERR(EINVAL);
    if (sema_try_take(s, need)) return 0; /* the timeout left as it was: no time passed */
    uint64_t deadline = timeout ? deadline_after_us(*timeout) : 0, result = 0;
    hle_lock();
    __atomic_fetch_add(&s->waiters, 1, __ATOMIC_SEQ_CST);
    /* a signal that missed the waiter count is caught by this retry (seq_cst on both sides) */
    while (!sema_try_take(s, need)) {
        if (!timeout) {
            wait_on(s, 0);
        } else if (!wait_on(s, deadline)) {
            if (sema_try_take(s, need)) break;
            *timeout = 0;
            result = ERR(ETIMEDOUT);
            break;
        }
    }
    __atomic_fetch_sub(&s->waiters, 1, __ATOMIC_SEQ_CST);
    hle_unlock();
    if (!result && timeout) {
        uint64_t now = now_ns();
        *timeout = now < deadline ? (uint32_t)((deadline - now) / 1000) : 0;
    }
    return result;
}
static uint64_t sema_signal_impl(X64Ctx *ctx) {
    Sema *s = sema_of((uint32_t)ctx->rdi);
    int32_t n = (int32_t)ctx->rsi;
    if (!s) return ERR(ESRCH);
    int32_t c = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    do {
        if (n <= 0 || n > s->max - c) return ERR(EINVAL);
    } while (!__atomic_compare_exchange_n(&s->count, &c, c + n, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    if (__atomic_load_n(&s->waiters, __ATOMIC_SEQ_CST)) {
        hle_lock();
        wake_obj(s);
        hle_unlock();
    }
    return 0;
}
static uint64_t sema_wait(X64Ctx *ctx) {
    if (!g_sema_locked) return sema_wait_impl(ctx);
    hle_lock();
    const uint64_t r = sema_wait_impl(ctx);
    hle_unlock();
    return r;
}
static uint64_t sema_signal(X64Ctx *ctx) {
    if (!g_sema_locked) return sema_signal_impl(ctx);
    hle_lock();
    const uint64_t r = sema_signal_impl(ctx);
    hle_unlock();
    return r;
}

static uint64_t pthread_once(X64Ctx *ctx) {
    int32_t *state = (int32_t*)(uintptr_t)ctx->rdi;
    if (!state || !ctx->rsi) return ERR(EINVAL);
    if (*state == 0) {
        *state = 1;
        guest_call_nested(ctx, ctx->rsi);
    }
    return 0;
}

static uint64_t key_create(X64Ctx *ctx) {
    if (!ctx->rdi || s_next_key >= MAX_KEYS) return ERR(EINVAL + 13);
    *(uint32_t*)(uintptr_t)ctx->rdi = s_next_key++;
    return 0;
}
static uint64_t key_delete(X64Ctx *ctx) { (void)ctx; return 0; }
static uint64_t key_set(X64Ctx *ctx) {
    uint32_t key = (uint32_t)ctx->rdi;
    if (!key || key >= MAX_KEYS || !t_self) return ERR(EINVAL);
    t_self->specific[key] = ctx->rsi;
    return 0;
}
static uint64_t key_get(X64Ctx *ctx) {
    uint32_t key = (uint32_t)ctx->rdi;
    return (key && key < MAX_KEYS && t_self) ? t_self->specific[key] : 0;
}

/* Condition variable attributes carry nothing the cooperative scheduler uses */
static uint64_t condattr_ok(X64Ctx *ctx) { (void)ctx; return 0; }

const HleExport g_hle_thread_exports[] = {
    {"m5-2bsNfv7s#libkernel", condattr_ok}, /* scePthreadCondattrInit */
    {"waPcxYiR3WA#libkernel", condattr_ok}, /* scePthreadCondattrDestroy */
    {"vNe1w4diLCs#libkernel", tls_get_addr},
    {"aI+OeCz8xrQ#libkernel", thread_self},
    {"EotR8a3ASf4#libkernel", thread_self},
    {"6UgtwV+0zb4#libkernel", thread_create},
    {"onNY9Byn-W8#libkernel", thread_join},
    {"4qGrR6eoP9Y#libkernel", thread_detach},
    {"3kg7rT0NQIs#libkernel", thread_exit},
    {"T72hz6ffq08#libkernel", thread_yield},
    {"3PtV6p3QNX4#libkernel", thread_equal},
    {"1tKyG7RlMJo#libkernel", thread_get_prio},
    {"W0Hpm2X0uPE#libkernel", thread_set_prio},
    {"bt3CTBKmGyI#libkernel", thread_set_affinity},
    {"rcrVFJsQWRY#libkernel", thread_get_affinity},
    {"nsYoNRywwNg#libkernel", attr_init},
    {"62KCwEMmzcM#libkernel", attr_destroy},
    {"x1X76arYMxU#libkernel", attr_get},
    {"8+s5BzZjxSg#libkernel", attr_get_affinity},
    {"UTXzJbWhhTE#libkernel", attr_set_stack},
    {"-Wreprtu0Qs#libkernel", attr_set_detach},
    {"4+h9EzwKF4I#libkernel", attr_set_policy},
    {"DzES9hQF4f4#libkernel", attr_set_param},
    {"3qxgM4ezETA#libkernel", attr_set_affinity},
    {"eXbUSpEaTsA#libkernel", attr_set_inherit},
    {"1jfXLRVzisc#libkernel", kernel_usleep},
    {"F8bUHwAG284#libkernel", mutexattr_init},
    {"iMp8QpE+XO4#libkernel", mutexattr_settype},
    {"1FGvU0i9saQ#libkernel", mutexattr_setprotocol},
    {"smWEktiyyG0#libkernel", mutexattr_destroy},
    {"cmo1RIYva9o#libkernel", mutex_init},
    {"9UK1vLZQft4#libkernel", mutex_lock},
    {"upoVrzMHFeE#libkernel", mutex_trylock},
    {"tn3VlD0hG60#libkernel", mutex_unlock},
    {"2Of0f+3mhhE#libkernel", mutex_destroy},
    {"2Tb92quprl0#libkernel", cond_init},
    {"g+PZd2hiacg#libkernel", cond_destroy},
    {"WKAXJ4XBPQ4#libkernel", cond_wait},
    {"BmMjYxmew1w#libkernel", cond_timedwait},
    {"kDh-NfxgMtE#libkernel", cond_signal},
    {"JGgj7Uvrl+A#libkernel", cond_broadcast},
    {"6ULAa0fq4jA#libkernel", rw_init},
    {"BB+kb08Tl9A#libkernel", rw_destroy},
    {"Ox9i0c7L5w0#libkernel", rw_rdlock},
    {"XD3mDeybCnk#libkernel", rw_tryrdlock},
    {"mqdNorrB+gI#libkernel", rw_wrlock},
    {"bIHoZCTomsI#libkernel", rw_trywrlock},
    {"+L98PIbGttk#libkernel", rw_unlock},
    {"188x57JYp0g#libkernel", sema_create},
    {"Zxa0VhQVTsk#libkernel", sema_wait},
    {"4czppHBiriw#libkernel", sema_signal},
    {"14bOACANTBo#libkernel", pthread_once},
    {"geDaqgH9lTg#libkernel", key_create},
    {"PrdHuuDekhY#libkernel", key_delete},
    {"+BzXYkqYeLE#libkernel", key_set},
    {"eoht7mQOCmo#libkernel", key_get},
};
const uint64_t g_hle_thread_export_count = sizeof(g_hle_thread_exports) / sizeof(g_hle_thread_exports[0]);

X64Ctx *hle_thread_current_ctx(void) {
    Host *h = host_self();
    GuestThread *t = h ? h->cur : NULL;
    return t ? t->ctx : NULL;
}

uintptr_t hle_thread_host_stack_lo(void) {
    Host *h = host_self();
    GuestThread *t = h ? h->cur : NULL;
    return t && t->host_stack ? (uintptr_t)t->host_stack : 0;
}

/* For the profiler (another host thread): what each host runs */
int hle_host_count(void) { return s_host_count; }
uint32_t hle_host_handle(int i) { return s_hosts[i].handle; }
const char *hle_host_thread_name(int i) {
    GuestThread *t = s_hosts[i].cur;
    return s_hosts[i].idle || !t ? NULL : t->name;
}
/* the host stack of the guest thread a host runs (A198: the profiler walks main's frames there) */
int hle_host_stack_range(int i, uintptr_t *lo, uintptr_t *hi) {
    GuestThread *t = s_hosts[i].cur;
    if (s_hosts[i].idle || !t || !t->host_stack) return 0;
    *lo = (uintptr_t)t->host_stack;
    *hi = (uintptr_t)t->host_stack + HOST_STACK;
    return 1;
}
