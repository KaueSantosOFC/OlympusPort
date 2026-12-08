/* deko3d renderer for the GNM command stream (switch/gpulib/shim/gow3_render_dk.cpp): the same
 * entry points as the OpenGL one (gow3_render.h), chosen at start by sdmc:/switch/gow3/deko3d
 * (docs/switch/DEKO3D.md). All calls come from the GPU thread; without GL or EGL. */
#ifndef GOW3_RENDER_DK_H
#define GOW3_RENDER_DK_H

#include <stddef.h>
#include <stdint.h>
#include "gow3_render.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Creates the device, the swapchain on the default window (window size) and the compile thread.
 * Returns 0 when deko3d is not usable (the caller falls back to OpenGL). */
int gow3_dk_init(int window_width, int window_height);
void gow3_dk_exit(void);
void gow3_dk_draw(const uint32_t *regs, const Gow3Draw *draw);
void gow3_dk_dispatch(const uint32_t *regs);
void gow3_dk_fill(uint64_t address, uint32_t bytes, uint32_t value);
/* Shows the render target at `address` and presents the frame (always presents) */
int gow3_dk_present(uint64_t address, uint32_t width, uint32_t height);
/* Debug, any thread: the next frame's render targets dumped and its draws traced (L+R+ZL+ZR) */
void gow3_dk_capture(void);
void gow3_dk_ab_cycle(void);
void gow3_dk_set_ab(int mode);
void gow3_dk_set_end_barrier(int on);
void gow3_dk_set_flush_draws(int draws);
void gow3_dk_set_far_cut(float t);
/* A297: VideoOut gamma (sceVideoOutAdjustColor, the brightness option) applied at presentation; 1: none */
void gow3_dk_set_gamma(float gamma);
void gow3_dk_set_present_shader(int on);
void gow3_dk_set_top_cut(float f, int mode);
void gow3_dk_set_occlusion(int mode);
void gow3_dk_set_spec_memo(int on);
void gow3_dk_set_ab_scope(int scope);
void gow3_dk_set_vcache(const char* what, int value);
void gow3_dk_capture_burst(int frames);
void gow3_dk_trace_log(int frames, const int *progs, int count); /* A298: live_cmd "tracelog N [prog...]" */
void gow3_dk_set_pacing(int sync_frame, int slowmo_ms);
void gow3_dk_set_tile_flush(int mode);
void gow3_dk_set_vardiag(int n);
void gow3_dk_request_glsl(int number);
void gow3_dk_set_ab_programs(const int* numbers, int count);
void gow3_dk_set_variant_check(int on);
/* live_cmd.txt "walker 0|1": SRT walker programs as plans (1, default) or all interpreted */
void gow3_dk_set_walker_plans(int on);
/* GPU nanoseconds and frames measured (timestamps) since the last call */
void gow3_dk_gpu_time(uint64_t *ns, uint64_t *frames);
void gow3_dk_stats(Gow3RenderStats *out);
const char *gow3_dk_stage(void);
void gow3_dk_set_log(void (*sink)(const char *message));
/* "draws por fase: ..." and the GPU time of the last frames, for [GPU TEMPO] */
void gow3_dk_phase_report(char *out, size_t size, double frames);

#ifdef __cplusplus
}
#endif

#endif
