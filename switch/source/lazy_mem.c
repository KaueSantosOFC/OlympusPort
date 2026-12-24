/* Memory on demand for the game's large reservations.
 *
 * The game maps its GPU memory pool up front (1426 MB of direct memory, plus 128 MB more) and its
 * engine allocates two ~512 MB arenas at start-up; on the PS4 much of that is never written (the
 * GPU renders here into GL textures, arenas fill as the game goes). These reservations therefore
 * get only address space, and 2 MB of heap is mapped into a chunk the first time something
 * touches it: the data abort enters __wrap___libnx_exception_entry (lazy_mem_entry.s), which maps
 * the chunk and resumes the access with svcReturnFromException.
 *
 * svcMapMemory maps only into the stack region (2 GB). The loader puts the main thread's stack
 * somewhere inside it, so the free space comes in up to two spans: they are taken at start-up,
 * before other thread stacks scatter over them, as slices that reservations are carved from.
 * A slice that can hold the GPU pool keeps room for it, since it cannot be split.
 *
 * Kernel accesses (IPC buffers of file reads) do not fault into user code: callers commit those
 * ranges first with lazy_mem_commit_range.
 *
 * What does not fit in the stack region (the engine's 1090 MB arena, next to the GPU pool: log
 * 138 crashed with the heap exhausted, the arena all taken from it) goes to the ASLR region as
 * code memory: each chunk of heap mapped with svcMapProcessCodeMemory and made read-write with
 * svcSetProcessMemoryPermission (the state of an NRO's .data), on our own process handle.
 */
#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include "../include/lazy_mem.h"
#include "../include/x64ctx.h"

#define CHUNK (2u << 20)
#define REGIONS 16
#define SLICES 4
/* the game's GPU pool (sceKernelMapDirectMemory): 0x59200000 with the stock 1.25 GiB Video Arena,
 * larger with the arena patch (main.c) */
static size_t s_pool_size = 0x59200000;
#define POOL_SIZE s_pool_size
#define STACK_ROOM (32u << 20)        /* left free in each span for thread stacks */

typedef struct {
    uintptr_t base;
    size_t size;
    uint8_t *mapped; /* per chunk */
    void **src;      /* per chunk: the heap block mapped there (A276: given back with lazy_mem_give_back) */
    uint8_t *back;   /* per chunk: given back and not touched since */
    bool code;       /* in the ASLR region, as code memory */
} Region;

typedef struct {
    uintptr_t base;
    size_t size, used;
    size_t pool_room; /* kept at the start for the GPU pool (0: none) */
} Slice;

static Region s_regions[REGIONS];
static int s_count;
static Slice s_slices[SLICES];
static int s_slice_count;
static Mutex s_lock;
static bool s_code_ok = true; /* the code memory path works (lazy_mem_selftest) */
static Result s_code_rc;
static Handle s_self = INVALID_HANDLE;

/* Our own process handle, from hbloader (the console). Eden loads the NRO itself and gives none;
 * getting one there as hbloader does (CUR_PROCESS_HANDLE sent to ourselves, from a thread) broke
 * the stack region under Eden, which does not deliver data aborts to us anyway */
static Handle self_handle(void) {
    if (s_self == INVALID_HANDLE) s_self = envGetOwnProcessHandle();
    return s_self;
}
static volatile uint64_t s_committed_chunks, s_faults;

static uint64_t s_stack_addr, s_stack_size, s_main_stack, s_main_stack_size;
static struct { uint64_t addr, size; uint32_t type; } s_used[16]; /* what occupies the stack region */
static int s_used_blocks;

void lazy_mem_init(size_t size) {
    (void)size;
    self_handle();
    MemoryInfo mi = {0};
    u32 pi;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (uint64_t)(uintptr_t)&mi))) {
        s_main_stack = mi.addr;
        s_main_stack_size = mi.size;
    }
    svcGetInfo(&s_stack_addr, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&s_stack_size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
    /* free spans of the stack region, walked with svcQueryMemory */
    for (uint64_t at = s_stack_addr; at < s_stack_addr + s_stack_size;) {
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || !mi.size) break;
        const uint64_t end = mi.addr + mi.size > s_stack_addr + s_stack_size ? s_stack_addr + s_stack_size : mi.addr + mi.size;
        if (mi.type != MemType_Unmapped && s_used_blocks < 16) {
            s_used[s_used_blocks].addr = mi.addr;
            s_used[s_used_blocks].size = mi.size;
            s_used[s_used_blocks++].type = mi.type;
        }
        if (mi.type == MemType_Unmapped && s_slice_count < SLICES) {
            const uint64_t start = (at + CHUNK - 1) & ~(uint64_t)(CHUNK - 1);
            if (end > start + STACK_ROOM + (64u << 20)) {
                const size_t len = (size_t)(end - start - STACK_ROOM) & ~(size_t)(CHUNK - 1);
                virtmemLock();
                if (virtmemAddReservation((void *)start, len)) {
                    s_slices[s_slice_count].base = start;
                    s_slices[s_slice_count].size = len;
                    s_slice_count++;
                }
                virtmemUnlock();
            }
        }
        at = end;
    }
    /* the GPU pool keeps the start of the smallest slice that holds it */
    int pick = -1;
    for (int i = 0; i < s_slice_count; i++)
        if (s_slices[i].size >= POOL_SIZE && (pick < 0 || s_slices[i].size < s_slices[pick].size)) pick = i;
    if (pick >= 0) s_slices[pick].pool_room = POOL_SIZE;
}

