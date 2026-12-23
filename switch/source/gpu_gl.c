/* GPU thread: owns the EGL window surface and the OpenGL 4.3 core context (switch-mesa) and
 * presents frames. The rest of the runtime only posts requests; GL calls happen here, which is
 * also where the GNM command processor will run (docs/switch/GRAFICOS.md).
 */
#include <stdio.h>
#include "four_core.h"
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <switch.h>
#include <EGL/egl.h>
#include <glad/glad.h>
#include "../include/gpu.h"
#include "../include/hle.h"
#include "../include/hle_audio.h"
#include "../include/hle_gnm.h"
#include "../gpulib/shim/gow3_shader.h"
#include "../gpulib/shim/gow3_render.h"
#include "../gpulib/shim/gow3_render_dk.h"
#include <sys/stat.h>

extern FILE *g_gow3_log_file;

static Thread s_thread;
uint32_t gpu_thread_handle(void) { return s_thread.handle; } /* [NUCLEOS] (x64ctx.c) */
static UEvent s_work, s_ready;
/* A command buffer processed once the next item (submit or flip) is queued (log 196): the game
 * still writes a draw's descriptor packet after submitting the command buffer that uses it (the
 * PS4's GPU reads it a little later); read too early, the menu's depth pre-pass took the program
 * variant of the previous object for Kratos' face and its skin came out with holes. Waits at most
 * DeferNs for the next item. live_cmd.txt "defer 0|1" */
static int s_defer_submits = 0; /* off by default: it did not fix the face (log 197) */
/* live_cmd.txt "flipfirst 0|1": a flip goes ahead of the submits queued but not started (session 217).
 * The flip comes from the game's eop_thread once our GPU thread wrote the frame's EOP, with the next
 * frame's submit already queued: in Hades the frames went out in pairs, one with ~5000 draws, the next
 * empty (60 frames over 100 ms, 60 under 50 ms in 10 s), ~6 distinct images a second on screen */
static int s_flip_first = 1;
static uint64_t s_flips_ahead, s_flip_jumped;
static uint64_t s_defer_waits, s_defer_timeouts;
#define DEFER_NS 30000000LL

static __thread int t_is_gpu;

/* Work for the GPU thread, executed in order: command buffer submissions and presents */
#define QUEUE_SIZE 64
#define MAX_BUFFERS 16
enum { ITEM_SUBMIT, ITEM_PRESENT };
typedef struct {
    int type;
    int index; /* present: video out buffer */
    uint32_t count;
    uint64_t addrs[MAX_BUFFERS];
    uint32_t sizes[MAX_BUFFERS];
    uint64_t queued_ns; /* submit: when the game queued it */
} WorkItem;
static WorkItem s_queue[QUEUE_SIZE];
static int s_head, s_count;
static volatile const char *s_stage = "init"; /* for the watchdog */
static volatile uint64_t s_items;
static Mutex s_qlock;
static volatile uint64_t s_submits_queued, s_submits_started, s_submits_done, s_presents_queued, s_cur_queued_ns;
/* The game held at a submission while the GPU thread has `s_throttle` or more of its submissions
 * not yet processed (log 216). The game builds each frame's draw packets in a double buffer and
 * ran 2-3 frames (44-58 ms) ahead of the GPU thread: it wrote frame N+2's packets over frame N's
 * while the GPU thread still read them (the menu's face and shoulder pad with another object's
 * program variant). The PS4's GPU reads them within a few ms. Waits at most THROTTLE_NS.
 * live_cmd.txt "throttle N" (0 off) */
static volatile int s_throttle = 0;
static uint64_t s_throttle_waits, s_throttle_timeouts, s_throttle_ns;
#define THROTTLE_NS 40000000ULL
static uint64_t s_presents_dropped;
static volatile int s_state; /* 0 starting, 1 running, -1 failed */
static volatile int s_quit;
static int s_width, s_height;
static EGLDisplay s_display;
static EGLSurface s_surface;
static EGLContext s_context;
static uint64_t s_frames;
/* Compile thread: a second context sharing programs with s_context (gow3_render_compile_loop) */
static EGLConfig s_config;
static EGLContext s_compile_context;
static EGLSurface s_compile_surface = EGL_NO_SURFACE;
static Thread s_compile_thread;
static int s_compile_started;
/* switch-mesa's EGL creates every context without sharing (and has no pbuffers): the compile
 * context takes the main one's shared state (programs, textures, buffers) through Mesa itself */
struct gl_context;
extern struct gl_context *_mesa_get_current_context(void);
extern unsigned char _mesa_share_state(struct gl_context *ctx, struct gl_context *ctx_to_share);
static struct gl_context *s_main_gl;

/* GL_ARB_get_program_binary. switch-mesa is built without Mesa's disk cache, and st reports a
 * binary format only when that cache exists; the serialization itself is there. A linked program
 * saved this way skips the GLSL front end (compile, link, GLSL to TGSI: ~600 ms per program on the
 * console, log 49) the next time. The offsets come from struct gl_context in switch-mesa
 * 20.1.0-rc3's mtypes.h, but the library's build differs from those headers (Eden: no match), so
 * they are located at run time: the two function pointers st installs in ctx->Driver, and in
 * ctx->Const six limits glGetIntegerv reports, which must all sit at the same shift from their
 * header offsets; NumProgramBinaryFormats is taken at that shift. Nothing is written otherwise.
 * The driver hash (disk_cache_compute_key without a cache: a no-op in this build, the stack left
 * as it was) is replaced by a fixed one. */
static void log_line(const char *fmt, const char *a, const char *b);
extern void st_get_program_binary_driver_sha1(struct gl_context *ctx, unsigned char *sha1);
extern void st_serialise_tgsi_program_binary(struct gl_context *ctx, void *sh_prog, void *prog);
enum { CtxSpan = 0x20000, CtxNumBinaryFormats = 0x11304 };

static void program_binary_sha1(struct gl_context *ctx, unsigned char *sha1) {
    (void)ctx;
    static const char tag[20] = "gow3 mesa 20.1 nvc0";
    memcpy(sha1, tag, 20);
}

static int enable_program_binary(void) {
    char *ctx = (char *)_mesa_get_current_context();
    if (!ctx) return 0;
    char msg[256];
    /* ctx->Driver: GetProgramBinaryDriverSHA1 and, right after it, ProgramBinarySerializeDriverBlob */
    long driver = -1;
    int hits = 0;
    for (long off = 0; off + 16 <= CtxSpan; off += 8) {
        void **slot = (void **)(ctx + off);
        if (slot[0] == (void *)st_get_program_binary_driver_sha1) {
            hits++;
            if (slot[1] == (void *)st_serialise_tgsi_program_binary) driver = off;
        }
    }
    /* ctx->Const: limits at their header offsets plus one common shift */
    static const struct { GLenum pname; long off; } anchors[] = {
        {GL_MAX_UNIFORM_BUFFER_BINDINGS, 0x10ed8},         {GL_MAX_UNIFORM_BLOCK_SIZE, 0x10edc},
        {GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, 0x10ee8},  {GL_MAX_SHADER_STORAGE_BLOCK_SIZE, 0x10eec},
        {GL_MAX_ATOMIC_COUNTER_BUFFER_BINDINGS, 0x11188},  {GL_MAX_ATOMIC_COUNTER_BUFFER_SIZE, 0x1118c},
    };
    GLint values[6];
    for (int i = 0; i < 6; i++) {
        values[i] = 0;
        glGetIntegerv(anchors[i].pname, &values[i]);
    }
    long shift = 0x7fffffff;
    int shifts = 0;
    for (long d = -0x2000; d <= 0x2000; d += 4) {
        int ok = 1;
        for (int i = 0; i < 6 && ok; i++) {
            const long at = anchors[i].off + d;
            ok = at >= 0 && at + 4 <= CtxSpan && *(GLint *)(ctx + at) == values[i];
        }
        if (ok) {
            shifts++;
            if (shift == 0x7fffffff) shift = d;
        }
    }
    snprintf(msg, sizeof(msg), "[GPU] program binary: Driver em 0x%lx (%d ponteiros sha1), Const deslocado %ld (%d candidatos)\n",
             driver, hits, shifts == 1 ? shift : 0, shifts);
    log_line("%s%s", msg, "");
    if (driver < 0 || shifts != 1) return 0;
    unsigned *formats = (unsigned *)(ctx + CtxNumBinaryFormats + shift);
    if (*formats != 0) return 0;
    *(void **)(ctx + driver) = (void *)program_binary_sha1;
    *formats = 1;
    GLint check = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &check);
    return check == 1;
}

static void log_line(const char *fmt, const char *a, const char *b) {
    if (!g_gow3_log_file) return;
    fprintf(g_gow3_log_file, fmt, a, b);
    gow3_log_flush();
}

static int egl_fail(const char *step) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[GPU] falha em %s (EGL 0x%x)\n", step, (unsigned)eglGetError());
        gow3_log_flush();
    }
    return 0;
}

