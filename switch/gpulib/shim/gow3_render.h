/* OpenGL renderer for the GNM command stream (switch/gpulib/shim/gow3_render.cpp). All calls
 * come from the GPU thread, which owns the GL context. */
#ifndef GOW3_RENDER_H
#define GOW3_RENDER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int indexed;          /* draw through an index buffer */
    uint32_t count;       /* vertices or indices */
    uint64_t index_addr;  /* guest address of the first index */
    uint32_t index_size;  /* 2 or 4 bytes */
    uint32_t instances;
} Gow3Draw;

typedef struct {
    uint64_t draws, drawn, skipped_no_target, skipped_no_program, skipped_unsupported;
    uint32_t programs, program_failures, targets, presents_found, presents_missing;
    /* textures: guest loads, resident count and MB, render targets sampled, unsupported T# */
    uint64_t tex_loaded, tex_target_binds, tex_unsupported;
    uint32_t tex_resident, tex_mb, tex_last_unsupported;
    uint64_t dispatches_run; /* compute dispatches recorded (deko3d) */
} Gow3RenderStats;

/* After the GL context exists. */
int gow3_render_init(int window_width, int window_height);
/* regs: the command processor's register file (0xD000 dwords, AmdGpu::Regs layout). */
void gow3_render_draw(const uint32_t *regs, const Gow3Draw *draw);
/* Compute dispatch (only scanned for metadata clears for now) and DMA fills */
void gow3_render_dispatch(const uint32_t *regs);
void gow3_render_fill(uint64_t address, uint32_t bytes, uint32_t value);
/* Shows the render target at `address` (a video out buffer), scaled to the window.
 * Returns 0 when no target was drawn there (the caller clears). */
int gow3_render_present(uint64_t address, uint32_t width, uint32_t height);
void gow3_render_stats(Gow3RenderStats *out);
/* What the renderer is doing (draw, textura, link, present...), read by the watchdog */
const char *gow3_render_stage(void);
/* Host heap left (free arena blocks + room to grow), in MB */
size_t gow3_heap_free_mb(void);
/* Translation and link errors go here */
void gow3_render_set_log(void (*sink)(const char *message));
/* Compile thread (its own GL context sharing objects with the GPU thread's): builds programs
 * until gow3_render_compile_stop. Without it programs are built on the GPU thread. */
void gow3_render_compile_loop(void);
void gow3_render_compile_stop(void);

#ifdef __cplusplus
}
#endif

#endif