void lazy_mem_set_pool_size(size_t size) { s_pool_size = size; }

/* The large reservations (the GPU pool, the engine's 1090 MB arena) always in the ASLR region as
 * code memory (log 203). Where they went depended on where the kernel put the main stack, at
 * random: the pool in the stack region only when a 1938 MB span was left (the main stack near an
 * end), otherwise the pool in the ASLR region and the arena in the stack region; the water missing
 * and the dark rectangles came with the second layout (three launches) and not with the first.
 * One layout every launch (everything from 100 MB up). sdmc:/switch/gow3/mem_stack_region: the old choice. */
static bool s_force_code = true;
#define FORCE_CODE_MIN ((size_t)100 << 20) /* the 128 MB direct mapping and the ~512 MB arenas too */
void lazy_mem_set_force_code(bool on) { s_force_code = on; }

/* The near region (log 205): 896 MB right after the engine's 1090 MB arena, in the same span.
 * The engine keeps pointers as 32-bit offsets relative to where it writes them (its draw packets,
 * in the arena) and rebuilds them with the offset alone; on the PS4 the blocks they point to are
 * never 2 GB away, here the host heap and the code-memory spans the kernel places at random were
 * tens or hundreds of GB away: the rebuilt pointer wrapped by a multiple of 4 GB, and which one
 * could not be told from the pointer (the water's stream landed in the arena, zeros; the particles'
 * streams were in the arena and got moved). The game's larger blocks (direct and flexible memory,
 * mallocs of 64 KB and up) come from here (x64ctx.c near_alloc): arena start to near region end is
 * 1986 MB, so the rebuilt pointer is exact, whatever the launch. sdmc:/switch/gow3/mem_no_near: off */
#define NEAR_SIZE ((size_t)896 << 20)
static uintptr_t s_near_base;
static size_t s_near_size;
static bool s_near_on = true;
void lazy_mem_set_near(bool on) { s_near_on = on; }
bool lazy_mem_near_region(uintptr_t *base, size_t *size) {
    if (!s_near_base) return false;
    *base = s_near_base, *size = s_near_size;
    return true;
}

bool lazy_mem_pool_fits(void) {
    /* the GPU pool or, failing that, the engine's 1090 MB arena on demand: with neither, both
     * come out of the heap and the engine does not start (log 108); with the arena alone the
     * pool from the heap still fits (log 105) */
    for (int i = 0; i < s_slice_count; i++)
        if (s_slices[i].pool_room || s_slices[i].size >= ((size_t)1090 << 20)) return true;
    return false;
}

/* Space left in a slice for reservations other than the pool */
static size_t room_left(const Slice *s) {
    const size_t used = s->used > s->pool_room ? s->used : s->pool_room;
    return s->size - used;
}

void *lazy_mem_reserve(size_t size) {
    size = (size + CHUNK - 1) & ~(size_t)(CHUNK - 1);
    mutexLock(&s_lock);
    void *addr = NULL;
    const bool to_code = s_force_code && size >= FORCE_CODE_MIN && s_code_ok && s_self != INVALID_HANDLE;
    if (s_count < REGIONS && !to_code) {
        if (size == POOL_SIZE) { /* the room kept for it */
            for (int i = 0; i < s_slice_count && !addr; i++) {
                if (!s_slices[i].pool_room) continue;
                addr = (void *)s_slices[i].base;
                if (s_slices[i].used < POOL_SIZE) s_slices[i].used = POOL_SIZE;
                s_slices[i].pool_room = 0;
            }
        }
        if (!addr) {
            /* the slice with the least room that fits: large spans stay whole for large requests */
            int best = -1;
            for (int i = 0; i < s_slice_count; i++)
                if (room_left(&s_slices[i]) >= size && (best < 0 || room_left(&s_slices[i]) < room_left(&s_slices[best])))
                    best = i;
            if (best >= 0) {
                Slice *s = &s_slices[best];
                if (s->used < s->pool_room) s->used = s->pool_room;
                addr = (void *)(s->base + s->used);
                s->used += size;
            }
        }
    }
    bool code = false;
    /* the engine's arena (the first large request that is not the GPU pool) with the near region */
    const bool with_near = to_code && s_near_on && !s_near_base && size >= FORCE_CODE_MIN * 10 && size != POOL_SIZE;
    const size_t span_size = size + (with_near ? NEAR_SIZE : 0);
    if (!addr && s_count < REGIONS && s_code_ok && s_self != INVALID_HANDLE) {
        virtmemLock();
        void *span = virtmemFindCodeMemory(span_size + CHUNK, 0x10000);
        if (span && virtmemAddReservation(span, span_size + CHUNK)) {
            addr = (void *)(((uintptr_t)span + CHUNK - 1) & ~(uintptr_t)(CHUNK - 1));
            code = true;
        }
        virtmemUnlock();
    }
    const size_t chunks = (code ? span_size : size) / CHUNK;
    uint8_t *mapped = addr ? calloc(chunks, 2) : NULL; /* mapped[] then back[] */
    void **src = mapped ? calloc(chunks, sizeof(void *)) : NULL;
    if (mapped && !src) free(mapped), mapped = NULL;
    if (addr && mapped && code && with_near) {
        s_near_base = (uintptr_t)addr + size;
        s_near_size = NEAR_SIZE;
    }
    if (addr && mapped) {
        s_regions[s_count].base = (uintptr_t)addr;
        s_regions[s_count].size = code ? span_size : size;
        s_regions[s_count].mapped = mapped;
        s_regions[s_count].back = mapped + chunks;
        s_regions[s_count].src = src;
        s_regions[s_count].code = code;
        s_count++;
    } else {
        addr = NULL;
    }
    mutexUnlock(&s_lock);
    if (g_gow3_log_file) {
        if (addr && code)
            fprintf(g_gow3_log_file, "[MEM] %zu MB sob demanda em %p (regiao ASLR, como memoria de codigo)%s\n", size >> 20, addr,
                    s_near_base == (uintptr_t)addr + size ? ", seguida da regiao proxima de 896 MB" : "");
        else if (addr)
            fprintf(g_gow3_log_file, "[MEM] %zu MB sob demanda em +%llu MB da regiao de stack\n", size >> 20,
                    (unsigned long long)(((uintptr_t)addr - s_stack_addr) >> 20));
        else
            fprintf(g_gow3_log_file, "[MEM] sem espaco para reservar %zu MB sob demanda\n", size >> 20);
    }
    return addr;
}