static int egl_init(void) {
    s_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!s_display || !eglInitialize(s_display, NULL, NULL)) return egl_fail("eglInitialize");
    eglBindAPI(EGL_OPENGL_API);
    static const EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(s_display, attr, &cfg, 1, &n) || !n) return egl_fail("eglChooseConfig");
    s_config = cfg;
    s_surface = eglCreateWindowSurface(s_display, cfg, nwindowGetDefault(), NULL);
    if (!s_surface) return egl_fail("eglCreateWindowSurface");
    /* Robust buffer access: out-of-range buffer and vertex reads return zero instead of faulting
     * the GPU (a GPU fault kills the channel and Mesa fails at random afterwards) */
    static const EGLint robust_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
                                         EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                                         EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE, EGL_NONE};
    static const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
                                      EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    s_context = eglCreateContext(s_display, cfg, EGL_NO_CONTEXT, robust_attr);
    const int robust = s_context != EGL_NO_CONTEXT;
    if (!robust) s_context = eglCreateContext(s_display, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (!s_context) return egl_fail("eglCreateContext");
    struct stat st;
    if (stat("sdmc:/switch/gow3/no_async_shaders", &st)) {
        s_compile_context = eglCreateContext(s_display, cfg, s_context, robust ? robust_attr : ctx_attr);
        if (!s_compile_context) egl_fail("eglCreateContext (compilacao)");
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[GPU] contexto %s\n", robust ? "robusto (acesso fora dos limites retorna 0)" : "sem robustez");
        gow3_log_flush();
    }
    if (!eglMakeCurrent(s_display, s_surface, s_surface, s_context)) return egl_fail("eglMakeCurrent");
    if (!gladLoadGL()) return egl_fail("gladLoadGL");
    s_main_gl = _mesa_get_current_context();
    if (stat("sdmc:/switch/gow3/no_program_binary", &st)) {
        const int binary = enable_program_binary();
        log_line("[GPU] programas binarios (Mesa): %s%s\n", binary ? "ativos" : "indisponiveis (layout do Mesa diferente)", "");
    }
    eglSwapInterval(s_display, 1);
    return 1;
}

static void compile_main(void *arg) {
    (void)arg;
    /* no surface if the platform allows it, else a 1x1 pbuffer */
    if (!eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, s_compile_context)) {
        static const EGLint pb_cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        static const EGLint pb_attr[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLConfig cfg = s_config;
        EGLint n = 0;
        if (eglChooseConfig(s_display, pb_cfg_attr, &cfg, 1, &n) && n)
            s_compile_surface = eglCreatePbufferSurface(s_display, cfg, pb_attr);
        if (!s_compile_surface ||
            !eglMakeCurrent(s_display, s_compile_surface, s_compile_surface, s_compile_context)) {
            egl_fail("eglMakeCurrent (compilacao): shaders compilados na thread de GPU");
            return;
        }
        log_line("[GPU] contexto de compilacao com pbuffer%s%s\n", "", "");
    }
    if (!s_main_gl || !_mesa_share_state(_mesa_get_current_context(), s_main_gl)) {
        log_line("[GPU] contexto de compilacao sem estado compartilhado: shaders compilados na thread de GPU%s%s\n", "", "");
        eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return;
    }
    struct stat st;
    if (stat("sdmc:/switch/gow3/no_program_binary", &st) == 0 || !enable_program_binary())
        log_line("[GPU] contexto de compilacao sem programas binarios%s%s\n", "", "");
    gow3_render_compile_loop();
    eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

/* After the renderer is ready: core 2, above the guest threads like the GPU thread (a compile
 * waiting behind a busy guest thread would leave its draws out for longer); 4 MB of stack for
 * Mesa's GLSL compiler */
static void compile_start(void) {
    if (!s_compile_context) return;
    /* core 3 when the process may use it (then no guest thread is stopped by a compile) */
    u64 cores = 0;
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    const int core = four_core_background(2);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[GPU] nucleos do processo 0x%llx: compilacao de shaders no nucleo %d\n",
                (unsigned long long)cores, core);
        gow3_log_flush();
    }
    Result rc = threadCreate(&s_compile_thread, compile_main, NULL, NULL, 0x400000, 0x2B, core);
    if (R_SUCCEEDED(rc)) rc = threadStart(&s_compile_thread);
    if (R_FAILED(rc)) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[GPU] falha ao criar a thread de compilacao (0x%x)\n", rc);
            gow3_log_flush();
        }
        return;
    }
    s_compile_started = 1;
}

static void egl_exit(void) {
    if (!s_display) return;
    if (s_compile_started) {
        gow3_render_compile_stop();
        threadWaitForExit(&s_compile_thread);
        threadClose(&s_compile_thread);
        s_compile_started = 0;
    }
    if (s_compile_context) eglDestroyContext(s_display, s_compile_context);
    if (s_compile_surface) eglDestroySurface(s_display, s_compile_surface);
    eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (s_context) eglDestroyContext(s_display, s_context);
    if (s_surface) eglDestroySurface(s_display, s_surface);
    eglTerminate(s_display);
    s_display = NULL;
}

/* ------------------------------------------------------------------------------------------
 * Drawing: the renderer (switch/gpulib/shim/gow3_render.cpp) does the GL work
 * ------------------------------------------------------------------------------------------ */
/* The renderer's last lines kept in memory for sdmc:/switch/gow3/live.txt (gpu_live_dump): the
 * game keeps gow3.log open for writing, so sys-botbase cannot read it while the game runs (log 173) */
#define LIVE_LINES 96
#define LIVE_LINE_BYTES 2048 /* the [GPU TEMPO] line whole */
static char s_live[LIVE_LINES][LIVE_LINE_BYTES];
static unsigned s_live_next;
static Mutex s_live_lock;
/* the rare lines (far pointers, unreadable V#s, errors) kept apart: the last 96 lines are the
 * frame rate reports a few minutes later (log 177: the water's pointer had scrolled out) */
#define STICKY_LINES 24
static char s_sticky[STICKY_LINES][LIVE_LINE_BYTES];
static unsigned s_sticky_next;

static void gpu_live_sticky(const char *prefix, const char *message) {
    mutexLock(&s_live_lock);
    snprintf(s_sticky[s_sticky_next % STICKY_LINES], LIVE_LINE_BYTES, "%s%s", prefix, message);
    s_sticky_next++;
    mutexUnlock(&s_live_lock);
}

void gpu_live_note(const char *prefix, const char *message) {
    mutexLock(&s_live_lock);
    snprintf(s_live[s_live_next % LIVE_LINES], LIVE_LINE_BYTES, "%s%s", prefix, message);
    s_live_next++;
    mutexUnlock(&s_live_lock);
}

/* From the watchdog: live.txt rewritten (opened, written, closed) with `status` and the lines kept;
 * through a buffer in .bss, unbuffered (the ams.mitm abort of logs 159-160) */
void gpu_live_dump(const char *status) {
    static char out[(LIVE_LINES + STICKY_LINES) * LIVE_LINE_BYTES + 1024];
    size_t n = (size_t)snprintf(out, sizeof(out), "%s\n", status ? status : "");
    mutexLock(&s_live_lock);
    if (s_sticky_next) {
        n += (size_t)snprintf(out + n, sizeof(out) - n, "== linhas raras (%u no total) ==\n", s_sticky_next);
        const unsigned from = s_sticky_next > STICKY_LINES ? s_sticky_next - STICKY_LINES : 0;
        for (unsigned i = from; i < s_sticky_next; i++) {
            const char *line = s_sticky[i % STICKY_LINES];
            const size_t len = strnlen(line, LIVE_LINE_BYTES);
            memcpy(out + n, line, len);
            n += len;
            out[n++] = '\n';
        }
        n += (size_t)snprintf(out + n, sizeof(out) - n, "== ultimas linhas ==\n");
    }
    const unsigned first = s_live_next > LIVE_LINES ? s_live_next - LIVE_LINES : 0;
    for (unsigned i = first; i < s_live_next && n + LIVE_LINE_BYTES + 2 < sizeof(out); i++) {
        const char *line = s_live[i % LIVE_LINES];
        const size_t len = strnlen(line, LIVE_LINE_BYTES);
        memcpy(out + n, line, len);
        n += len;
        out[n++] = '\n';
    }
    mutexUnlock(&s_live_lock);
    FILE *f = fopen("sdmc:/switch/gow3/live.tmp", "wb");
    if (!f) return;
    setvbuf(f, NULL, _IONBF, 0);
    bool ok = true; /* in 16 KB pieces: large writes through the SD's IPC aborted ams.mitm (logs 159-160) */
    for (size_t at = 0; at < n && ok; at += 16384) ok = fwrite(out + at, 1, n - at < 16384 ? n - at : 16384, f) == (n - at < 16384 ? n - at : 16384);
    fclose(f);
    if (ok) {
        remove("sdmc:/switch/gow3/live.txt");
        rename("sdmc:/switch/gow3/live.tmp", "sdmc:/switch/gow3/live.txt");
    }
}

/* SD writes of the GPU thread done by a thread of their own (log 185: entering a new area, the
 * programs that came out of the compile queue were finished on the GPU thread, each with a log
 * line and a translation cache record flushed to the SD while the game streamed the area from it:
 * 61 ms a frame on average, frames of 4 to 22 s). Records go into a ring; when it is full the write
 * is made here, as before. */
