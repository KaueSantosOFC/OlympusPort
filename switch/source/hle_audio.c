/* libSceAudioOut for the recompiled game (semantics of src/runtime_audio.c, the PC port).
 *
 * Ports follow the PS4 handle layout ((type << 16) | id | 0x20000000) and report a stereo
 * main output, which the BoomRangBuss driver requires. sceAudioOutOutput returns once per
 * buffer period on a steady clock like the hardware. On the Switch the first main (or BGM)
 * port is played through audout, downmixed to 16-bit stereo; other ports stay silent.
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "../include/hle_audio.h"

#ifdef __SWITCH__
#include <switch.h>
#include <malloc.h>
static uint64_t now_ns(void) { return armTicksToNs(armGetSystemTick()); }
#include "../include/hle.h"
/* Wait for the next buffer period without blocking the host thread: every guest thread runs on
 * it, so svcSleepThread here would stall the whole game once per audio buffer */
static uint64_t s_sleep_late_max_ns; /* worst wake-up lateness of the sleeps (log 214) */
static void sleep_ns(uint64_t ns, bool urgent) {
    uint64_t until = now_ns() + ns;
    hle_lock(); /* the sleep needs the scheduler's lock; sceAudioOutOutputs comes without it (A253b) */
    while (hle_thread_sleep(until, urgent) && now_ns() < until) {}
    hle_unlock();
    const uint64_t late = now_ns() - until;
    if ((int64_t)late > 0 && late > s_sleep_late_max_ns) s_sleep_late_max_ns = late;
}
#else
#include <time.h>
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
static void sleep_ns(uint64_t ns, bool urgent) { (void)urgent; struct timespec t = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)}; nanosleep(&t, NULL); }
#endif

#define PORTS 25
#define ERR_NOT_OPENED ((int32_t)0x80260001)
#define ERR_INVALID_PORT ((int32_t)0x80260003)
#define ERR_INVALID_POINTER ((int32_t)0x80260004)
#define ERR_PORT_FULL ((int32_t)0x80260005)
#define ERR_INVALID_SIZE ((int32_t)0x80260006)
#define ERR_INVALID_FORMAT ((int32_t)0x80260007)
#define ERR_INVALID_FREQ ((int32_t)0x80260008)
#define ERR_INVALID_VOLUME ((int32_t)0x80260009)
#define ERR_INVALID_TYPE ((int32_t)0x8026000A)
#define ERR_ALREADY_INIT ((int32_t)0x8026000E)
#define ERR_NOT_INIT ((int32_t)0x8026000F)
#define VOLUME_0DB 32768

typedef struct {
    int used, type, channels, frames, format;
    int32_t volume[8];
    uint64_t next_deadline_ns;
} Port;

typedef struct { uint16_t output; uint8_t channel, reserved; int16_t volume; uint16_t reroute; uint64_t flag, reserved64[2]; } PortState;
_Static_assert(sizeof(PortState) == 32, "AudioOut port state layout");

static Port s_ports[PORTS];
static AudioStats s_stats;
/* live_cmd "afade 0|1": the period after an underrun starts with a 1.3 ms fade-in, so the return
 * from the gap is not a step (half of the click) */
static volatile int s_sink_fade = 1;

#ifdef __SWITCH__
/* ---- audout sink: 16-bit stereo at 48 kHz, a small ring of buffers ---- */
#define SINK_BUFFERS 16 /* 85 ms of 256-frame periods (log 214) */
#define SINK_MAX_FRAMES 2048
static AudioOutBuffer s_sink_buf[SINK_BUFFERS];
static int s_sink_free[SINK_BUFFERS];
static int s_sink_state; /* 0 untried, 1 playing, -1 unavailable */
static int s_sink_port = -1;
static int s_sink_started; /* a buffer was queued once: an empty queue after that is an underrun */
/* the queue as it was right after the last hand-over (log 214): the pace estimates it from the clock
 * (the device plays one period per period) instead of asking audout several times a period; each
 * GetReleased is an IPC (svcSendSyncRequest was ~1.7% of the CPU in fights) */
static volatile int s_sink_mark_queued;
static volatile uint64_t s_sink_mark_ns;
static Mutex s_sink_lock;

