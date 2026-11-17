// gow3 (Switch): Maxwell commands deko3d 0.5.0 has no entry point for, written into a DkCmdBuf
// with deko3d's own command writer (third_party/deko3d checked out at v0.5.0, the release of the
// installed libdeko3dd; zlib license). This file is not part of deko3d: it uses its internal
// headers unchanged.
//
// Render enable (NVB197 SET_RENDER_ENABLE_A/B/C, methods 0x554..0x556 of the 3D class): the GPU
// skips draws, clears and copies while the condition is false. With RENDER_IF_NOT_EQUAL it compares
// the two 64-bit report values at `addr` and `addr + 16`: two SamplesPassed reports around a draw,
// equal when the draw left no sample (log 182: 38% of the main pass draws in Hades).
/* the layout and checks of the library linked (A196: the release one; GOW3_DKDEBUG with DKDEBUG=1, libdeko3dd: the
 * device differs, the command buffer does not) */
#if defined(GOW3_DKDEBUG) && !defined(DEBUG)
#define DEBUG 1
#endif
#include "../../../third_party/deko3d/source/cmdbuf_writer.h"
#include "gow3_dk_ext.h"

extern "C" void gow3dk_set_render_enable(DkCmdBuf obj, DkGpuAddr addr, uint32_t mode) {
    dk::detail::CmdBufWriter w{obj};
    w.reserve(4);
    w.add(maxwell::MakeIncreasingCmd(maxwell::Subchannel3D, 0x554, uint32_t(addr >> 32), uint32_t(addr), mode));
}

/* TiledCacheFlush (method 0x3E0 of the 3D class, inline 0): the binned primitives of the tiled
 * cache rasterized now. deko3d emits it after every counter report; the traced frames (a report
 * per draw) never showed the menu face's missing tiles (log 194) */
extern "C" void gow3dk_tiled_cache_flush(DkCmdBuf obj) {
    dk::detail::CmdBufWriter w{obj};
    w.reserve(1);
    w.add(maxwell::MakeInlineCmd(maxwell::Subchannel3D, 0x3E0, 0));
}