#define SD_RING (1u << 20)
static uint8_t s_sd_ring[SD_RING];
static size_t s_sd_head, s_sd_tail; /* written / taken, byte counts */
static Mutex s_sd_lock;
static CondVar s_sd_cv;
static Thread s_sd_thread;
static int s_sd_started;
typedef struct {
    FILE *file;
    uint32_t size, flush;
} SdRecord;

static void sd_copy_in(size_t at, const void *data, size_t size) {
    const size_t off = at % SD_RING, first = size < SD_RING - off ? size : SD_RING - off;
    memcpy(s_sd_ring + off, data, first);
    memcpy(s_sd_ring, (const uint8_t *)data + first, size - first);
}

static void sd_copy_out(size_t at, void *data, size_t size) {
    const size_t off = at % SD_RING, first = size < SD_RING - off ? size : SD_RING - off;
    memcpy(data, s_sd_ring + off, first);
    memcpy((uint8_t *)data + first, s_sd_ring, size - first);
}

#define SD_DIRTY_MAX 8
static FILE *s_sd_dirty[SD_DIRTY_MAX]; /* written with a flush asked, not flushed yet (SD thread only) */
static uint64_t s_sd_flushed;
static void sd_main(void *arg) {
    (void)arg;
    static uint8_t chunk[65536];
    for (;;) {
        mutexLock(&s_sd_lock);
        while (s_sd_head == s_sd_tail) condvarWait(&s_sd_cv, &s_sd_lock);
        SdRecord r;
        sd_copy_out(s_sd_tail, &r, sizeof(r));
        size_t at = s_sd_tail + sizeof(r);
        mutexUnlock(&s_sd_lock);
        /* the record's bytes stay put until the tail moves past them */
        for (uint32_t done = 0; done < r.size;) {
            const uint32_t n = r.size - done < sizeof(chunk) ? r.size - done : (uint32_t)sizeof(chunk);
            sd_copy_out(at + done, chunk, n);
            fwrite(chunk, 1, n, r.file);
            done += n;
        }
        mutexLock(&s_sd_lock);
        s_sd_tail = at + r.size;
        const int idle = s_sd_head == s_sd_tail;
        mutexUnlock(&s_sd_lock);
        /* A267: every file with a flush asked is flushed once the ring is empty, or after 1 s of steady traffic.
         * Only the last record's file was before, and with the log written all the time the ring was seldom empty
         * right after a translation cache record: its bytes stayed in the FILE buffer and a game closed from HOME
         * lost them (shaders compiled again in places already visited) */
        if (r.flush) {
            int i = 0;
            while (i < SD_DIRTY_MAX && s_sd_dirty[i] && s_sd_dirty[i] != r.file) i++;
            if (i < SD_DIRTY_MAX) s_sd_dirty[i] = r.file;
            else fflush(r.file);
        }
        const uint64_t now = armGetSystemTick();
        if (idle || now - s_sd_flushed > 19200000ULL) {
            for (int i = 0; i < SD_DIRTY_MAX && s_sd_dirty[i]; i++) {
                fflush(s_sd_dirty[i]);
                s_sd_dirty[i] = NULL;
            }
            s_sd_flushed = now;
        }
    }
}

/* `size` bytes for `file`, written and (flush) flushed by the SD thread */
void gpu_sd_write(FILE *file, const void *data, size_t size, int flush) {
    if (!file || !size) return;
    if (!s_sd_started) {
        mutexLock(&s_sd_lock);
        if (!s_sd_started) {
            condvarInit(&s_sd_cv);
            if (R_SUCCEEDED(threadCreate(&s_sd_thread, sd_main, NULL, NULL, 0x10000, 0x2C, four_core_background(-2))) && R_SUCCEEDED(threadStart(&s_sd_thread)))
                s_sd_started = 1;
            else
                s_sd_started = -1;
        }
        mutexUnlock(&s_sd_lock);
    }
    if (s_sd_started > 0) {
        SdRecord r = {file, (uint32_t)size, (uint32_t)flush};
        mutexLock(&s_sd_lock);
        if (s_sd_head - s_sd_tail + sizeof(r) + size <= SD_RING) {
            sd_copy_in(s_sd_head, &r, sizeof(r));
            sd_copy_in(s_sd_head + sizeof(r), data, size);
            s_sd_head += sizeof(r) + size;
            condvarWakeOne(&s_sd_cv);
            mutexUnlock(&s_sd_lock);
            return;
        }
        mutexUnlock(&s_sd_lock);
    }
    fwrite(data, 1, size, file);
    if (flush) fflush(file);
}

static void render_log(const char *message) {
    if (!g_gow3_log_file) return;
    {
        char line[2304];
        int n = snprintf(line, sizeof(line), "[RENDER] %s\n", message);
        if (n < 0) n = 0;
        if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1, line[n - 1] = '\n';
        gpu_sd_write(g_gow3_log_file, line, (size_t)n, 1);
    }
    /* only the lines worth reading live: the A/B, frame rate, GPU times, compiles, faults */
    if (strstr(message, "[A/B]") || strstr(message, "[FPS]") || strstr(message, "GPU por passada") ||
        strstr(message, "GPU por programa") || strstr(message, "GPU por tipo") || strstr(message, "oclusao") || strstr(message, "estado repetido") || strstr(message, "barreiras antes") || strstr(message, "variante") || strstr(message, "sincronia agora") || strstr(message, "GLSL do programa") || strstr(message, "draws mais lentos") || strstr(message, "frame capturado pedido") || strstr(message, "frame capturado enviado") || strstr(message, "early-Z") || strstr(message, "luzes por objeto") || strstr(message, "resolucao dinamica") || strstr(message, "[AUDIO] ajm") || strstr(message, "compilacao:") ||
        strstr(message, "leituras de constantes") || strstr(message, "falh") || strstr(message, "erro") ||
        strstr(message, "ponteiro distante") || strstr(message, "V# ilegivel"))
        gpu_live_note("[RENDER] ", message);
    if (strstr(message, "ponteiro distante") || strstr(message, "V# ilegivel") || strstr(message, "ERRO") || strstr(message, "erro"))
        gpu_live_sticky("[RENDER] ", message);
}

/* sdmc:/switch/gow3/deko3d: the deko3d renderer (gow3_render_dk.cpp) instead of OpenGL; no EGL
 * or Mesa context is made then (docs/switch/DEKO3D.md) */
static int s_dk;

/* A261: the GPU thread's time inside the draws (each side of an abcmd A/B reports it per frame, x64ctx.c) */
volatile uint64_t g_gpu_draw_ticks;
void gpu_on_draw(const uint32_t *regs, const GpuDraw *d) {
    const uint64_t t0 = armGetSystemTick();
    Gow3Draw draw = {d->indexed, d->count, d->index_addr, d->index_size, d->instances};
    if (s_dk) gow3_dk_draw(regs, &draw);
    else gow3_render_draw(regs, &draw);
    g_gpu_draw_ticks += armGetSystemTick() - t0;
}

void gpu_on_dispatch(const uint32_t *regs) {
    if (s_dk) gow3_dk_dispatch(regs);
    else gow3_render_dispatch(regs);
}

void gpu_capture(void) {
    if (s_dk) gow3_dk_capture();
}

void gpu_ab_cycle(void) {
    if (s_dk) gow3_dk_ab_cycle();
}