static uint64_t s_given_back, s_give_backs, s_came_back; /* chunks (A276) */
/* A276d: why a chunk could not be mapped (log of 2026-12-06: the game's memcpy into the level pool crashed after 978 MB
 * given back and 574 MB mapped again; that build did not say why). why: 1 memalign, 2 map, 3 permission */
static volatile uint64_t s_fail_addr, s_fail_count;
static volatile uint32_t s_fail_rc, s_fail_why;
static void (*s_came_back_cb)(uint64_t addr, uint64_t pc);
void lazy_mem_on_came_back(void (*cb)(uint64_t addr, uint64_t pc)) { s_came_back_cb = cb; }

/* A325 (2026-12-17): the heap blocks behind the chunks, 2 MB aligned. A chunk from memalign(0x1000, 2 MB) starts at any
 * 4 KB of a 2 MB block of the heap, and the kernel can then map its alias only with 4 KB pages: the ~1.2 GB the game
 * uses were all 4 KB pages, and the A57's TLB (1024 entries) covers 4 MB of them. Aligned, the alias is one 2 MB block
 * (the heap's own mapping is: same speed read in place). Pointer chase over 64 MB at start-up (tlb_teste.c): 172 ns per
 * random line from 4 KB aligned blocks, 138 ns from 2 MB aligned ones. memalign(2 MB, 2 MB) one at a time would leave
 * a ~2 MB hole before each (the heap's 16-byte header comes first), so they are carved from 32 MB superblocks (at most
 * one 2 MB hole each, given back to the heap by memalign); a superblock all given back (lazy_mem_give_back) goes back to
 * the heap. Without room for one: a single aligned block, then the old 4 KB aligned one.
 * sdmc:/switch/gow3/mem_blocos_4k: the old way only. */
#define SB_CHUNKS 16
#define SB_MAX 192
typedef struct {
    uint8_t *base;
    uint32_t used; /* slots in use, one bit each */
} Super;
static Super s_super[SB_MAX];
static int s_super_count;
static bool s_align_on = true;
static uint64_t s_src_super, s_src_single, s_src_4k; /* chunks mapped from each kind of block */
/* A367: 2 MB of the loader's pages for each code block codigo_2m.c moved (free heap that malloc cannot reach): used only
 * when the heap has no 2 MB aligned block left, before the 4 KB aligned way (they are in 4 KB pages too) */
#define DON_MAX 32
static void *s_don[DON_MAX];
static int s_don_count, s_don_total;
static uintptr_t s_don_lo = UINTPTR_MAX, s_don_hi;
static uint64_t s_src_don;
static bool s_don_first; /* lazy_mem_selftest: its code memory chunk from a lent one, so that path is checked at start */

void lazy_mem_donate(void *chunk) {
    mutexLock(&s_lock);
    if (s_don_total < DON_MAX) {
        s_don[s_don_count++] = chunk;
        s_don_total++;
        if ((uintptr_t)chunk < s_don_lo) s_don_lo = (uintptr_t)chunk;
        if ((uintptr_t)chunk + CHUNK > s_don_hi) s_don_hi = (uintptr_t)chunk + CHUNK;
    }
    mutexUnlock(&s_lock);
}

/* under s_lock */
static void *src_alloc(void) {
    if (s_don_first && s_don_count) {
        s_don_first = false;
        s_src_don++;
        return s_don[--s_don_count];
    }
    if (s_align_on) {
        for (int i = 0; i < s_super_count; i++) {
            const uint32_t free_slots = ~s_super[i].used & ((1u << SB_CHUNKS) - 1);
            if (!free_slots) continue;
            const int k = __builtin_ctz(free_slots);
            s_super[i].used |= 1u << k;
            s_src_super++;
            return s_super[i].base + (size_t)k * CHUNK;
        }
        if (s_super_count < SB_MAX) {
            uint8_t *b = memalign(CHUNK, (size_t)SB_CHUNKS * CHUNK);
            if (b) {
                s_super[s_super_count].base = b;
                s_super[s_super_count].used = 1;
                s_super_count++;
                s_src_super++;
                return b;
            }
        }
        void *one = memalign(CHUNK, CHUNK);
        if (one) {
            s_src_single++;
            return one;
        }
    }
    if (s_don_count) {
        s_src_don++;
        return s_don[--s_don_count];
    }
    void *p = memalign(0x1000, CHUNK);
    if (p) s_src_4k++;
    return p;
}

