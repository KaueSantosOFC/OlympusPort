/* GPU thread (source/gpu_gl.c): OpenGL through switch-mesa, owned by one host thread */
#ifndef GPU_H
#define GPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Creates the GPU thread and its GL context; false when no context could be made */
bool gpu_start(int width, int height);
bool gpu_running(void);
/* Presents video out buffer `index` (never blocks the caller) */
void gpu_present(int index);
/* sceVideoOutRegisterBuffers: guest addresses of the video out buffers */
void gpu_register_buffers(int start, const uint64_t *addresses, int count, uint32_t width, uint32_t height);
uint64_t gpu_frames(void);
/* Queues a GNM submission for the GPU thread (false: no GPU thread, run it inline) */
bool gpu_queue_submit(uint32_t count, const uint64_t *addrs, const uint32_t *sizes);
bool gpu_is_gpu_thread(void);
/* Command processor hooks (GPU thread): the register file at a draw / a dispatch */
typedef struct {
    int indexed;
    uint32_t count;
    uint64_t index_addr;
    uint32_t index_size;
    uint32_t instances;
} GpuDraw;
void gpu_on_draw(const uint32_t *regs, const GpuDraw *draw);
void gpu_on_dispatch(const uint32_t *regs);
/* DMA_DATA fill (fast clears mark their metadata this way) */
void gpu_on_fill(uint64_t address, uint32_t bytes, uint32_t value);
void gpu_stop(void);
/* Debug: the next frame captured (deko3d: targets dumped, draws traced) */
void gpu_capture(void);
void gpu_ab_cycle(void);
void gpu_remote_command(const char *line);
void gpu_live_note(const char *prefix, const char *message);
void gpu_live_dump(const char *status);
/* One line on the GPU thread's state, for the watchdog */
void gpu_status(char *out, size_t size);

#endif