/* One line of sdmc:/switch/gow3/live_cmd.txt (written by sys-botbase): "ab <0-3>", "endbarrier <0|1>", "flush <draws>", "farcut <depth>", "topcut <fraction> [0 EQUAL|1 all|2 non-EQUAL]", "occl <0|1|2>" */
void gpu_remote_command(const char *line) {
    int v = 0, n2 = 0;
    float f = 0.f;
    if (sscanf(line, "ab %d", &v) == 1) {
        if (s_dk) gow3_dk_set_ab(v);
    } else if (sscanf(line, "endbarrier %d", &v) == 1) {
        if (s_dk) gow3_dk_set_end_barrier(v);
    } else if (sscanf(line, "flush %d", &v) == 1) {
        if (s_dk) gow3_dk_set_flush_draws(v);
    } else if (sscanf(line, "farcut %f", &f) == 1) {
        if (s_dk) gow3_dk_set_far_cut(f);
    } else if (sscanf(line, "gamma %f", &f) == 1) {
        /* A297: the presentation's gamma as the brightness option sets it (0.8 to 1.2; 1: none) */
        if (s_dk) gow3_dk_set_gamma(f);
    } else if (sscanf(line, "presentshader %d", &v) == 1) {
        if (s_dk) gow3_dk_set_present_shader(v);
    } else if (sscanf(line, "rpmalloc %d", &v) == 1) {
        /* A283: the renderer's threads on rpmalloc (1) or newlib (0) from their next malloc (precomp/alloc_wrap.cpp) */
        extern volatile int g_rp_threads;
        g_rp_threads = v != 0;
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] %s\n", line);
    } else if (sscanf(line, "vcache %d", &v) == 1 || sscanf(line, "vskip %d", &v) == 1 || sscanf(line, "vrecover %d", &v) == 1 ||
               sscanf(line, "vmin %d", &v) == 1 || sscanf(line, "rawresolve %d", &v) == 1 || sscanf(line, "vstable %d", &v) == 1 ||
               sscanf(line, "samplerlod %d", &v) == 1 || sscanf(line, "blocks %d", &v) == 1 ||
               sscanf(line, "tstable %d", &v) == 1 || sscanf(line, "twin %d", &v) == 1 || sscanf(line, "tdense %d", &v) == 1 || sscanf(line, "tdensemax %d", &v) == 1 ||
               sscanf(line, "trilha %d", &v) == 1 || sscanf(line, "gpufalha %d", &v) == 1 ||
               sscanf(line, "vtxum %d", &v) == 1 || sscanf(line, "cmdborda %d", &v) == 1 ||
               sscanf(line, "cprio %d", &v) == 1 || sscanf(line, "varsnap %d", &v) == 1 || sscanf(line, "missnap %d", &v) == 1 ||
               sscanf(line, "cboost %d", &v) == 1 || sscanf(line, "occlgroup %d", &v) == 1 ||
               sscanf(line, "occlwait %d", &v) == 1 || sscanf(line, "earlystencil %d", &v) == 1 || sscanf(line, "eqlights %d", &v) == 1 || sscanf(line, "eqbias %d", &v) == 1 || sscanf(line, "eqslope %d", &v) == 1 ||sscanf(line, "occldump %d", &v) == 1 || sscanf(line, "occlcheck %d", &v) == 1 || sscanf(line, "occllearn %d", &v) == 1 || sscanf(line, "lightcull %d", &v) == 1 || sscanf(line, "luzrapida %d", &v) == 1 ||
               sscanf(line, "fpscap %d", &v) == 1 || sscanf(line, "dinamica %d", &v) == 1 || sscanf(line, "sumpf %d", &v) == 1 ||
               sscanf(line, "burst %d", &v) == 1 || sscanf(line, "burstmin %d", &v) == 1 ||
               sscanf(line, "vgarlic %d", &v) == 1 || sscanf(line, "ubodedup %d", &v) == 1 || sscanf(line, "specmask %d", &v) == 1 ||
               sscanf(line, "zlimpa %d", &v) == 1 ||
               sscanf(line, "skipfx %d", &v) == 1 || sscanf(line, "gpuperfil %d", &v) == 1 ||
               sscanf(line, "caudaleve %d", &v) == 1 || sscanf(line, "codrodape %d", &v) == 1 || sscanf(line, "preup %d", &v) == 1 ||
               sscanf(line, "cortes %d", &v) == 1 || sscanf(line, "prefcedo %d", &v) == 1 || sscanf(line, "copiafundida %d", &v) == 1) {
        char what[16] = {0};
        sscanf(line, "%15s", what);
        if (s_dk) gow3_dk_set_vcache(what, v);
        /* in gow3.log too: tools/bench_comparar.py --por splits a session's FPS lines by these (A278) */
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] %s\n", line);
    } else if (sscanf(line, "varcheck %d", &v) == 1) {
        if (s_dk) gow3_dk_set_variant_check(v);
    } else if (!strncmp(line, "abcmd ", 6)) {
        /* "abcmd <s> <A> | <B>" (x64ctx.c x64_ab_start) */
        extern void x64_ab_start(int period_s, const char *a, const char *b);
        int period = atoi(line + 6);
        const char *rest = strchr(line + 6, ' ');
        char a[96] = {0}, b[96] = {0};
        if (rest) {
            const char *bar = strchr(rest, '|');
            size_t la = bar ? (size_t)(bar - rest) : strlen(rest);
            while (la && rest[0] == ' ') rest++, la--;
            while (la && rest[la - 1] == ' ') la--;
            snprintf(a, sizeof(a), "%.*s", (int)la, rest);
            if (bar) {
                bar++;
                while (*bar == ' ') bar++;
                snprintf(b, sizeof(b), "%s", bar);
            }
        }
        x64_ab_start(period, a, b);
    } else if (sscanf(line, "ntiles %d", &v) == 1) {
        extern void gow3_set_ntiles(int mode); /* native_tiles.c (A267) */
        gow3_set_ntiles(v);
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] ntiles %d (f_0x1fbbc0: 0 traduzida, 1 nativa, 2 as duas comparadas)\n", v);
    } else if (sscanf(line, "ngrid %d", &v) == 1) {
        extern void gow3_set_ngrid(int mode); /* native_grid.c (A324) */
        gow3_set_ngrid(v);
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] ngrid %d (f_0x1fc7c0: 0 traduzida, 1 nativa, 2 as duas comparadas)\n", v);
    } else if (sscanf(line, "nlista %d", &v) == 1) {
        extern void gow3_set_nlista(int mode); /* native_cull.c (A327) */
        gow3_set_nlista(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] nlista %d (f_0x2e2690 e o laco 0x20f4a0: 0 traduzidos, 1 nativos, 2 os dois comparados)\n", v);
    } else if (sscanf(line, "impfast %d", &v) == 1) {
        extern void gow3_set_impfast(int mode); /* x64ctx.c (A328) */
        gow3_set_impfast(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] impfast %d (imports sem a trava: 0 pelo caminho lento, 1 pelo caminho rapido)\n", v);
    } else if (sscanf(line, "nmarca %d", &v) == 1) {
        extern void gow3_set_nmarca(int mode); /* native_cull.c (A329) */
        gow3_set_nmarca(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] nmarca %d (f_0x1c4690: 0 traduzida, 1 nativa, 2 as duas comparadas)\n", v);
    } else if (sscanf(line, "nluz %d", &v) == 1) {
        extern void gow3_set_nluz(int mode); /* native_cull.c (A335) */
        gow3_set_nluz(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] nluz %d (laco das luzes da f_0x1fcf30: 0 traduzido, 1 nativo, 2 os dois comparados)\n", v);
    } else if (sscanf(line, "ncull %d", &v) == 1) {
        extern void gow3_set_ncull(int mode); /* native_cull.c (A326) */
        gow3_set_ncull(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] ncull %d (f_0x204e00 e f_0x2050d0: 0 traduzidas, 1 nativas, 2 as duas comparadas)\n", v);
    } else if (sscanf(line, "devolver %d", &v) == 1) {
        extern volatile int g_gow3_pool_trim; /* pool_trim.c (A276) */
        g_gow3_pool_trim = v != 0;
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] devolver %d (pool de nivel: memoria acima do topo de volta ao heap)\n", v);
    } else if (sscanf(line, "jobq %d", &v) == 1) {
        extern volatile int g_gow3_jobq_unlock_first; /* x64ctx.c */
        g_gow3_jobq_unlock_first = v != 0;
    } else if (sscanf(line, "hdrslots %d", &v) == 1) {
        extern volatile int g_gow3_hdr_slots; /* x64ctx.c (A280) */
        g_gow3_hdr_slots = v != 0;
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] hdrslots %d (slots de vertice limpos antes da luminancia HDR)\n", v);
    } else if (sscanf(line, "emissor %d", &v) == 1) {
        extern volatile int g_gow3_emissor; /* som_emissor.c (A359): voices an emitter leaves playing, stopped */
        g_gow3_emissor = v != 0;
    } else if (sscanf(line, "cortecam %d", &v) == 1) {
        extern volatile int g_gow3_cut_keep; /* x64ctx.c (A319): the cut channel put back after the camera-cut resample */
        g_gow3_cut_keep = v != 0;
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] cortecam %d\n", g_gow3_cut_keep);
    } else if (sscanf(line, "orbs %d", &v) == 1) {
        extern volatile int g_gow3_orb_rate; /* x64ctx.c (A297): 0 off, else ticks a second (1 = on, at 60) */
        g_gow3_orb_rate = v == 1 ? 60 : v < 0 ? 0 : v > 480 ? 480 : v;
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] orbs %d (orbes do menu de upgrade: %d por segundo do relogio)\n", v, g_gow3_orb_rate);
    } else if (!strncmp(line, "pin ", 4)) {
        char name[32] = {0};
        int host = -1;
        if (sscanf(line + 4, "%31s %d", name, &host) == 2) {
            const int n = hle_thread_pin(name, host);
            if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[THREAD] pin %s -> host %d (%d threads)\n", name, host, n); gow3_log_flush(); }
        }
    } else if (!strncmp(line, "hosts ", 6)) {
        char name[32] = {0};
        unsigned mask = 0;
        if (sscanf(line + 6, "%31s %u", name, &mask) == 2) {
            extern int hle_thread_hosts(const char *prefix, uint32_t mask); /* hle_thread.c (A188) */
            const int n = hle_thread_hosts(name, mask);
            if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[THREAD] hosts %s -> mascara 0x%x (%d threads)\n", name, mask, n); gow3_log_flush(); }
        }
    } else if (sscanf(line, "urgent %d", &v) == 1) {
        hle_set_urgent(v);
    } else if (!strncmp(line, "vigia ", 6)) {
        /* "vigia cam|kratos <offset hex> <len>", "vigia 0x<addr> <len>", "vigia 0" (camera_diag.c, WATCH=1 builds; A270) */
        extern void camera_diag_watch(int on_cam, uint64_t addr_or_off, uint64_t len);
        unsigned long long a = 0, n = 0;
        if (sscanf(line + 6, "cam %llx %llu", &a, &n) == 2) camera_diag_watch(1, a, n);
        else if (sscanf(line + 6, "kratos %llx %llu", &a, &n) == 2) camera_diag_watch(2, a, n);
        else if (sscanf(line + 6, "%llx %llu", &a, &n) == 2) camera_diag_watch(0, a, n);
        else camera_diag_watch(0, 0, 0);
    } else if (sscanf(line, "camlog %d", &v) == 1) {
        extern void camera_diag_cmd(int on); /* camera_diag.c (A270) */
        camera_diag_cmd(v);
    } else if (sscanf(line, "passo %d", &v) == 1) {
        extern void gow3_engine_smoothing(int n); /* hle_gnm.c (A269) */
        gow3_engine_smoothing(v);
    } else if (sscanf(line, "rcpfast %d", &v) == 1) {
        extern volatile int g_x86_recip_fast; /* x64ctx.c */
        g_x86_recip_fast = v != 0;
    } else if (sscanf(line, "hkick %d", &v) == 1) {
        hle_set_kick(v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] hkick %d (thread pronta: 2 acorda o host que pode roda-la, que espera sem a trava;"
                    " 1 o mesmo numa condvar; 0 qualquer host)\n", v < 0 ? 0 : v > 2 ? 2 : v);
    } else if (sscanf(line, "tspin %d", &v) == 1) {
        hle_set_lock_spin(v < 0 ? 0 : (uint32_t)v);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[CMD] tspin %d (us de giro na trava HLE disputada antes de dormir)\n", v < 0 ? 0 : v > 100 ? 100 : v);
    } else if (sscanf(line, "mainkeep %d", &v) == 1) {
        hle_set_main_keep(v);
    } else if (sscanf(line, "glock %d", &v) == 1) {
        extern void gow3_dk_set_gpu_lock_yield(int on); /* gow3_render_dk.cpp */
        gow3_dk_set_gpu_lock_yield(v);
    } else if (!strncmp(line, "gduty ", 6)) {
        extern void gow3_dk_set_gpu_duty(int work_us, int pause_us); /* gow3_render_dk.cpp */
        int work = 0, pause = 0;
        sscanf(line + 6, "%d %d", &work, &pause);
        gow3_dk_set_gpu_duty(work, pause);
    } else if (sscanf(line, "quadromedido %d", &v) == 1) {
        extern void gow3_dk_set_auto_stamp(int on); /* gow3_render_dk.cpp (A202) */
        gow3_dk_set_auto_stamp(v);
    } else if (sscanf(line, "vidainf %d", &v) == 1) {
        extern volatile uint8_t g_cheat_health; /* x64ctx.c (A199) */
        g_cheat_health = (uint8_t)(v & 3);
        static const char *const what[4] = {"desligada", "do jogador", "dos inimigos", "do jogador e dos inimigos"};
        char m[64];
        snprintf(m, sizeof(m), "vida infinita %s", what[v & 3]);
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[CHEAT] %s\n", m); gow3_log_flush(); }
        gpu_live_note("[CHEAT] ", m);
    } else if (!strncmp(line, "busca ", 6) || !strncmp(line, "trava ", 6)) {
        extern void cheat_command(const char *line); /* cheat.c (A198) */
        cheat_command(line);
    } else if (sscanf(line, "congelar %d", &v) == 1) {
        /* A255: the world nearly stopped (the engine's per-frame step clamp, scripts/game_patches.py), the rendering going
         * on: the same frame under two settings (the depth of field's visual A/B). A tiny step, not 0 (no division by it) */
        extern float g_engine_step[2]; /* x64ctx.c */
        static float saved[2];
        static int frozen;
        if (v && !frozen) {
            saved[0] = g_engine_step[0], saved[1] = g_engine_step[1];
            g_engine_step[0] = 0.01f, g_engine_step[1] = 0.0001f;
            frozen = 1;
        } else if (!v && frozen) {
            g_engine_step[0] = saved[0], g_engine_step[1] = saved[1];
            frozen = 0;
        }
        gpu_live_note("[MOTOR] ", v ? "mundo congelado" : "mundo normal");
    } else if (sscanf(line, "bloom %d", &v) == 1) {
        extern volatile uint8_t g_gfx_bloom; /* x64ctx.c (A256) */
        g_gfx_bloom = (uint8_t)(v != 0);
        gpu_live_note("[MOTOR] ", v ? "bloom ligado" : "bloom desligado");
    } else if (sscanf(line, "dof %d", &v) == 1) {
        gow3_dk_set_vcache("dof", v);
        gpu_live_note("[RENDER] ", v ? "profundidade de campo ligada" : "profundidade de campo desligada");
    } else if (sscanf(line, "semalock %d", &v) == 1) {
        extern volatile int g_sema_locked; /* hle_thread.c (A253) */
        g_sema_locked = v != 0;
        gpu_live_note("[HLE] ", v ? "semaforos com a trava (como antes da A253)" : "semaforos sem a trava (A253)");
    } else if (sscanf(line, "audiolock %d", &v) == 1) {
        extern volatile int g_audio_locked; /* hle_audio.c (A253) */
        g_audio_locked = v != 0;
        gpu_live_note("[HLE] ", v ? "saida de audio com a trava (como antes da A253)" : "saida de audio sem a trava (A253)");
    } else if (sscanf(line, "ajmq %d %i", &v, &n2) == 2) {
        extern int hle_ajm_queue_place(int core, int prio); /* hle_thread.c (A263) */
        const int r = hle_ajm_queue_place(v, n2);
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[AUDIO] fila do Ajm no nucleo %d, prioridade 0x%x (0x%x)\n", v, n2, r); gow3_log_flush(); }
    } else if (sscanf(line, "ajmasync %d", &v) == 1) {
        extern volatile int g_ajm_async_min; /* hle_thread.c (A194) */
        g_ajm_async_min = v < 0 ? 0 : v;
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[AUDIO] ajmasync %d\n", g_ajm_async_min); gow3_log_flush(); }
    } else if (sscanf(line, "afade %d", &v) == 1) {
        audio_set_fade(v);
    } else if (sscanf(line, "apace %d", &v) == 1) {
        int target = 3;
        sscanf(line, "apace %*d %d", &target);
        audio_set_sink_pace(v, target);
    } else if (sscanf(line, "sched %d", &v) == 1) {
        hle_set_sched_mode(v);
    } else if (sscanf(line, "gpucore %d", &v) == 1) {
        /* live_cmd "gpucore 1|3" (A186): the GPU thread to another core. On core 1 it stops host 1 (lower priority)
         * for tens of ms a frame, the parallel-for item a worker holds there with it, and main spins waiting (the
         * fight: ~24% of main). Core 3 only in the four-core mode; it blocks often (not a spinning guest host). */
        extern uint64_t four_core_mask(void);
        if (v >= 0 && v < 4 && (four_core_mask() >> v & 1) && s_thread.handle) {
            const Result rc = svcSetThreadCoreMask(s_thread.handle, v, 1u << v);
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[GPU] thread de GPU para o nucleo %d: 0x%x\n", v, rc);
                gow3_log_flush();
            }
        }
    } else if (sscanf(line, "gpuprio %d", &v) == 1) {
        /* live_cmd "gpuprio N" (A187): the GPU thread's priority (0x2B as made; 0x2D: below the system's threads on
         * core 3, which lagged the HOME menu and the overlay at 0x2B) */
        if (v >= 0x1C && v <= 0x3B && s_thread.handle) {
            const Result rc = svcSetThreadPriority(s_thread.handle, v);
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[GPU] prioridade da thread de GPU 0x%x: 0x%x\n", v, rc);
                gow3_log_flush();
            }
        }
    } else if (sscanf(line, "gpumodo %d", &v) == 1) {
        /* live_cmd "gpumodo 0|1|2" (A187), for an A/B in one command: 0 core 1 at 0x2B (as made), 1 core 3 at 0x2D,
         * 2 core 3 at 0x2B */
        extern uint64_t four_core_mask(void);
        const int core = v == 0 || !(four_core_mask() & 8) ? 1 : 3, prio = v == 1 ? 0x2D : 0x2B;
        if (s_thread.handle) {
            const Result r1 = svcSetThreadPriority(s_thread.handle, prio);
            const Result r2 = svcSetThreadCoreMask(s_thread.handle, core, 1u << core);
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[GPU] modo %d: thread de GPU no nucleo %d, prioridade 0x%x (0x%x 0x%x)\n", v, core, prio, r1, r2);
                gow3_log_flush();
            }
        }
    } else if (sscanf(line, "h0excl %d", &v) == 1) {
        extern void hle_set_h0_exclusive(int on); /* hle_thread.c (A183) */
        hle_set_h0_exclusive(v);
    } else if (sscanf(line, "hexcl %i", &v) == 1) {
        extern void hle_set_exclusive_hosts(int mask); /* hle_thread.c (A261) */
        hle_set_exclusive_hosts(v);
    } else if (sscanf(line, "hprio %d %i", &v, &n2) == 2) {
        extern int hle_set_host_priority(int host, int prio); /* hle_thread.c (A261) */
        const int r = hle_set_host_priority(v, n2);
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[THREAD] host %d com prioridade 0x%x (0x%x)\n", v, n2, r);
            gow3_log_flush();
        }
    } else if (sscanf(line, "at9f %d", &v) == 1) {
        extern volatile int g_at9_imdct_f32; /* LibAtrac9 imdct.c: single-precision IMDCT */
        g_at9_imdct_f32 = v != 0;
    } else if (sscanf(line, "hspin %d", &v) == 1) {
        hle_set_idle_spin(v < 0 ? 0 : (uint32_t)v);
    } else if (sscanf(line, "lattice %d", &v) == 1) {
        extern volatile int g_lattice_skip; /* x64ctx.c */
        g_lattice_skip = v != 0;
    } else if (!strcmp(line, "pgo")) {
        /* PGO=gen builds: the branch counts written to sdmc:/switch/gow3/pgo (libgcov) */
        extern bool gow3_pgo_dump(void); /* x64ctx.c */
        mkdir("sdmc:/switch/gow3/pgo", 0777);
        if (gow3_pgo_dump()) {
            if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[PGO] contagens gravadas em sdmc:/switch/gow3/pgo\n"); gow3_log_flush(); }
        } else if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[PGO] este build nao tem contagens (PGO=gen)\n");
            gow3_log_flush();
        }
    } else if (!strncmp(line, "clock ", 6)) {
        char what[8] = {0};
        unsigned mhz = 0;
        if (sscanf(line + 6, "%7s %u", what, &mhz) == 2) {
            extern void nx_clock_set_mhz(int m, unsigned mhz);
            nx_clock_set_mhz(!strcmp(what, "cpu") ? 0 : !strcmp(what, "gpu") ? 1 : !strcmp(what, "mem") ? 2 : -1, mhz);
        }
    } else if (sscanf(line, "walker %d", &v) == 1) {
        if (s_dk) gow3_dk_set_walker_plans(v);
    } else if (sscanf(line, "defer %d", &v) == 1) {
        s_defer_submits = v != 0;
    } else if (sscanf(line, "ubodiag %d %d", &v, &n2) == 2) {
        extern void gow3_dk_set_ubo_diag(int prog, int draws);
        if (s_dk) gow3_dk_set_ubo_diag(v, n2);
    } else if (sscanf(line, "flipfirst %d", &v) == 1) {
        s_flip_first = v != 0;
    } else if (!strncmp(line, "abprog ", 7)) {
        /* "abprog 50 13": the A/B modes only on these programs; "abprog 0": on all */
        int nums[8], count = 0, n, used;
        const char *q = line + 7;
        while (count < 8 && sscanf(q, "%d%n", &n, &used) == 1) {
            nums[count++] = n;
            q += used;
        }
        if (s_dk) gow3_dk_set_ab_programs(nums, count);
    } else if (!strncmp(line, "glsl ", 5)) {
        /* "glsl 50 13 517": each program's GLSL written at its next draw */
        const char *q = line + 5;
        int n, used;
        while (sscanf(q, "%d%n", &n, &used) == 1) {
            if (s_dk) gow3_dk_request_glsl(n);
            q += used;
        }
    } else if (sscanf(line, "vardiag %d", &v) == 1) {
        if (s_dk) gow3_dk_set_vardiag(v);
    } else if (sscanf(line, "throttle %d", &v) == 1) {
        s_throttle = v < 0 ? 0 : v;
    } else if (sscanf(line, "tileflush %d", &v) == 1) {
        if (s_dk) gow3_dk_set_tile_flush(v);
    } else if (sscanf(line, "syncframe %d", &v) == 1) {
        if (s_dk) gow3_dk_set_pacing(v, -1);
    } else if (sscanf(line, "slowmo %d", &v) == 1) {
        if (s_dk) gow3_dk_set_pacing(-1, v);
    } else if (sscanf(line, "capture %d", &v) == 1) {
        if (s_dk) gow3_dk_capture_burst(v);
    } else if (sscanf(line, "tracelog %d", &v) == 1) {
        /* "tracelog N [prog...]": N frames traced in the log only, the draws of up to 8 programs when given (A298) */
        int progs[8], count = 0, used = 0, n = 0;
        const char *q = line + 8;
        sscanf(q, " %*d%n", &used);
        q += used;
        while (count < 8 && sscanf(q, " %d%n", &progs[count], &n) == 1) count++, q += n;
        if (s_dk) gow3_dk_trace_log(v, progs, count);
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "[CMD] tracelog %d (%d programas)\n", v, count);
    } else if (sscanf(line, "abscope %d", &v) == 1) {
        if (s_dk) gow3_dk_set_ab_scope(v);
    } else if (sscanf(line, "specmemo %d", &v) == 1) {
        if (s_dk) gow3_dk_set_spec_memo(v);
    } else if (sscanf(line, "tmemo %d", &v) == 1) {
        extern void gow3_dk_set_tex_memo(int on); /* A261 */
        if (s_dk) gow3_dk_set_tex_memo(v);
    } else if (sscanf(line, "afront %d", &v) == 1) {
        extern void gow3_dk_set_addr_fronts(int on); /* A261 */
        if (s_dk) gow3_dk_set_addr_fronts(v);
    } else if (sscanf(line, "drawfast %d", &v) == 1) {
        extern void gow3_dk_set_draw_fast(int on);
        if (s_dk) gow3_dk_set_draw_fast(v);
    } else if (sscanf(line, "psrapido %d", &v) == 1) {
        extern void gow3_dk_set_ps_fast(int on); /* A342 */
        if (s_dk) gow3_dk_set_ps_fast(v);
    } else if (sscanf(line, "progrep %d", &v) == 1) {
        extern void gow3_dk_set_prog_repeat(int on); /* A343 */
        if (s_dk) gow3_dk_set_prog_repeat(v);
    } else if (sscanf(line, "occlkey %d", &v) == 1) {
        extern void gow3_dk_set_occl_key(int depth_in_key, int repeat);
        if (s_dk) gow3_dk_set_occl_key(v, -1);
    } else if (sscanf(line, "occlrep %d", &v) == 1) {
        extern void gow3_dk_set_occl_key(int depth_in_key, int repeat);
        if (s_dk) gow3_dk_set_occl_key(-1, v);
    } else if (sscanf(line, "occl %d", &v) == 1) {
        if (s_dk) gow3_dk_set_occlusion(v);
    } else if (sscanf(line, "estadopadrao %d", &v) == 1) {
        g_gnm_hw_init = v != 0; /* A356: issue #9 */
    } else if (sscanf(line, "topcut %f", &f) == 1) {
        int mode = 0;
        sscanf(line, "topcut %*f %d", &mode);
        if (s_dk) gow3_dk_set_top_cut(f, mode);
    } else {
        gpu_live_note("[CMD] desconhecido: ", line);
        return;
    }
    gpu_live_note("[CMD] ", line);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[CMD] %s\n", line);
        gow3_log_flush();
    }
}

