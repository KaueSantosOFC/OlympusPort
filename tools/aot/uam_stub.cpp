// UAM for builds without it (the x86-64 tool, validation only): nothing compiles. The ARM64 build links
// out/uam_arm64/gow3_uam.o instead (tools/uam_build/build_switch.py with UAM_ARM64_LINUX; build.sh AOT_UAM_OBJ).
#include <cstddef>
#include <cstdio>
extern "C" {
void* gow3_uam_compile(int, const char*, size_t* size, char* log, size_t log_size) {
    if (size) *size = 0;
    if (log && log_size) std::snprintf(log, log_size, "UAM nao ligado (tools/aot)");
    return nullptr;
}
void gow3_uam_set_safe_sched(int) {}
void gow3_uam_set_ldg(int) {}
}
