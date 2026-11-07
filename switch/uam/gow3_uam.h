#pragma once
/* deko3d shader compiler (UAM, third_party/uam) built into the NRO: GLSL in, DKSH out, at run
 * time. tools/uam_build/build_switch.py links UAM and this interface into one object that exports
 * only these functions, so its Mesa 19 compiler does not clash with switch-mesa 20.1. */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum Gow3UamStage {
    Gow3UamVertex = 0,
    Gow3UamTessCtrl = 1,
    Gow3UamTessEval = 2,
    Gow3UamGeometry = 3,
    Gow3UamFragment = 4,
    Gow3UamCompute = 5,
};

/* The DKSH module of one stage (malloc'd, *size bytes; free() it), or NULL with the compiler's
 * messages in `log` (up to log_size bytes, may be NULL). */
void* gow3_uam_compile(int stage, const char* glsl, size_t* size, char* log, size_t log_size);

/* "Safe" schedules of the GM107 scheduler (debug): 0 off, 1 every instruction waits for all the
 * previous ones, 2 only around memory/texture instructions, 3 only around interpolation */
void gow3_uam_set_safe_sched(int level);

/* Global (storage buffer) loads as LDG, cached in L1 (1), or as generic LD (0, the default
 * since log 85) */
void gow3_uam_set_ldg(int enabled);

#ifdef __cplusplus
}
#endif