/* under s_lock */
static void src_free(void *p) {
    if ((uintptr_t)p >= s_don_lo && (uintptr_t)p < s_don_hi) {
        s_don[s_don_count++] = p;
        return;
    }
    for (int i = 0; i < s_super_count; i++) {
        const uintptr_t off = (uintptr_t)p - (uintptr_t)s_super[i].base;
        if (off >= (size_t)SB_CHUNKS * CHUNK) continue;
        s_super[i].used &= ~(1u << (off / CHUNK));
        if (!s_super[i].used) {
            free(s_super[i].base);
            s_super[i] = s_super[--s_super_count];
        }
        return;
    }
    free(p);
}

/* Maps the chunk holding `addr`; false when it is outside every region or memory ran out. `pc`: the faulting
 * instruction (0: a range committed before a kernel access) */
static bool commit(uintptr_t addr, uint64_t pc) {
    for (int r = 0; r < s_count; r++) {
        Region *g = &s_regions[r];
        if (addr - g->base >= g->size) continue;
        const size_t chunk = (addr - g->base) / CHUNK;
        mutexLock(&s_lock);
        bool ok = true;
        if (!g->mapped[chunk]) {
            void *src = src_alloc();
            ok = src != NULL;
            if (!ok) s_fail_why = 1, s_fail_rc = 0;
            if (ok) {
                memset(src, 0, CHUNK); /* the guest expects fresh memory to read as zero */
                const uint64_t dst = g->base + chunk * CHUNK;
                if (g->code) {
                    const Handle self = s_self;
                    Result rc = svcMapProcessCodeMemory(self, dst, (uint64_t)(uintptr_t)src, CHUNK);
                    if (R_FAILED(rc)) s_fail_why = 2, s_fail_rc = rc;
                    if (R_SUCCEEDED(rc)) {
                        rc = svcSetProcessMemoryPermission(self, dst, CHUNK, Perm_Rw);
                        if (R_FAILED(rc)) s_fail_why = 3, s_fail_rc = rc, svcUnmapProcessCodeMemory(self, dst, (uint64_t)(uintptr_t)src, CHUNK);
                    }
                    if (R_FAILED(rc)) s_code_rc = rc;
                    ok = R_SUCCEEDED(rc);
                } else {
                    const Result rc = svcMapMemory((void *)(uintptr_t)dst, src, CHUNK);
                    if (R_FAILED(rc)) s_fail_why = 2, s_fail_rc = rc;
                    ok = R_SUCCEEDED(rc);
                }
                if (ok) {
                    g->mapped[chunk] = 1;
                    g->src[chunk] = src;
                    s_committed_chunks++;
                    if (g->back[chunk]) {
                        g->back[chunk] = 0;
                        s_came_back++;
                        if (s_came_back_cb) s_came_back_cb(dst, pc);
                    }
                } else {
                    src_free(src);
                }
            }
            if (!ok) {
                s_fail_addr = addr;
                s_fail_count++;
            }
        }
        mutexUnlock(&s_lock);
        return ok;
    }
    return false;
}

void lazy_mem_commit_range(const void *ptr, size_t size) {
    if (!s_count || !size) return;
    const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)(CHUNK - 1);
    for (uintptr_t at = start; at < (uintptr_t)ptr + size; at += CHUNK) commit(at, 0);
}

/* A276 (step 3 of the memory work, 2026-12-06): unmaps the mapped chunks lying wholly inside [start, end) and frees
 * their heap blocks, at most `max` of them; the next access to one maps a fresh zero chunk again (commit). Only for
 * memory the game no longer uses (pool_trim.c: the level pool above its top). Returns how many were given back. */
int lazy_mem_give_back(uint64_t start, uint64_t end, int max) {
    static bool s_failed;
    if (s_failed || !s_count || end <= start) return 0;
    int n = 0;
    for (int r = 0; r < s_count && n < max; r++) {
        Region *g = &s_regions[r];
        if (end <= g->base || start >= g->base + g->size) continue;
        const uint64_t lo = start > g->base ? start : g->base, hi = end < g->base + g->size ? end : g->base + g->size;
        mutexLock(&s_lock);
        for (size_t c = (lo - g->base + CHUNK - 1) / CHUNK; c < (hi - g->base) / CHUNK && n < max; c++) {
            if (!g->mapped[c] || !g->src[c]) continue;
            const uint64_t dst = g->base + c * CHUNK;
            const Result rc = g->code ? svcUnmapProcessCodeMemory(s_self, dst, (uint64_t)(uintptr_t)g->src[c], CHUNK)
                                      : svcUnmapMemory((void *)(uintptr_t)dst, g->src[c], CHUNK);
            if (R_FAILED(rc)) {
                s_failed = true;
                if (g_gow3_log_file)
                    fprintf(g_gow3_log_file, "[MEM] devolver: desmapear 0x%llx falhou (rc 0x%x, regiao %d%s); devolucao desligada\n",
                            (unsigned long long)dst, rc, r, g->code ? ", codigo" : "");
                break;
            }
            src_free(g->src[c]);
            g->src[c] = NULL;
            g->mapped[c] = 0;
            g->back[c] = 1;
            s_committed_chunks--;
            n++;
        }
        mutexUnlock(&s_lock);
        if (s_failed) break;
    }
    s_given_back += n;
    s_give_backs += n > 0;
    return n;
}