void gpu_on_fill(uint64_t address, uint32_t bytes, uint32_t value) {
    if (s_dk) gow3_dk_fill(address, bytes, value);
    else gow3_render_fill(address, bytes, value);
}

/* Video out buffers (sceVideoOutRegisterBuffers) */
#define VIDEO_BUFFERS 16
static uint64_t s_video_addr[VIDEO_BUFFERS];
static uint32_t s_video_w, s_video_h;

void gpu_register_buffers(int start, const uint64_t *addresses, int count, uint32_t width, uint32_t height) {
    for (int i = 0; i < count && start + i < VIDEO_BUFFERS; i++) s_video_addr[start + i] = addresses[i];
    s_video_w = width;
    s_video_h = height;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[GPU] %d buffers de video registrados (%ux%u), primeiro em 0x%llx\n", count, width,
                height, count ? (unsigned long long)addresses[0] : 0ULL);
        gow3_log_flush();
    }
}

/* sdmc:/switch/gow3/dump_frames: a few presented frames are saved as PPM images */
static void dump_frame(void) {
    static int enabled = -1;
    struct stat st;
    if (enabled < 0) enabled = !stat("sdmc:/switch/gow3/dump_frames", &st);
    if (!enabled || (s_frames != 120 && s_frames != 600 && s_frames % 1500)) return;
    static uint8_t pixels[1280 * 720 * 4];
    if (s_width > 1280 || s_height > 720) return;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadPixels(0, 0, s_width, s_height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/switch/gow3/frame_%05llu.ppm", (unsigned long long)s_frames);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", s_width, s_height);
    for (int y = s_height - 1; y >= 0; y--) /* GL rows are bottom first */
        for (int x = 0; x < s_width; x++) fwrite(pixels + (y * s_width + x) * 4, 1, 3, f);
    fclose(f);
}