/* lock held: take back what audout has played; returns how many buffers are still queued */
static int sink_collect(void) {
    AudioOutBuffer *released = NULL;
    u32 count = 0;
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count && released) {
        for (int i = 0; i < SINK_BUFFERS; i++) if (&s_sink_buf[i] == released) s_sink_free[i] = 1;
        released = NULL;
    }
    int queued = 0;
    for (int i = 0; i < SINK_BUFFERS; i++) queued += !s_sink_free[i];
    return queued;
}

static int sink_queued(void) {
    mutexLock(&s_sink_lock);
    const int q = s_sink_state == 1 ? sink_collect() : 0;
    mutexUnlock(&s_sink_lock);
    return q;
}

static void sink_init(void) {
    if (s_sink_state) return;
    s_sink_state = -1;
    s_stats.queued_min = 99;
    if (R_FAILED(audoutInitialize()) || R_FAILED(audoutStartAudioOut())) return;
    const size_t size = (SINK_MAX_FRAMES * 2 * sizeof(int16_t) + 0xfff) & ~(size_t)0xfff;
    for (int i = 0; i < SINK_BUFFERS; i++) {
        void *data = memalign(0x1000, size);
        if (!data) return;
        memset(data, 0, size);
        s_sink_buf[i].buffer = data;
        s_sink_buf[i].buffer_size = size;
        s_sink_free[i] = 1;
    }
    s_sink_state = 1;
}

static inline int16_t clamp16(float v) { return v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int16_t)v; }

/* One period of a port into the next free audout buffer (dropped when all are queued) */
static void sink_play(const Port *p, int format, const void *data) {
    mutexLock(&s_sink_lock);
    if (s_sink_state != 1) { mutexUnlock(&s_sink_lock); return; }
    const int queued = sink_collect();
    const int fade_in = queued == 0 && s_sink_started && s_sink_fade;
    if (queued == 0 && s_sink_started) s_stats.underruns++;
    if (s_sink_started) {
        extern volatile uint64_t g_ajm_batch_ns; /* runtime_ajm.c */
        static uint64_t last_ns, last_wait, last_ajm, last_lock;
        const uint64_t t = now_ns(), w = g_rt_wait_ns, aj = g_ajm_batch_ns, lk = g_rt_lock_ns;
        if (last_ns && t - last_ns > s_stats.gap_max_ns) {
            s_stats.gap_max_ns = t - last_ns;
            s_stats.gap_wait_ns = w - last_wait;
            s_stats.gap_wait_long_ns = g_rt_wait_longest_ns;
            s_stats.gap_wait_site = g_rt_wait_longest_site;
            s_stats.gap_ajm_ns = aj - last_ajm;
            s_stats.gap_lock_ns = lk - last_lock;
        }
        last_ns = t, last_wait = w, last_ajm = aj, last_lock = lk;
        g_rt_wait_longest_ns = 0;
        if (queued < s_stats.queued_min) s_stats.queued_min = queued;
        if (queued <= 1) s_stats.low_queue++;
    }
    int slot = -1;
    for (int i = 0; i < SINK_BUFFERS; i++) if (s_sink_free[i]) { slot = i; break; }
    if (slot < 0) s_stats.drops++;
    if (slot < 0 || p->frames > SINK_MAX_FRAMES) { mutexUnlock(&s_sink_lock); return; }
    int16_t *out = (int16_t *)s_sink_buf[slot].buffer;
    const int ch = p->channels, flt = format >= 3 && format != 6;
    const float vl = (float)p->volume[0] / VOLUME_0DB, vr = (float)p->volume[1] / VOLUME_0DB;
    for (int f = 0; f < p->frames; f++) {
        float c[8] = {0};
        for (int k = 0; k < ch; k++)
            c[k] = flt ? ((const float *)data)[f * ch + k] * 32767.f : (float)((const int16_t *)data)[f * ch + k];
        float l, r;
        if (ch == 1) l = r = c[0];
        else if (ch == 2) l = c[0], r = c[1];
        else l = c[0] + 0.7f * c[2] + 0.5f * (c[4] + c[6]), r = c[1] + 0.7f * c[2] + 0.5f * (c[5] + c[7]);
        const float g = fade_in && f < 64 ? (float)f / 64.0f : 1.0f;
        out[f * 2] = clamp16(l * vl * g);
        out[f * 2 + 1] = clamp16(r * vr * g);
    }
    s_sink_buf[slot].data_size = (u64)p->frames * 2 * sizeof(int16_t);
    s_sink_buf[slot].data_offset = 0;
    s_sink_buf[slot].next = NULL;
    if (R_SUCCEEDED(audoutAppendAudioOutBuffer(&s_sink_buf[slot]))) { s_sink_free[slot] = 0; s_sink_started = 1; }
    int now_queued = 0;
    for (int i = 0; i < SINK_BUFFERS; i++) now_queued += !s_sink_free[i];
    s_sink_mark_queued = now_queued;
    s_sink_mark_ns = now_ns();
    mutexUnlock(&s_sink_lock);
}
#else
static int sink_queued(void) { return 0; }
#endif
static int s_initialized;