/* Mapped chunks lying wholly inside [start, end) (for the reports) */
uint32_t lazy_mem_mapped_in(uint64_t start, uint64_t end) {
    uint32_t n = 0;
    for (int r = 0; r < s_count; r++) {
        const Region *g = &s_regions[r];
        if (end <= g->base || start >= g->base + g->size) continue;
        const uint64_t lo = start > g->base ? start : g->base, hi = end < g->base + g->size ? end : g->base + g->size;
        for (size_t c = (lo - g->base + CHUNK - 1) / CHUNK; c < (hi - g->base) / CHUNK; c++) n += g->mapped[c] != 0;
    }
    return n;
}

bool lazy_mem_contains(const void *ptr) {
    for (int r = 0; r < s_count; r++)
        if ((uintptr_t)ptr - s_regions[r].base < s_regions[r].size) return true;
    return false;
}

uint64_t lazy_mem_committed_mb(void) { return s_committed_chunks * (CHUNK >> 20); }

/* Whether [addr, addr + size) holds data the game wrote (log 175): every chunk of it committed when
 * it lies in a reservation on demand (the rest of a reservation reads zero), or ordinary heap
 * memory (the host heap guest_heap_alloc takes small blocks from). 1: on demand, 2: heap, 0: no. */
int gow3_guest_data_at(uint64_t addr, uint64_t size) {
    if (!size) size = 1;
    for (int r = 0; r < s_count; r++) {
        const Region *g = &s_regions[r];
        if (addr - g->base >= g->size) continue;
        if (addr + size - g->base > g->size) return 0;
        for (uint64_t at = addr & ~(uint64_t)(CHUNK - 1); at < addr + size; at += CHUNK)
            if (!g->mapped[(at - g->base) / CHUNK]) return 0;
        return 1;
    }
    MemoryInfo mi = {0};
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || mi.type != MemType_Heap || !(mi.perm & Perm_R)) return 0;
    return addr + size <= mi.addr + mi.size ? 2 : 0;
}
uint64_t lazy_mem_reserved_mb(void) {
    uint64_t total = 0;
    for (int r = 0; r < s_count; r++) total += s_regions[r].size;
    return total >> 20;
}
uint64_t lazy_mem_faults(void) { return s_faults; }

/* For the crash report (A276d): the last chunk that could not be mapped, and why */
int lazy_mem_crash_note(char *buf, size_t size) {
    if (!s_fail_count) return 0;
    static const char *const why[] = {"?", "memalign sem bloco de 2 MB", "mapear", "permissao"};
    return snprintf(buf, size, "[CRASH] memoria sob demanda: %llu falhas ao mapear, a ultima 0x%llx (%s, rc 0x%x)\n",
                    (unsigned long long)s_fail_count, (unsigned long long)s_fail_addr, why[s_fail_why < 4 ? s_fail_why : 0],
                    (unsigned)s_fail_rc);
}

/* The process's memory blocks as the kernel keeps them (A276d: one suspect for that failed mapping is the kernel's
 * memory block slab, shared with the whole system: every chunk mapped from a heap block not next to the previous one
 * splits the heap's block, and every chunk given back splits the reservation's) */
static void count_blocks(uint32_t *total, uint32_t *heap, uint32_t *code) {
    *total = *heap = *code = 0;
    uint64_t at = 0;
    for (int i = 0; i < 200000; i++) {
        MemoryInfo mi = {0};
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || !mi.size) break;
        (*total)++;
        if ((mi.type & 0xff) == MemType_Heap) (*heap)++;
        else if ((mi.type & 0xff) == MemType_ModuleCodeStatic || (mi.type & 0xff) == MemType_ModuleCodeMutable) (*code)++;
        const uint64_t next = mi.addr + mi.size;
        if (next <= at) break;
        at = next;
    }
}

/* A275 (2026-12-06, the memory of long sessions): where the game's 1.6 GB of on-demand memory lies, per reservation, and
 * how much of it reads all zero (written only with zeros, or cleared again: given back to the heap without knowing the
 * game's allocators, since a chunk mapped anew reads zero too). Mapped chunks only (an unmapped one read would be mapped);
 * a chunk stops at its first nonzero word, so only the zero ones cost a whole 2 MB read. The watchdog, every 30 s. */
static bool chunk_is_zero(const uint64_t *p) {
    for (size_t i = 0; i < CHUNK / 8; i += 8)
        if (p[i] | p[i + 1] | p[i + 2] | p[i + 3] | p[i + 4] | p[i + 5] | p[i + 6] | p[i + 7]) return false;
    return true;
}

