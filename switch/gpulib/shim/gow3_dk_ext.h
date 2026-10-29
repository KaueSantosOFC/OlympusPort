// gow3 (Switch): Maxwell commands deko3d has no entry point for (gow3_dk_ext.cpp)
#pragma once
#include <deko3d.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    Gow3RenderNever = 0,
    Gow3RenderAlways = 1,
    Gow3RenderIfNonZero = 2,  /* the 64-bit value at addr */
    Gow3RenderIfEqual = 3,    /* the 64-bit values at addr and addr + 16 */
    Gow3RenderIfNotEqual = 4,
};

/* Draws (and clears, copies) recorded after this run only while the condition holds */
void gow3dk_set_render_enable(DkCmdBuf obj, DkGpuAddr addr, uint32_t mode);
/* The tiled cache's binned primitives rasterized now */
void gow3dk_tiled_cache_flush(DkCmdBuf obj);

#ifdef __cplusplus
}
#endif
