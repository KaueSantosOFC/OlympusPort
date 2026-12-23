#ifndef HLE_GNM_H
#define HLE_GNM_H

#include <stdint.h>

typedef struct {
    uint64_t submits, packets, eops, eop_irqs, flips, equeue_waits, bad_packets;
    uint64_t compute_copies; /* dispatches of the copy kernel run on the CPU (hle_gnm.c) */
    uint64_t reg_waits, reg_wait_timeouts; /* WAIT_REG_MEM packets waited on, and the ones given up */
    uint64_t copy_ns, copy_bytes, wait_ns; /* time in the CPU copies and the waits (GPU thread) */
    int64_t last_flip_arg;
} GnmStats;

const GnmStats *gnm_stats(void);

typedef struct {
    uint32_t draws, dispatches, pixel_shaders;
    uint64_t color0_base;
    uint32_t color0_info, viewport_xscale;
} GnmFrameStats;
GnmFrameStats gnm_end_frame(void);

int gnm_submit(uint32_t count, const uint64_t *dcb_addrs, const uint32_t *dcb_sizes,
               const uint64_t *ccb_addrs, const uint32_t *ccb_sizes);
void gnm_execute(uint32_t count, const uint64_t *dcb_addrs, const uint32_t *dcb_sizes);
void gnm_add_eq_event(int32_t eq, uint64_t id, uint64_t udata);
void gnm_add_flip_event(int32_t eq, uint64_t udata);
void gnm_flip(int64_t flip_arg);
int gnm_wait_equeue(int32_t eq, void *out_events, int num, int32_t *out_count, uint32_t *timeout_us);

uint32_t gnm_init_default_hw_state(uint32_t *cmd, uint32_t size);
/* A356: 1 = the PS4 default-state sequence (CLEAR_STATE + init), 0 = only the NOP (live_cmd "estadopadrao 0|1") */
extern int g_gnm_hw_init;
int gnm_set_ps_shader(uint32_t *cmd, uint32_t size, const uint32_t *regs);
int gnm_set_vs_shader(uint32_t *cmd, uint32_t size, const uint32_t *regs, uint32_t modifier);
int gnm_set_cs_shader(uint32_t *cmd, uint32_t size, const uint32_t *regs);
int gnm_insert_marker(uint32_t *cmd, uint32_t size, const char *marker, uint32_t payload_type);
int gnm_insert_pop_marker(uint32_t *cmd, uint32_t size);

#endif
