#ifndef SWITCH_CONFIG_H
#define SWITCH_CONFIG_H

#include <stdint.h>
#include <stdbool.h>

/* Nintendo Switch Lite Hardware Constraints */
#define SWITCH_SCREEN_WIDTH        1280
#define SWITCH_SCREEN_HEIGHT       720

/* Render Targets */
#define SWITCH_RENDER_540P_WIDTH   960
#define SWITCH_RENDER_540P_HEIGHT  540

#define SWITCH_RENDER_720P_WIDTH   1280
#define SWITCH_RENDER_720P_HEIGHT  720

/* Memory Allocation Budget (Title Takeover ~3.285 GiB) */
#define SWITCH_APP_MEM_BUDGET_MB   3285
#define SWITCH_DEFAULT_DMEM_MB     2560
#define SWITCH_FLEXIBLE_MEM_MB      448

/* Clock Profile: Handheld Safe Boost */
#define SWITCH_CPU_CLOCK_HZ        1785000000U /* 1.785 GHz */
#define SWITCH_GPU_CLOCK_HZ         460000000U /* 460 MHz */
#define SWITCH_EMC_CLOCK_HZ        1600000000U /* 1600 MHz */

typedef struct {
    uint32_t render_width;
    uint32_t render_height;
    uint32_t target_fps;
    bool     enable_boost;
    bool     show_overlay;
} SwitchConfig;

#endif /* SWITCH_CONFIG_H */