void lazy_mem_report_regions(FILE *out) {
    static uint32_t s_prev_mb[REGIONS];
    if (!out || !s_count) return;
    const uint64_t t0 = armGetSystemTick();
    char line[1024];
    int n = snprintf(line, sizeof(line), "[MEM] regioes sob demanda (mapeado, +desde o ultimo, zerado):");
    uint64_t zero_total = 0;
    for (int r = 0; r < s_count && n > 0 && n < (int)sizeof(line); r++) {
        const Region *g = &s_regions[r];
        uint32_t mapped = 0, zero = 0;
        for (size_t c = 0; g->mapped && c < g->size / CHUNK; c++) {
            if (!g->mapped[c]) continue;
            /* under the lock: lazy_mem_give_back may unmap it meanwhile (A276), and a read then would map it again */
            mutexLock(&s_lock);
            if (g->mapped[c]) {
                mapped++;
                zero += chunk_is_zero((const uint64_t *)(g->base + c * CHUNK));
            }
            mutexUnlock(&s_lock);
        }
        const uint32_t mb = mapped * (CHUNK >> 20);
        zero_total += zero;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " r%d %llu MB%s: %u, +%d, %u;", r, (unsigned long long)(g->size >> 20),
                      g->code ? "" : " (stack)", mb, (int)mb - (int)s_prev_mb[r], zero * (CHUNK >> 20));
        s_prev_mb[r] = mb;
    }
    uint32_t blocks, heap_blocks, code_blocks;
    count_blocks(&blocks, &heap_blocks, &code_blocks);
    fprintf(out, "%s zerado no total %llu MB; devolvidos ao heap %llu MB em %llu vezes, %llu MB voltaram; falhas ao mapear %llu; "
                 "blocos do kernel %u (heap %u, alias de codigo %u) (%.0f ms)\n", line,
            (unsigned long long)(zero_total * (CHUNK >> 20)), (unsigned long long)(s_given_back * (CHUNK >> 20)),
            (unsigned long long)s_give_backs, (unsigned long long)(s_came_back * (CHUNK >> 20)), (unsigned long long)s_fail_count,
            blocks, heap_blocks, code_blocks, armTicksToNs(armGetSystemTick() - t0) / 1e6);
    mutexLock(&s_lock);
    uint32_t free_slots = 0;
    for (int i = 0; i < s_super_count; i++) free_slots += SB_CHUNKS - (uint32_t)__builtin_popcount(s_super[i].used);
    fprintf(out, "[MEM] blocos do heap atras dos chunks (A325): %s; %llu de superblocos de 32 MB (%d, %u MB livres neles), "
                 "%llu avulsos alinhados a 2 MB, %llu alinhados so a 4 KB; emprestados pelo A367 %d (%d livres, %llu usos)\n",
            s_align_on ? "alinhados a 2 MB" : "alinhados a 4 KB (mem_blocos_4k)", (unsigned long long)s_src_super, s_super_count,
            free_slots * (CHUNK >> 20), (unsigned long long)s_src_single, (unsigned long long)s_src_4k, s_don_total,
            s_don_count, (unsigned long long)s_src_don);
    mutexUnlock(&s_lock);
}

void lazy_mem_report_init(void) {
    if (!g_gow3_log_file) return;
    fprintf(g_gow3_log_file, "[MEM] regiao de stack 0x%llx (%llu MB), pilha principal em +%llu MB (%llu KB)\n",
            (unsigned long long)s_stack_addr, (unsigned long long)(s_stack_size >> 20),
            (unsigned long long)((s_main_stack - s_stack_addr) >> 20), (unsigned long long)(s_main_stack_size >> 10));
    for (int i = 0; i < s_slice_count; i++)
        fprintf(g_gow3_log_file, "[MEM]   faixa sob demanda %d: %zu MB em +%llu MB%s\n", i, s_slices[i].size >> 20,
                (unsigned long long)((s_slices[i].base - s_stack_addr) >> 20),
                s_slices[i].pool_room ? " (com lugar para o pool)" : "");
    for (int i = 0; i < s_used_blocks; i++)
        fprintf(g_gow3_log_file, "[MEM]   ocupado na regiao de stack: +%llu MB, %llu KB, tipo 0x%x\n",
                (unsigned long long)((s_used[i].addr - s_stack_addr) >> 20), (unsigned long long)(s_used[i].size >> 10),
                s_used[i].type);
    gow3_log_flush();
}

/* Called by the exception entry (lazy_mem_entry.s) with the kernel's exception info:
 * x0..x8, lr, sp, pc, pstate, afsr0, afsr1, esr, far. Returns 1 when the access can resume. */
typedef struct {
    uint64_t x[9];
    uint64_t lr, sp, pc;
    uint32_t pstate, afsr0, afsr1, esr;
    uint64_t far;
} KernelExceptionInfo;

static void trace_fault(const char *what, uint32_t desc, const KernelExceptionInfo *info) {
    if (!g_gow3_log_file || s_faults > 4) return;
    fprintf(g_gow3_log_file, "[MEM] falta %s: desc=0x%x esr=0x%x far=0x%llx pc=0x%llx\n", what, desc,
            info ? info->esr : 0, info ? (unsigned long long)info->far : 0ULL, info ? (unsigned long long)info->pc : 0ULL);
    gow3_log_flush();
    fsdevCommitDevice("sdmc");
}

int lazy_mem_handle_fault(uint32_t desc, KernelExceptionInfo *info) {
    if (!info || !s_count) return 0;
    const uint32_t ec = info->esr >> 26;
    if (ec != 0x24 && ec != 0x25) return 0; /* data aborts only (lower / same exception level) */
    if (!commit(info->far, info->pc)) {
        if (lazy_mem_contains((void *)(uintptr_t)info->far)) trace_fault("NAO mapeada (sem memoria?)", desc, info);
        return 0;
    }
    trace_fault("mapeada, retomando", desc, info);
    s_faults++;
    return 1;
}

/* At start-up: one chunk reserved on demand and written, so the log shows whether faults are
 * handled on this system before the game depends on it */
