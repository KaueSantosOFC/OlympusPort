// gow3 (Switch): where the game's malloc blocks are (log 203).
//
// The engine keeps some pointers as 32-bit offsets from its 1090 MB arena and rebuilds them as
// arena + (uint32_t)(p - arena). On the PS4 every malloc block lies within 4 GB of the arena, so
// that is p again; here small blocks come from the host heap, which the kernel places anywhere
// (ASLR, a different place every launch), and the rebuilt pointer lands a multiple of 4 GB away
// (log 202: V# 0x94a0fe014 for a block at 0x664a0fe014, arena 0x8cd000000). The renderer then
// had to guess the 4 GB window (ResolveStream); when the wrong address happened to hold data (the
// arena itself, log 203: the water gone in one launch, there in the next) it kept it. With every
// live block recorded here, the window is found exactly, whatever the layout of the launch.
#include <cstdint>
#include <map>
#include <mutex>

namespace {
std::mutex g_lock;
std::map<uint64_t, uint64_t> g_blocks; /* start -> end */
uint64_t g_lo = ~0ull, g_hi = 0;
volatile uint32_t g_generation = 0;
} // namespace

extern "C" void gow3_guest_block_add(uint64_t start, uint64_t size) {
    if (!start || !size) return;
    std::lock_guard<std::mutex> lock(g_lock);
    g_blocks[start] = start + size;
    if (start < g_lo) g_lo = start;
    if (start + size > g_hi) g_hi = start + size;
}

extern "C" void gow3_guest_block_remove(uint64_t start) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_blocks.find(start);
    if (it == g_blocks.end()) return;
    /* a freed block an answer may point into: answers are made again (small ones are not vertex data) */
    if (it->second - it->first >= 4096) g_generation++;
    g_blocks.erase(it);
}

/* 1 when `addr` lies inside a live block */
extern "C" int gow3_guest_block_contains(uint64_t addr) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_blocks.upper_bound(addr);
    if (it == g_blocks.begin()) return 0;
    --it;
    return addr < it->second ? 1 : 0;
}

extern "C" void gow3_guest_block_bounds(uint64_t* lo, uint64_t* hi) {
    std::lock_guard<std::mutex> lock(g_lock);
    *lo = g_lo, *hi = g_hi;
}

extern "C" uint32_t gow3_guest_block_generation(void) { return g_generation; }
