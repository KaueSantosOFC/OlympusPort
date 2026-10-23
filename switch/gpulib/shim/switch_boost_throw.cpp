// gow3 (Switch): boost.container's throw points (BOOST_CONTAINER_USER_DEFINED_THROW_CALLBACKS).
// A static_vector over capacity throws bad_alloc; the caller's address finds which one.
#include <cstdio>
#include <new>
#include <stdexcept>
#include <switch.h>
#include <boost/container/throw_exception.hpp>

extern "C" void gow3_render_note(const char* message);

namespace {
void Report(const char* what, void* caller) {
    static int reports;
    if (reports++ >= 16) return;
    MemoryInfo mi{};
    u32 pi;
    const uintptr_t base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(&Report))) ? mi.addr : 0;
    char msg[160];
    std::snprintf(msg, sizeof(msg), "boost.container %s chamado de pc_elf=0x%lx", what,
                  static_cast<unsigned long>(reinterpret_cast<uintptr_t>(caller) - base));
    gow3_render_note(msg);
}
} // namespace

namespace boost::container {
void throw_bad_alloc() {
    Report("bad_alloc", __builtin_return_address(0));
    throw std::bad_alloc();
}
void throw_out_of_range(const char* str) {
    Report("out_of_range", __builtin_return_address(0));
    throw std::out_of_range(str);
}
void throw_length_error(const char* str) {
    Report("length_error", __builtin_return_address(0));
    throw std::length_error(str);
}
void throw_logic_error(const char* str) {
    Report("logic_error", __builtin_return_address(0));
    throw std::logic_error(str);
}
void throw_runtime_error(const char* str) {
    Report("runtime_error", __builtin_return_address(0));
    throw std::runtime_error(str);
}
} // namespace boost::container
