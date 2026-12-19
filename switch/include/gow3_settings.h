/* The player's settings (A215): sdmc:/switch/gow3/gow3_nx.ini, written by the in-game menu (+ and - together,
 * ui_settings.c). A key missing from the file falls back to the older single-value files (dk_scale, dk_fps_cap,
 * cpu_mhz, gpu_mhz, mem_mhz, no_fps, skip_cutscenes), then to the defaults below. */
#ifndef GOW3_SETTINGS_H
#define GOW3_SETTINGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the defaults ("Padrao"): 540 lines, 30 fps, the console's own docked clocks */
#define GOW3_DEFAULT_LINES 540
#define GOW3_DEFAULT_FPS_CAP 30
#define GOW3_DEFAULT_CPU_MHZ 1785
#define GOW3_DEFAULT_GPU_MHZ 768
#define GOW3_DEFAULT_MEM_MHZ 1600

typedef struct {
    int lines;           /* render height: 360, 405, 477, 540 or 720 (at the next start) */
    int fps_cap;         /* 30, 60 or 0 (no cap, no vertical sync) */
    int cpu_mhz, gpu_mhz, mem_mhz;
    int overlay_fps;     /* the frame rate in the corner */
    int overlay_shaders; /* "SH" next to it: shaders being read or compiled */
    int skip_cutscenes;
    int infinite_health; /* 0 off, 1 the player, 3 everyone (x64ctx.c g_cheat_health) */
    int depth_of_field;  /* the game's depth of field (A255; off changes the image only: its blurs are shared) */
    int bloom;           /* the game's bloom (A256, x64ctx.c g_gfx_bloom) */
    int clock_mode;      /* GOW3_CLOCK_PROJECT: the game sets cpu/gpu/mem_mhz; GOW3_CLOCK_SYSTEM: never touched (an
                          * overclock tool such as Horizon OC or sys-clk, or the console's own rates; 2026-12-13) */
    int language;        /* the launcher's and the menus' language: GOW3_LANG_AUTO (the console's) or one below */
    int vibration;       /* the controller's rumble (A332, issue #6: the game itself has no option for it) */
} Gow3Settings;

enum { GOW3_CLOCK_PROJECT = 0, GOW3_CLOCK_SYSTEM = 1 };
enum { GOW3_LANG_AUTO = 0, GOW3_LANG_PT = 1, GOW3_LANG_EN = 2, GOW3_LANG_ES = 3, GOW3_LANG_COUNT = 4 };

extern Gow3Settings g_settings;

void gow3_settings_load(void);    /* main.c, before the renderer, the clocks and the pad start */
int gow3_settings_save(void);     /* 1 written */
void gow3_settings_defaults(Gow3Settings *s);

/* The language in use (GOW3_LANG_PT/EN/ES; AUTO resolved from the console's language: Portuguese and Spanish of any
 * region, English otherwise) and the text for it. Only our own screens: the game's text has the game's own option. */
int gow3_lang(void);
int gow3_lang_system(void);       /* what AUTO resolves to */
const char *gow3_lang_name(int lang); /* in its own language; GOW3_LANG_AUTO gives "Automatico"/"Automatic" ... */
static inline const char *gow3_tr(const char *pt, const char *en, const char *es) {
    const int l = gow3_lang();
    return l == GOW3_LANG_EN ? en : l == GOW3_LANG_ES ? es : pt;
}

/* the menu (ui_settings.c): the pad thread asks it to open and runs it; the renderer draws its panel */
void ui_settings_request(void);   /* + and - pressed together */
int ui_settings_active(void);
void ui_settings_tick(void);      /* the pad thread, every poll (returns at once when closed) */
const uint32_t *ui_settings_panel_lock(uint32_t *version); /* NULL when closed (then nothing to unlock) */
void ui_settings_panel_unlock(void);

#ifdef __cplusplus
}
#endif

#endif