static void present_frame(int index) {
    uint64_t addr = index >= 0 && index < VIDEO_BUFFERS ? s_video_addr[index] : 0;
    if (s_dk) { /* the deko3d renderer presents itself (and clears when nothing was drawn) */
        gow3_dk_present(addr, s_video_w, s_video_h);
        s_frames++;
        return;
    }
    if (!addr || !gow3_render_present(addr, s_video_w, s_video_h)) {
        glViewport(0, 0, s_width, s_height);
        glClearColor(0.10f, 0.02f, 0.02f, 1.0f); /* Spartan dark crimson: nothing drawn there yet */
        glClear(GL_COLOR_BUFFER_BIT);
    }
    dump_frame();
    eglSwapBuffers(s_display, s_surface);
    s_frames++;
}

/* Where a frame's time goes, reported every 300 frames: CPU time of the GPU thread in submits
 * (state translation, uploads, GL calls), in present (blit, eglSwapBuffers: vsync and GPU
 * back-pressure) and waiting for the game, plus the GPU's own time per frame from GL_TIMESTAMP
 * queries read back a few frames later without blocking. */
enum { TimeSubmit, TimeIdle, TimePresent, TimeKinds };
static uint64_t s_time[TimeKinds], s_time_frames;
static uint64_t s_gpu_ns, s_gpu_frames;
#define STAMPS 4
static GLuint s_stamp[STAMPS];
static uint64_t s_stamp_frame[STAMPS];
static uint64_t s_last_stamp;

