// Host build of the translator (tools/aot, session 218): what the Switch runtime, libnx and UAM give the renderer, as the
// pre-loading tool needs it. Guest memory is the tool's own memory here (the shader code and descriptors it lays out), so
// every address it hands the translator reads as readable; the rest is never reached on the translation path.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <stdexcept>
#include <thread>
#include <deko3d.h>
#include "gow3_dk_sys.h"
#include "../../switch/include/wadz.h"
#include "gow3_texture_decode.h"
#include "../../switch/include/gow3_settings.h"

namespace boost::container {
void throw_bad_alloc() { throw std::bad_alloc(); }
void throw_length_error(const char* what) { throw std::length_error(what); }
} // namespace boost::container

namespace Gow3 {
bool DecodeGuestImage(const AmdGpu::Image&, bool, unsigned int, DecodedImage&) { return false; }
} // namespace Gow3

extern "C" {
int gow3_guest_readable(uint64_t address, uint64_t) { return address >= 0x10000; }
int gow3_guest_data_at(uint64_t, uint64_t) { return 0; }
int gow3_direct_map_at(uint64_t, uint64_t) { return 0; }
uint32_t gow3_direct_map_generation(void) { return 0; }
size_t gow3_heap_free_mb() { return 1024; }
void gow3_query_memory(uint64_t, uint64_t out[5]) { std::memset(out, 0, 5 * sizeof(uint64_t)); }
uint64_t gow3_video_arena(uint64_t* size) {
    if (size) *size = 0;
    return 0;
}
void gpu_sd_write(FILE* file, const void* data, size_t size, int flush) {
    if (file) std::fwrite(data, 1, size, file);
    if (file && flush) std::fflush(file);
}
void gpu_sync_info(char* out, size_t size) {
    if (size) out[0] = 0;
}
int gpu_sync_lag(void) { return 0; }
int hle_file_describe_addr(uint64_t, char* buf, size_t size) {
    if (size) buf[0] = 0;
    return 0;
}
bool hle_lock_held_by_host(int) { return false; }
bool lazy_mem_contains(const void*) { return false; }
bool lazy_mem_near_region(uintptr_t*, size_t*) { return false; }
int lazy_mem_search(const void*, size_t, uint64_t*, int) { return 0; }
const uint32_t* ui_choice_panel_lock(uint32_t* version) {
    if (version) *version = 0;
    return nullptr;
}
void ui_choice_panel_unlock(void) {}
/* the settings menu (switch/source/ui_settings.c, A215): no panel on the PC */
const uint32_t* ui_settings_panel_lock(uint32_t* version) {
    (void)version;
    return nullptr;
}
void ui_settings_panel_unlock(void) {}
const uint32_t* ui_notice_panel_lock(uint32_t* version) {
    (void)version;
    return nullptr;
}
void ui_notice_panel_unlock(void) {}
/* compressed WADs (A306, switch/source/wadz.c, which needs LZ4): the PC tools read the dump's plain WADs. Weak: a
 * test build links the real wadz.c (and LZ4) over them */
__attribute__((weak)) WadZ* wadz_attach(FILE*) { return nullptr; }
__attribute__((weak)) void wadz_free(WadZ*) {}
__attribute__((weak)) uint64_t wadz_size(const WadZ*) { return 0; }
__attribute__((weak)) size_t wadz_pread(WadZ*, void*, size_t, uint64_t) { return 0; }
/* the player's settings (switch/source/settings.c, A215): the defaults */
Gow3Settings g_settings = {GOW3_DEFAULT_LINES, GOW3_DEFAULT_FPS_CAP, GOW3_DEFAULT_CPU_MHZ, GOW3_DEFAULT_GPU_MHZ, GOW3_DEFAULT_MEM_MHZ, 1, 1, 0, 0};
/* the cutscene counter (switch/source/hle_file.c, A229) */
volatile int g_gow3_videos_opened = 0;
volatile uint64_t g_gow3_video_pictures = 0;
void gow3dk_set_render_enable(DkCmdBuf, DkGpuAddr, uint32_t) {}
void gow3dk_tiled_cache_flush(DkCmdBuf) {}
/* the renderer's threads on rpmalloc in the game (A283, switch/source/precomp/alloc_wrap.cpp): the PC tools use the
 * system's malloc */
void gow3_rp_thread_use(void) {}
void gow3_rp_threads_set(int) {}
} // extern "C"

/* gow3_dk_sys.h on the host */
uint64_t gow3_sys_ticks(void) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) * 192 / 10000;
}
uint64_t gow3_sys_ticks_to_ns(uint64_t ticks) { return ticks * 10000 / 192; }
uint64_t gow3_sys_core_mask(void) { return 0x7; }
void* gow3_sys_window(void) { return nullptr; }
void* gow3_sys_thread_start_mask(void (*)(void*), void*, size_t, int, int, unsigned) { return nullptr; }
void* gow3_sys_thread_start(void (*)(void*), void*, size_t, int, int) { return nullptr; }
void gow3_sys_thread_set_priority(void*, int) {}
uint32_t gow3_sys_thread_handle(void*) { return 0; }
void gow3_sys_thread_join(void*) {}
void gow3_sys_dcache_flush(void*, size_t) {}
void gow3_sys_sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void gow3_sys_sleep_us(int us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }
extern "C" void* gow3_sys_thread_self(void) { return nullptr; }

/* the guest heap and the memory types (x64ctx.c, A257 and the pools of A270): none on the PC */
extern "C" uint64_t gow3_guest_heap_bytes(void) { return 0; }
extern "C" int gow3_memory_type_at(uint64_t) { return 2; }