void lazy_mem_selftest(void) {
    FILE *old_way = fopen("sdmc:/switch/gow3/mem_blocos_4k", "rb");
    if (old_way) fclose(old_way), s_align_on = false;
    volatile uint32_t *p = (volatile uint32_t *)lazy_mem_reserve(CHUNK);
    if (!p) return;
    p[16] = 0x12345678;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[MEM] autoteste ok (lido 0x%x, %llu falta(s) tratada(s))\n", p[16],
                (unsigned long long)s_faults);
        gow3_log_flush();
    }
    /* the code memory path: one chunk committed by hand first (a failure inside the fault handler
     * would crash), then written */
    s_code_ok = false;
    const Handle self = self_handle();
    void *span = NULL;
    FILE *off = fopen("sdmc:/switch/gow3/sem_aslr_sob_demanda", "rb"); /* the path off (as before) */
    if (off) fclose(off);
    if (self != INVALID_HANDLE && !off) {
        virtmemLock();
        span = virtmemFindCodeMemory(3 * CHUNK, 0x10000);
        if (span && !virtmemAddReservation(span, 3 * CHUNK)) span = NULL;
        virtmemUnlock();
    }
    uint8_t *mapped = span ? calloc(2, 2) : NULL; /* mapped[] then back[] */
    void **src = mapped ? calloc(2, sizeof(void *)) : NULL;
    if (mapped && !src) free(mapped), mapped = NULL;
    if (mapped && s_count < REGIONS) {
        mutexLock(&s_lock);
        Region *g = &s_regions[s_count++];
        g->base = ((uintptr_t)span + CHUNK - 1) & ~(uintptr_t)(CHUNK - 1);
        g->size = 2 * CHUNK;
        g->mapped = mapped;
        g->back = mapped + 2;
        g->src = src;
        g->code = true;
        mutexUnlock(&s_lock);
        s_don_first = true;
        const bool committed = commit(g->base, 0);
        s_don_first = false;
        if (committed) {
            volatile uint32_t *q = (volatile uint32_t *)g->base;
            q[16] = 0x87654321;
            s_code_ok = q[16] == 0x87654321;
        }
        if (s_code_ok && g_gow3_log_file) {
            /* the second chunk through a real fault (a crash right after this line: the handler
             * cannot map code memory) */
            fprintf(g_gow3_log_file, "[MEM] regiao ASLR: testando uma falta\n");
            gow3_log_flush();
            fsdevCommitDevice("sdmc");
            volatile uint32_t *q = (volatile uint32_t *)(g->base + CHUNK);
            q[16] = 0x13572468;
            s_code_ok = q[16] == 0x13572468;
        }
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[MEM] memoria sob demanda na regiao ASLR (memoria de codigo): %s (handle 0x%x, resultado 0x%x)\n",
                s_code_ok ? "ok" : "indisponivel", self, s_code_rc);
        gow3_log_flush();
    }
}

/* The spans of chunks mapped so far, consecutive ones joined (A198: the memory search, cheat.c) */
void lazy_mem_for_each_mapped(void (*fn)(uint64_t base, uint64_t size, int region, void *arg), void *arg) {
    for (int r = 0; r < s_count; r++) {
        const Region *g = &s_regions[r];
        if (!g->mapped) continue;
        const size_t chunks = g->size / CHUNK;
        for (size_t c = 0; c < chunks;) {
            if (!g->mapped[c]) { c++; continue; }
            size_t e = c;
            while (e < chunks && g->mapped[e]) e++;
            fn(g->base + c * CHUNK, (uint64_t)(e - c) * CHUNK, r, arg);
            c = e;
        }
    }
}

/* A reservation's bounds and the MB mapped in it (A198, cheat.c); 0 past the last */
int lazy_mem_region_info(int r, uint64_t *base, uint64_t *size, uint64_t *mapped_mb) {
    if (r < 0 || r >= s_count) return 0;
    const Region *g = &s_regions[r];
    uint64_t n = 0;
    for (size_t c = 0; g->mapped && c < g->size / CHUNK; c++) n += g->mapped[c] != 0;
    *base = g->base, *size = g->size, *mapped_mb = n * (CHUNK >> 20);
    return 1;
}

/* Finds len bytes (a multiple of 4, 4-aligned in memory) in the chunks mapped so far, without
 * touching the unmapped ones (that would map them). Slow: for captured frames only. */
int lazy_mem_search(const void *pattern, size_t len, uint64_t *hits, int max) {
    if (len < 4 || (len & 3) || max <= 0) return 0;
    const uint32_t first = *(const uint32_t *)pattern;
    int found = 0;
    for (int r = 0; r < s_count && found < max; r++) {
        const Region *g = &s_regions[r];
        const size_t chunks = g->size / CHUNK;
        for (size_t c = 0; c < chunks && found < max; c++) {
            if (!g->mapped || !g->mapped[c]) continue;
            mutexLock(&s_lock); /* A276: not given back meanwhile */
            const uint32_t *p = (const uint32_t *)(g->base + c * CHUNK);
            const size_t words = (CHUNK - len) / 4;
            for (size_t k = 0; g->mapped[c] && k <= words && found < max; k++)
                if (p[k] == first && !memcmp(p + k, pattern, len)) hits[found++] = (uint64_t)(uintptr_t)(p + k);
            mutexUnlock(&s_lock);
        }
    }
    return found;
}

