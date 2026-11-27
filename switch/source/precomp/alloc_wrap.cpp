// gow3 (Switch, A210): malloc and friends routed to rpmalloc (per-thread heaps) while the console pre-loading runs.
//
// newlib's malloc has one lock: the pre-loading's threads (translation, UAM) allocate all the time, and on the console
// two of them made each program slower than one thread alone (0.41 s against 0.17-0.23 s). The linker wraps malloc,
// free, calloc, realloc, memalign, aligned_alloc and posix_memalign (switch/Makefile); while g_rp_on is set new blocks
// come from rpmalloc, with a 16-byte header before them (a tag made from their address, the offset to rpmalloc's block
// and the size) so free and realloc tell them apart from newlib's at any time. Off (the game), every call goes straight
// to newlib, and free looks at nothing until rpmalloc was used once.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "rpmalloc_nx.hpp"

extern "C" {
void* __real_malloc(size_t size);
void __real_free(void* p);
void* __real_calloc(size_t n, size_t size);
void* __real_realloc(void* p, size_t size);
void* __real_memalign(size_t align, size_t size);
int __real_posix_memalign(void** out, size_t align, size_t size);
void* __real_aligned_alloc(size_t align, size_t size);
struct _reent;
void __real__free_r(struct _reent* r, void* p);
void* __real__realloc_r(struct _reent* r, void* p, size_t size);
}

namespace {
struct Header {
    uint64_t tag;
    uint32_t offset; /* from rpmalloc's block to the user pointer */
    uint32_t size;
};
static_assert(sizeof(Header) == 16);
constexpr uint64_t Magic = 0x6f773372705a11c0ull;
volatile bool g_used = false;
thread_local bool t_ready = false;
/* A283: a thread that asked for rpmalloc in the game (gow3_rp_thread_use) */
thread_local bool t_rp = false;

inline uint64_t TagOf(const void* p) { return Magic ^ uint64_t(uintptr_t(p)); }
inline Header* HeaderOf(void* p) { return reinterpret_cast<Header*>(static_cast<char*>(p) - sizeof(Header)); }
inline bool Ours(void* p) { return g_used && p && HeaderOf(p)->tag == TagOf(p); }

void* RpAlloc(size_t size, size_t align) {
    if (!t_ready) {
        gow3rp::rpmalloc_thread_initialize();
        t_ready = true;
    }
    if (align < 16) align = 16;
    if (size > 0xffffffffull - align - 64) return nullptr;
    char* base = static_cast<char*>(gow3rp::rpmalloc(size + align + sizeof(Header)));
    if (!base) return nullptr;
    const uintptr_t user = (uintptr_t(base) + sizeof(Header) + align - 1) & ~uintptr_t(align - 1);
    Header* h = reinterpret_cast<Header*>(user - sizeof(Header));
    h->tag = TagOf(reinterpret_cast<void*>(user));
    h->offset = uint32_t(user - uintptr_t(base));
    h->size = uint32_t(size);
    return reinterpret_cast<void*>(user);
}
void RpFree(void* p) {
    Header* h = HeaderOf(p);
    h->tag = 0;
    gow3rp::rpfree(static_cast<char*>(p) - h->offset);
}
} // namespace