const AudioStats *audio_stats(void) { return &s_stats; }
uint64_t audio_late_max_ns(void) {
#ifdef __SWITCH__
    return s_sleep_late_max_ns > s_stats.late_max_ns ? s_sleep_late_max_ns : s_stats.late_max_ns;
#else
    return s_stats.late_max_ns;
#endif
}
void audio_reset_late_max(void) {
#ifdef __SWITCH__
    s_sleep_late_max_ns = 0;
#endif
    s_stats.late_max_ns = 0;
    s_stats.gap_max_ns = 0;
    s_stats.queued_min = 99;
}
static volatile int s_sink_pace = 1, s_sink_target = 12; /* log 214: 64 ms queued, paced by audout (-65% faults against 32 ms) */
void audio_set_fade(int on) { s_sink_fade = on != 0; }
void audio_set_sink_pace(int on, int target) {
    s_sink_pace = on != 0;
    if (target >= 1 && target <= 14) s_sink_target = target;
}

static int port_range(int type, int *first, int *last) {
    switch (type) {
    case 0: *first = 0; *last = 7; return 1;      /* main */
    case 1: *first = 8; *last = 8; return 1;      /* bgm */
    case 2: *first = 9; *last = 12; return 1;     /* voice */
    case 3: *first = 13; *last = 16; return 1;    /* personal */
    case 4: *first = 17; *last = 20; return 1;    /* pad speaker */
    case 126: *first = 21; *last = 22; return 1;  /* audio3d */
    case 127: *first = 23; *last = 24; return 1;  /* aux */
    default: return 0;
    }
}

static Port *port_of(int32_t handle, int32_t *error) {
    int id = handle & 0xff;
    if ((handle & 0x3f000000) != 0x20000000 || id >= PORTS) { *error = ERR_INVALID_PORT; return NULL; }
    if (!s_ports[id].used) { *error = ERR_NOT_OPENED; return NULL; }
    return &s_ports[id];
}

int32_t audio_out_init(void) {
    int32_t r = s_initialized ? ERR_ALREADY_INIT : 0;
    s_initialized = 1;
    return r;
}

int32_t audio_out_open(int32_t user, int32_t type, int32_t index, uint32_t length, uint32_t freq, uint32_t param) {
    (void)user; (void)index;
    if (!s_initialized) return ERR_NOT_INIT;
    if (!length || length > 2048 || (length & 0xff)) return ERR_INVALID_SIZE;
    if (freq != 48000) return ERR_INVALID_FREQ;
    uint32_t format = param & 0xff;
    if (format > 7) return ERR_INVALID_FORMAT;
    int first, last;
    if (!port_range(type, &first, &last)) return ERR_INVALID_TYPE;
    static const int channels[8] = {1, 2, 8, 1, 2, 8, 8, 8};
    int id = -1;
    for (int i = first; i <= last; ++i) if (!s_ports[i].used) { id = i; break; }
    if (id < 0) return ERR_PORT_FULL;
    Port *p = &s_ports[id];
    memset(p, 0, sizeof(*p));
    p->used = 1; p->type = type; p->channels = channels[format]; p->frames = (int)length;
    p->format = (int)format;
#ifdef __SWITCH__
    if ((type == 0 || type == 1) && s_sink_port < 0) {
        mutexLock(&s_sink_lock);
        sink_init();
        mutexUnlock(&s_sink_lock);
        if (s_sink_state == 1) s_sink_port = id;
    }
#endif
    for (int c = 0; c < 8; ++c) p->volume[c] = VOLUME_0DB;
    s_stats.ports_opened++;
    return (type << 16) | id | 0x20000000;
}

int32_t audio_out_close(int32_t handle) {
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) return error;
    p->used = 0;
#ifdef __SWITCH__
    if (s_sink_port == (int)(p - s_ports)) s_sink_port = -1;
#endif
    return 0;
}