static void gpu_timestamp(void) {
    if (!s_stamp[0]) glGenQueries(STAMPS, s_stamp);
    const int slot = (int)(s_frames % STAMPS);
    /* the query written STAMPS frames ago, if the GPU got there */
    if (s_stamp_frame[slot]) {
        GLint ready = 0;
        glGetQueryObjectiv(s_stamp[slot], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready) {
            GLuint64 t = 0;
            glGetQueryObjectui64v(s_stamp[slot], GL_QUERY_RESULT, &t);
            if (s_last_stamp && t > s_last_stamp && s_stamp_frame[slot] == s_frames - STAMPS) {
                s_gpu_ns += t - s_last_stamp;
                s_gpu_frames++;
            }
            s_last_stamp = t;
        } else {
            s_last_stamp = 0; /* a gap: the next delta would span several frames */
        }
    }
    glQueryCounter(s_stamp[slot], GL_TIMESTAMP);
    s_stamp_frame[slot] = s_frames;
}

void gow3_render_phase_report(char *out, size_t size, double frames);

static void report_times(void) {
    if (!g_gow3_log_file || !s_time_frames) return;
    const double n = (double)s_time_frames;
    char phases[2400];
    if (s_dk) gow3_dk_gpu_time(&s_gpu_ns, &s_gpu_frames);
    if (s_dk) gow3_dk_phase_report(phases, sizeof(phases), n);
    else gow3_render_phase_report(phases, sizeof(phases), n);
    {
        static char line[2900];
        snprintf(line, sizeof(line),
                 "[GPU TEMPO] por frame (%llu frames): submit %.1f ms, present %.1f ms, esperando o jogo %.1f ms; GPU %.1f ms (%llu medidos); %s",
                 (unsigned long long)s_time_frames, armTicksToNs(s_time[TimeSubmit]) / 1e6 / n,
                 armTicksToNs(s_time[TimePresent]) / 1e6 / n, armTicksToNs(s_time[TimeIdle]) / 1e6 / n,
                 s_gpu_frames ? s_gpu_ns / 1e6 / (double)s_gpu_frames : 0.0, (unsigned long long)s_gpu_frames, phases);
        fprintf(g_gow3_log_file, "%s\n", line);
        gow3_log_flush();
        gpu_live_note("", line);
    }
    /* the GPU thread's time outside the draws: the copy kernel run on the CPU, the waits for the
     * game (WAIT_REG_MEM) */
    {
        static uint64_t last_copy_ns, last_copy_bytes, last_wait_ns;
        const GnmStats *g = gnm_stats();
        fprintf(g_gow3_log_file, "[GPU TEMPO] envios adiados ate o proximo item: %llu (%llu esperaram os %d ms)\n",
                (unsigned long long)s_defer_waits, (unsigned long long)s_defer_timeouts, (int)(DEFER_NS / 1000000));
        s_defer_waits = s_defer_timeouts = 0;
        {
            char t[200];
            snprintf(t, sizeof(t), "jogo contido no envio (throttle %d): %llu esperas, %.2f ms por frame, %llu esgotadas (%d ms)", s_throttle,
                     (unsigned long long)s_throttle_waits, s_throttle_ns / 1e6 / 300.0, (unsigned long long)s_throttle_timeouts,
                     (int)(THROTTLE_NS / 1000000));
            fprintf(g_gow3_log_file, "[GPU TEMPO] %s\n", t);
            gpu_live_note("[GPU TEMPO] ", t);
        }
        s_throttle_waits = s_throttle_timeouts = s_throttle_ns = 0;
        fprintf(g_gow3_log_file, "[GPU TEMPO] fora dos draws: copias na CPU %.1f ms (%.1f MB), esperas pelo jogo %.1f ms por frame\n",
                (g->copy_ns - last_copy_ns) / 1e6 / n, (g->copy_bytes - last_copy_bytes) / 1048576.0 / n, (g->wait_ns - last_wait_ns) / 1e6 / n);
        last_copy_ns = g->copy_ns; last_copy_bytes = g->copy_bytes; last_wait_ns = g->wait_ns;
        gow3_log_flush();
    }
    memset(s_time, 0, sizeof(s_time));
    s_time_frames = s_gpu_ns = s_gpu_frames = 0;
}

/* The GPU thread's work: command buffers from the queue and frames to present, until gpu_stop */
static void gpu_work_loop(void) {
    present_frame(-1);
    s_state = 1;
    ueventSignal(&s_ready);
    while (!s_quit) {
        mutexLock(&s_qlock);
        if (!s_count) {
            mutexUnlock(&s_qlock);
            s_stage = "ocioso";
            const uint64_t t0 = armGetSystemTick();
            waitSingle(waiterForUEvent(&s_work), -1);
            s_time[TimeIdle] += armGetSystemTick() - t0;
            continue;
        }
        if (s_defer_submits && s_count == 1 && s_queue[s_head].type == ITEM_SUBMIT) {
            mutexUnlock(&s_qlock);
            s_stage = "esperando o proximo envio";
            const uint64_t t0 = armGetSystemTick();
            const Result rc = waitSingle(waiterForUEvent(&s_work), DEFER_NS);
            s_time[TimeIdle] += armGetSystemTick() - t0;
            s_defer_waits++;
            if (R_FAILED(rc)) s_defer_timeouts++;
            mutexLock(&s_qlock);
        }
        WorkItem item = s_queue[s_head];
        s_head = (s_head + 1) % QUEUE_SIZE;
        s_count--;
        mutexUnlock(&s_qlock);
        s_items++;
        if (s_dk) { extern void gow3_dk_gpu_lock_yield(void); gow3_dk_gpu_lock_yield(); } /* gow3_render_dk.cpp */
        if (item.type == ITEM_SUBMIT) {
            s_stage = "submit";
            s_cur_queued_ns = item.queued_ns;
            s_submits_started++;
            const uint64_t t0 = armGetSystemTick();
            gnm_execute(item.count, item.addrs, item.sizes);
            s_submits_done++;
            s_time[TimeSubmit] += armGetSystemTick() - t0;
        } else {
            GnmFrameStats f = gnm_end_frame();
            if (g_gow3_log_file && (s_frames < 5 || !(s_frames % 300))) {
                Gow3RenderStats r = {0};
                if (s_dk) gow3_dk_stats(&r);
                else gow3_render_stats(&r);
                fprintf(g_gow3_log_file, "[GPU] frame %llu: %u draws, %u dispatches, %u PS; render: %llu desenhados, "
                        "sem alvo %llu, sem programa %llu, nao suportados %llu; %u programas (%u falhas), %u alvos; "
                        "apresentacoes %u (sem imagem %u); texturas: %llu carregadas, %u residentes (%u MB), "
                        "%llu alvos amostrados, %llu nao suportadas (ultima 0x%08x); compute executados %llu\n", (unsigned long long)s_frames, f.draws, f.dispatches,
                        f.pixel_shaders, (unsigned long long)r.drawn, (unsigned long long)r.skipped_no_target,
                        (unsigned long long)r.skipped_no_program, (unsigned long long)r.skipped_unsupported, r.programs,
                        r.program_failures, r.targets, r.presents_found, r.presents_missing,
                        (unsigned long long)r.tex_loaded, r.tex_resident, r.tex_mb,
                        (unsigned long long)r.tex_target_binds, (unsigned long long)r.tex_unsupported, r.tex_last_unsupported,
                        (unsigned long long)r.dispatches_run);
                gow3_log_flush();
            }
            const uint64_t t0 = armGetSystemTick();
            if (!s_dk) gpu_timestamp();
            present_frame(item.index);
            s_time[TimePresent] += armGetSystemTick() - t0;
            if (++s_time_frames >= 300) report_times();
        }
    }
}

/* deko3d mode: the same loop, then the renderer's exit (no EGL to tear down) */
static void gpu_dk_loop(void) {
    gpu_work_loop();
    gow3_dk_exit();
}