extern "C" {
volatile int g_rp_on = 0;

/* rpmalloc's spans, from the regular heap (aligned to 64 KiB, rpmalloc's span size) */
void* gow3rp_os_map(size_t size, size_t* offset) {
    *offset = 0;
    return __real_memalign(65536, size);
}
void gow3rp_os_unmap(void* address, size_t, size_t offset, size_t release) {
    if (release) __real_free(static_cast<char*>(address) - offset); /* a partial unmap (decommit) keeps the memory */
}

static bool RpInit() {
    gow3rp::rpmalloc_config_t config{};
    config.span_map_count = 1; /* (A214) each 64 KiB span its own block: given back alone, not when 64 neighbours are */
    config.memory_map = [](size_t size, size_t* offset) { return gow3rp_os_map(size, offset); };
    config.memory_unmap = [](void* address, size_t size, size_t offset, size_t release) {
        gow3rp_os_unmap(address, size, offset, release);
    };
    gow3rp::rpmalloc_initialize_config(&config);
    return true;
}
static void RpInitOnce() {
    static const bool initialized = RpInit(); /* thread-safe (guarded static) */
    (void)initialized;
}

/* main.c: on before the pre-loading, off after it (what stays allocated is freed where it came from) */
void gow3_rp_enable(int on) {
    if (on) {
        RpInitOnce();
        g_used = true;
    }
    g_rp_on = on;
}

/* A283: the renderer's threads (GPU, translation, UAM, burst helpers) on rpmalloc in the game, the game's own threads on
 * newlib. 2026-12-07 (Olympus, Bas510, 15-17 fps): the GPU thread spent 24% of its samples in malloc/free, 16% waiting
 * for newlib's one lock against the translation threads' and the game's mallocs. live_cmd "rpmalloc 0|1" (gpu_gl.c);
 * sdmc:/switch/gow3/dk_sem_rpmalloc: off from the start. Blocks keep their heap whatever the switch says. */
volatile int g_rp_threads = 1;
/* set at the first gow3_rp_thread_use: before it no malloc reads the thread_local (the process' first mallocs run
 * before libnx sets up TLS; A283 read it in every malloc and never reached the log) */
volatile int g_rp_armed = 0;
void gow3_rp_threads_set(int on) { g_rp_threads = on != 0; }
void gow3_rp_thread_use(void) {
    RpInitOnce();
    g_used = true;
    t_rp = true;
    g_rp_armed = 1;
}

/* the calling thread is done with rpmalloc (A216): its span cache given back to newlib's heap (no global cache to keep
 * it); its live blocks stay valid and are freed as usual */
void gow3_rp_thread_done(void) {
    if (!t_ready) return;
    gow3rp::rpmalloc_thread_finalize(1);
    t_ready = false;
}

/* (A283) in the game only small blocks: single 64 KiB spans, whose thread cache is bounded (MAX_THREAD_SPAN_CACHE; the
 * large spans' caches hold up to ~100 blocks per size class), and never the GPU's memory blocks (deko3d, 4 KiB aligned) */
static inline bool UseRp(size_t size, size_t align = 16) {
    return g_rp_on || (g_rp_armed && g_rp_threads && size <= 16384 && align <= 64 && t_rp);
}

void* __wrap_malloc(size_t size) { return UseRp(size) ? RpAlloc(size, 16) : __real_malloc(size); }
void __wrap_free(void* p) {
    if (Ours(p)) RpFree(p);
    else __real_free(p);
}
void* __wrap_calloc(size_t n, size_t size) {
    if (size && n > SIZE_MAX / size) return nullptr;
    if (!UseRp(n * size)) return __real_calloc(n, size);
    void* p = RpAlloc(n * size, 16);
    if (p) std::memset(p, 0, n * size);
    return p;
}
void* __wrap_realloc(void* p, size_t size) {
    if (!p) return __wrap_malloc(size);
    if (!Ours(p)) return __real_realloc(p, size); /* newlib's stays newlib's */
    const size_t old = HeaderOf(p)->size;
    void* q = UseRp(size) ? RpAlloc(size, 16) : __real_malloc(size);
    if (!q) return nullptr;
    std::memcpy(q, p, old < size ? old : size);
    RpFree(p);
    return q;
}
void* __wrap_memalign(size_t align, size_t size) { return UseRp(size, align) ? RpAlloc(size, align) : __real_memalign(align, size); }
void* __wrap_aligned_alloc(size_t align, size_t size) { return UseRp(size, align) ? RpAlloc(size, align) : __real_aligned_alloc(align, size); }
/* newlib's own frees and reallocs (A211: setvbuf takes its buffer from malloc, ours then, and fclose gave it back with
 * _free_r: a crash in _free_r at the first big file) */
void __wrap__free_r(struct _reent* r, void* p) {
    if (Ours(p)) RpFree(p);
    else __real__free_r(r, p);
}
void* __wrap__realloc_r(struct _reent* r, void* p, size_t size) {
    if (!Ours(p)) return __real__realloc_r(r, p, size);
    return __wrap_realloc(p, size);
}
int __wrap_posix_memalign(void** out, size_t align, size_t size) {
    if (!UseRp(size, align)) return __real_posix_memalign(out, align, size);
    *out = RpAlloc(size, align);
    return *out ? 0 : 12; /* ENOMEM */
}
}