static int32_t output_port(int32_t handle, const void *data, int pace) {
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) return error;
    if (!data) return 0;
    uint64_t period = (uint64_t)p->frames * 1000000000u / 48000u;
#ifdef __SWITCH__
    const int sink = s_sink_port == (int)(p - s_ports);
#else
    const int sink = 0;
#endif
    if (pace && sink && s_sink_pace) {
        /* paced by the audout queue: return while fewer than the target are queued, as the
         * hardware's sceAudioOutOutput does; at most 4 periods of waiting if audout stalls */
        const uint64_t give_up = now_ns() + 8 * period;
#ifdef __SWITCH__
        for (;;) {
            const uint64_t now = now_ns();
            const int est = s_sink_mark_ns ? s_sink_mark_queued - (int)((now - s_sink_mark_ns) / period) : 0;
            if (est < s_sink_target || now >= give_up) break;
            sleep_ns((uint64_t)(est - s_sink_target + 1) * period, true);
        }
#endif
        p->next_deadline_ns = 0;
    } else if (pace) {
        uint64_t now = now_ns();
        if (p->next_deadline_ns && now > p->next_deadline_ns) {
            const uint64_t late = now - p->next_deadline_ns;
            if (late > s_stats.late_max_ns) s_stats.late_max_ns = late;
        }
        if (!p->next_deadline_ns || now > p->next_deadline_ns + 8 * period) {
            if (p->next_deadline_ns) s_stats.resyncs++;
            p->next_deadline_ns = now;
        }
        else if (p->next_deadline_ns > now) sleep_ns(p->next_deadline_ns - now, sink);
        p->next_deadline_ns += period;
    }
    s_stats.buffers_out++;
#ifdef __SWITCH__
    if (s_sink_port == (int)(p - s_ports)) sink_play(p, p->format, data);
#endif
    return p->frames * p->channels;
}

volatile int g_audio_locked = 0;
int32_t audio_out_output(int32_t handle, const void *data) { return output_port(handle, data, 1); }

typedef struct { int32_t handle; const void *data; } OutputParam;

/* A253b: without the HLE lock (hle.c s_lockfree_nids): only the pacing sleep takes it (sleep_ns); the sink's own mutex
 * guards the audout IPC, which held everyone's lock ~0.12 ms a call (22.6 ms a second in the fights; mkdd-nx: never
 * hold a shared lock across slow I/O). A253 had released it around the sink only, and the audio thread then waited to
 * take it back (A/B in the fight: 229-272 audio faults against 35-125). live_cmd "audiolock 1": the whole call under
 * the lock, as before */
static int32_t outputs_now(const OutputParam *params, uint32_t count) {
    int32_t result = 0;
    for (uint32_t i = 0; i < count; ++i) {
        int32_t r = output_port(params[i].handle, params[i].data, i == 0);
        if (r < 0) return r;
        result = r;
    }
    return result;
}
int32_t audio_out_outputs(const void *params_ptr, uint32_t count) {
    const OutputParam *params = (const OutputParam *)params_ptr;
    if (!params) return ERR_INVALID_POINTER;
    if (!count || count > PORTS) return ERR_PORT_FULL;
#ifdef __SWITCH__
    if (g_audio_locked) {
        hle_lock();
        const int32_t r = outputs_now(params, count);
        hle_unlock();
        return r;
    }
#endif
    return outputs_now(params, count);
}

int32_t audio_out_set_volume(int32_t handle, int32_t flags, const int32_t *volume) {
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) return error;
    if (!volume) return ERR_INVALID_POINTER;
    for (int c = 0; c < 8; ++c) if (flags & (1 << c)) {
        if (volume[c] < 0 || volume[c] > VOLUME_0DB) return ERR_INVALID_VOLUME;
        p->volume[c] = volume[c];
    }
    return 0;
}

int32_t audio_out_get_port_state(int32_t handle, void *state_ptr) {
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) return error;
    PortState *state = (PortState *)state_ptr;
    if (!state) return ERR_INVALID_POINTER;
    memset(state, 0, sizeof(*state));
    switch (p->type) {
    case 2: case 3: state->output = 0x40; state->channel = 1; break;            /* headphone */
    case 4: state->output = 0x04; state->channel = 1; state->volume = 127; break; /* pad speaker */
    default: state->output = 0x01; state->channel = (uint8_t)(p->channels > 2 ? 2 : p->channels); break;
    }
    return 0;
}