static void gpu_main(void *arg) {
    (void)arg;
    t_is_gpu = 1;
    extern void gow3_guest_readable_gpu_thread(void); /* lazy_mem.c (A197) */
    gow3_guest_readable_gpu_thread();
    /* deko3d is the renderer (A249): the A229 beta needed sdmc:/switch/gow3/deko3d, which the package lacked, and the
     * testers ran the old OpenGL renderer (a blue menu). sdmc:/switch/gow3/opengl picks OpenGL (debug) */
    struct stat dk_flag;
    if (stat("sdmc:/switch/gow3/opengl", &dk_flag) != 0) {
        gow3_shader_set_log(render_log);
        gow3_dk_set_log(render_log);
        /* the notes of operator new and the C++ throws (switch_new.cpp) go through the GL
         * renderer's log: unset under deko3d, the aborts of logs 155-156 left no trace */
        gow3_render_set_log(render_log);
        s_dk = gow3_dk_init(s_width, s_height);
        if (s_dk) {
            gpu_dk_loop();
            return;
        }
        log_line("[GPU] deko3d indisponivel: usando OpenGL%s%s\n", "", "");
    }
    if (!egl_init()) {
        egl_exit();
        s_state = -1;
        ueventSignal(&s_ready);
        return;
    }
    log_line("[GPU] OpenGL %s (%s)\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    {
        /* whether linked programs can be saved and reloaded (a cache on the SD card) */
        GLint formats = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
        char count[16];
        snprintf(count, sizeof(count), "%d", formats);
        log_line("[GPU] formatos de programa binario: %s%s\n", count, "");
    }
    {
        struct mallinfo mi = mallinfo();
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[GPU] heap do host: %zu MB livres de %zu MB obtidos\n", (size_t)mi.fordblks >> 20,
                    (size_t)mi.arena >> 20);
            gow3_log_flush();
        }
    }
    gow3_shader_set_log(render_log);
    gow3_render_set_log(render_log);
    gow3_render_init(s_width, s_height);
    compile_start();
    gpu_work_loop();
    egl_exit();
}

/* Heap blocks the text console's framebuffer used stay mapped to the GPU after consoleExit, and
 * the kernel refuses them as thread stacks (InvalidCurrentMemory). Keep them out of the heap. */
static void quarantine_device_mapped_heap(void) {
    for (int i = 0; i < 16; i++) {
        void *probe = memalign(0x1000, 0x1000);
        if (!probe) return;
        MemoryInfo mi = {0};
        u32 pi;
        svcQueryMemory(&mi, &pi, (u64)(uintptr_t)probe);
        free(probe);
        if (!(mi.attr & MemAttr_IsDeviceMapped)) return;
        /* take the whole mapped block (never freed) */
        void *hold = memalign(0x1000, mi.size);
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[GPU] bloco do heap ainda mapeado na GPU isolado: %p (%llu KB)\n", hold,
                    (unsigned long long)(mi.size >> 10));
            gow3_log_flush();
        }
        if (!hold) return;
    }
}

bool gpu_start(int width, int height) {
    quarantine_device_mapped_heap();
    s_width = width;
    s_height = height;
    ueventCreate(&s_work, true);
    mutexInit(&s_qlock);
    ueventCreate(&s_ready, false);
    /* core 1, above the guest host threads so a busy game cannot starve presentation; 4 MB of
     * stack: the shader recompiler, SPIRV-Cross and Mesa's GLSL linker recurse deeply */
    Result rc = threadCreate(&s_thread, gpu_main, NULL, NULL, 0x400000, 0x2B, 1);
    if (R_SUCCEEDED(rc)) rc = threadStart(&s_thread);
    if (R_FAILED(rc)) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[GPU] falha ao criar a thread de GPU (0x%x)\n", rc);
            gow3_log_flush();
        }
        return false;
    }
    waitSingle(waiterForUEvent(&s_ready), -1);
    return s_state == 1;
}

bool gpu_running(void) { return s_state == 1; }

void gpu_status(char *out, size_t size) {
    snprintf(out, size, "gpu: %s (render: %s), fila %d, itens %llu, frames %llu", (const char *)s_stage,
             s_dk ? gow3_dk_stage() : gow3_render_stage(), s_count, (unsigned long long)s_items, (unsigned long long)s_frames);
}

/* false when full */
static bool enqueue(const WorkItem *item) {
    mutexLock(&s_qlock);
    bool ok = s_count < QUEUE_SIZE;
    if (ok) {
        s_queue[(s_head + s_count) % QUEUE_SIZE] = *item;
        s_count++;
    }
    mutexUnlock(&s_qlock);
    if (ok) ueventSignal(&s_work);
    return ok;
}

/* a present placed after the last present queued and before the submits behind it (s_flip_first) */
static bool enqueue_present_first(const WorkItem *item) {
    mutexLock(&s_qlock);
    bool ok = s_count < QUEUE_SIZE;
    if (ok) {
        int at = 0;
        for (int i = 0; i < s_count; i++)
            if (s_queue[(s_head + i) % QUEUE_SIZE].type == ITEM_PRESENT) at = i + 1;
        for (int i = s_count; i > at; i--) s_queue[(s_head + i) % QUEUE_SIZE] = s_queue[(s_head + i - 1) % QUEUE_SIZE];
        s_queue[(s_head + at) % QUEUE_SIZE] = *item;
        if (s_count > at) s_flips_ahead++, s_flip_jumped += (uint64_t)(s_count - at);
        s_count++;
    }
    mutexUnlock(&s_qlock);
    if (ok) ueventSignal(&s_work);
    return ok;
}

bool gpu_queue_submit(uint32_t count, const uint64_t *addrs, const uint32_t *sizes) {
    if (s_state != 1 || t_is_gpu) return false;
    if (s_throttle > 0 && (int64_t)(s_submits_queued - s_submits_done) >= s_throttle) {
        const uint64_t t0 = armTicksToNs(armGetSystemTick());
        uint64_t now = t0;
        while ((int64_t)(s_submits_queued - s_submits_done) >= s_throttle) {
            if (now - t0 > THROTTLE_NS) { s_throttle_timeouts++; break; }
            hle_sleep_ns(100000); /* switched out: the other guest threads run */
            now = armTicksToNs(armGetSystemTick());
        }
        s_throttle_waits++;
        s_throttle_ns += now - t0;
    }
    for (uint32_t done = 0; done < count;) {
        WorkItem item = {ITEM_SUBMIT, 0, 0, {0}, {0}, armTicksToNs(armGetSystemTick())};
        while (done < count && item.count < MAX_BUFFERS) {
            item.addrs[item.count] = addrs[done];
            item.sizes[item.count++] = sizes[done++];
        }
        /* the GPU thread needs the HLE lock to signal events: wait without holding it */
        s_submits_queued++; /* before the GPU thread can start it: gpu_sync_lag never below 0 */
        while (!enqueue(&item)) hle_sleep_ns(200000); /* the GPU thread needs the HLE lock: waits switched out */
    }
    return true;
}

bool gpu_is_gpu_thread(void) { return t_is_gpu; }

/* Where the game is relative to the submission the GPU thread processes (log 216: a draw's
 * packet that changes while the GPU thread reads it; the game writes it into a double buffer).
 * The lag counts the submissions the game queued after this one. */
int gpu_sync_lag(void) { return (int)(s_submits_queued - s_submits_started); }
void gnm_last_wait(uint64_t *addr, uint32_t *ref, uint32_t *val, uint64_t *release_ns);
void gpu_sync_info(char *out, size_t size) {
    const uint64_t now = armTicksToNs(armGetSystemTick());
    uint64_t addr, rel;
    uint32_t ref, val;
    gnm_last_wait(&addr, &ref, &val, &rel);
    const uint32_t cur = addr ? *(const volatile uint32_t *)(uintptr_t)addr : 0;
    snprintf(out, size, "jogo enviou %llu, thread de GPU no %llu (atraso %d), flips pedidos %llu, apresentados %llu; envio na fila ha %.1f ms; "
             "ultima espera 0x%llx != %u liberada com %u ha %.1f ms, agora %u; flipfirst %d: %llu flips adiantados (%llu envios pulados)", (unsigned long long)s_submits_queued,
             (unsigned long long)s_submits_started, gpu_sync_lag(), (unsigned long long)s_presents_queued, (unsigned long long)s_frames,
             (now - s_cur_queued_ns) / 1e6, (unsigned long long)addr, ref, val, rel ? (now - rel) / 1e6 : -1.0, cur, s_flip_first,
             (unsigned long long)s_flips_ahead, (unsigned long long)s_flip_jumped);
}

void gpu_present(int index) {
    if (s_state != 1) return;
    WorkItem item = {ITEM_PRESENT, index, 0, {0}, {0}, 0};
    s_presents_queued++;
    if (!(s_flip_first && index >= 0 ? enqueue_present_first(&item) : enqueue(&item))) s_presents_dropped++;
}

uint64_t gpu_frames(void) { return s_frames; }

void gpu_stop(void) {
    if (s_state != 1) return;
    s_quit = 1;
    ueventSignal(&s_work);
    threadWaitForExit(&s_thread);
    threadClose(&s_thread);
    s_state = 0;
}
