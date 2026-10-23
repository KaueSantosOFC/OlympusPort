// gow3 (Switch): global operator new that reports huge requests. A translation that asks for
// gigabytes is reading garbage; the caller's address (ELF offset) finds the code.
#include <cstdio>
#include <cstdlib>
#include <new>
#include <switch.h>

extern "C" void gow3_render_note(const char* message);
extern "C" size_t gow3_heap_free_mb();

namespace {
}
static uintptr_t TextBase() {
    MemoryInfo mi{};
    u32 pi;
    return R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(&TextBase))) ? mi.addr : 0;
}

namespace {
void* Allocate(std::size_t size, void* caller) {
    if (size >= (256u << 20)) {
        static int reports;
        if (reports++ < 8) {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "new de %zu MB chamado de pc_elf=0x%lx", size >> 20,
                          static_cast<unsigned long>(reinterpret_cast<uintptr_t>(caller) - TextBase()));
            gow3_render_note(msg);
        }
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(size ? size : 1)) return p;
    char msg[160];
    std::snprintf(msg, sizeof(msg), "malloc(%zu) falhou em new chamado de pc_elf=0x%lx (heap livre %zu MB)", size,
                  static_cast<unsigned long>(reinterpret_cast<uintptr_t>(caller) - TextBase()), gow3_heap_free_mb());
    gow3_render_note(msg);
    throw std::bad_alloc();
}
} // namespace

void* operator new(std::size_t size) { return Allocate(size, __builtin_return_address(0)); }
void* operator new[](std::size_t size) { return Allocate(size, __builtin_return_address(0)); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return size >= (256u << 20) ? nullptr : std::malloc(size ? size : 1);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return size >= (256u << 20) ? nullptr : std::malloc(size ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// Every C++ throw passes here (linked with -Wl,--wrap=__cxa_throw): the first ones of each run
// are logged with the thrower's address, then the real throw proceeds.
#include <typeinfo>
extern "C" void __real___cxa_throw(void* object, std::type_info* type, void (*destructor)(void*));
extern "C" void __wrap___cxa_throw(void* object, std::type_info* type, void (*destructor)(void*)) {
    static int reports;
    if (reports++ < 24) {
        char msg[192];
        std::snprintf(msg, sizeof(msg), "throw %s de pc_elf=0x%lx", type ? type->name() : "?",
                      static_cast<unsigned long>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)) - TextBase()));
        gow3_render_note(msg);
    }
    __real___cxa_throw(object, type, destructor);
}

// An exception nobody caught: its type and message in the log before the abort (logs 155-156:
// abort() from std::terminate and nothing else to go on)
#include <exception>
#include <cxxabi.h>
namespace {
[[noreturn]] void OnTerminate() {
    char msg[256];
    const std::type_info* type = abi::__cxa_current_exception_type();
    char what[120] = "";
    try {
        if (std::exception_ptr e = std::current_exception()) std::rethrow_exception(e);
    } catch (const std::exception& e) {
        std::snprintf(what, sizeof(what), "%s", e.what());
    } catch (...) {
    }
    std::snprintf(msg, sizeof(msg), "std::terminate: excecao %s (%s) sem tratamento, heap livre %zu MB", type ? type->name() : "nenhuma",
                  what, gow3_heap_free_mb());
    gow3_render_note(msg);
    std::abort();
}
struct InstallTerminate {
    InstallTerminate() { std::set_terminate(OnTerminate); }
} g_install_terminate;
} // namespace

// The memory at an address, for the renderer's diagnostics (gow3_render_dk.cpp has no libnx):
// out = {result, type, perm, base, size}
extern "C" void gow3_query_memory(uint64_t address, uint64_t out[5]) {
    MemoryInfo mi{};
    u32 pi = 0;
    out[0] = svcQueryMemory(&mi, &pi, address);
    out[1] = mi.type, out[2] = mi.perm, out[3] = mi.addr, out[4] = mi.size;
}