/* For the renderer (GPU thread): whether [addr, addr + size) can be read without a crash. Buffer
 * addresses come from guest descriptors and may be stale or garbage; memory reserved on demand
 * is readable (a touch maps it), everything else is asked of the kernel, with the last few
 * readable blocks cached. */
/* The readable blocks met last, shared by the threads that ask (the GPU thread, the shader compile thread's SRT
 * walker) behind a sequence counter (A196: it was per thread, __thread, and with -mtp=soft every call read the
 * thread pointer through a function: ~2% of the GPU thread with the lookups). Odd while being written; a reader
 * that sees it change looks again. Reservations on demand stay readable as a whole: a chunk given back (A276) maps
 * again, as zeros, when read */
static struct { volatile uint64_t addr, end; } s_rc[8];
static volatile uint32_t s_rc_seq;
static unsigned s_rc_next;
static Mutex s_rc_lock;
static uint64_t rc_end_of(uint64_t at) { /* 0: not cached */
    for (;;) {
        const uint32_t s0 = __atomic_load_n(&s_rc_seq, __ATOMIC_ACQUIRE);
        uint64_t end = 0;
        if (!(s0 & 1))
            for (int i = 0; i < 8; i++) {
                const uint64_t a = s_rc[i].addr, e = s_rc[i].end;
                if (at >= a && at < e) { end = e; break; }
            }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(s0 & 1) && __atomic_load_n(&s_rc_seq, __ATOMIC_RELAXED) == s0) return end;
    }
}
static void rc_put(uint64_t addr, uint64_t end) {
    mutexLock(&s_rc_lock);
    __atomic_store_n(&s_rc_seq, s_rc_seq + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const unsigned i = s_rc_next++ & 7;
    s_rc[i].addr = addr;
    s_rc[i].end = end;
    __atomic_store_n(&s_rc_seq, s_rc_seq + 1, __ATOMIC_RELEASE);
    mutexUnlock(&s_rc_lock);
}
/* The GPU thread (A197: ~4% of it at the Hades view in this function, the sequence counter's barriers included):
 * its own cache without barriers, told by the stack it runs on (no thread pointer: -mtp=soft) */
static uintptr_t s_gpu_stack_lo, s_gpu_stack_hi;
static struct { uint64_t addr, end; } s_gpu_rc[8];
static unsigned s_gpu_rc_last, s_gpu_rc_next;
void gow3_guest_readable_gpu_thread(void) {
    /* from the GPU thread's entry: its callers' frames are below, within its 4 MB stack */
    const uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    s_gpu_stack_lo = sp - 0x400000 + 0x10000;
    s_gpu_stack_hi = sp;
}
static inline int on_gpu_thread(void) {
    const uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    return s_gpu_stack_hi && fp - s_gpu_stack_lo < s_gpu_stack_hi - s_gpu_stack_lo;
}
static uint64_t gpu_rc_end_of(uint64_t at) {
    const unsigned l = s_gpu_rc_last;
    if (at >= s_gpu_rc[l].addr && at < s_gpu_rc[l].end) return s_gpu_rc[l].end;
    for (unsigned i = 0; i < 8; i++)
        if (at >= s_gpu_rc[i].addr && at < s_gpu_rc[i].end) {
            s_gpu_rc_last = i;
            return s_gpu_rc[i].end;
        }
    return 0;
}
static void gpu_rc_put(uint64_t addr, uint64_t end) {
    const unsigned i = s_gpu_rc_next++ & 7;
    s_gpu_rc[i].addr = addr;
    s_gpu_rc[i].end = end;
    s_gpu_rc_last = i;
}
int gow3_guest_readable(uint64_t addr, uint64_t size) {
    if (addr < 0x10000 || addr + size < addr) return 0;
    const uint64_t end = addr + (size ? size : 1);
    const int gpu = on_gpu_thread();
    if (gpu) {
        const uint64_t e = gpu_rc_end_of(addr);
        if (e >= end) return 1; /* the usual case: one block */
    }
    for (uint64_t at = addr; at < end;) {
        const uint64_t cached = gpu ? gpu_rc_end_of(at) : 0;
        if (cached) { at = cached; continue; }
        const uint64_t shared = rc_end_of(at);
        if (shared) {
            if (gpu) gpu_rc_put(at, shared); /* (its start unknown here: from at on is enough) */
            at = shared;
            continue;
        }
        if (cached) { at = cached; continue; }
        if (lazy_mem_contains((const void *)(uintptr_t)at)) {
            int found = 0;
            for (int r = 0; r < s_count; r++)
                if (at - s_regions[r].base < s_regions[r].size) {
                    /* kept like a mapped block (log 186: the SRT walker reads the engine's heap,
                     * on demand, a few dozen times a draw) */
                    rc_put(s_regions[r].base, s_regions[r].base + s_regions[r].size);
                    if (gpu) gpu_rc_put(s_regions[r].base, s_regions[r].base + s_regions[r].size);
                    at = s_regions[r].base + s_regions[r].size;
                    found = 1;
                    break;
                }
            if (!found) return 0; /* (was a loop without progress) */
            continue;
        }
        MemoryInfo mi = {0};
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) return 0;
        rc_put(mi.addr, mi.addr + mi.size);
        if (gpu) gpu_rc_put(mi.addr, mi.addr + mi.size);
        at = mi.addr + mi.size;
    }
    return 1;
}
