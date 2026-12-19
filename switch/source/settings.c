/* The player's settings (A215): sdmc:/switch/gow3/gow3_nx.ini (key=value, # comments), with the older single-value
 * files as the fallback for a key the file does not have. See include/gow3_settings.h. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "../include/gow3_settings.h"

extern FILE *g_gow3_log_file;
void gow3_log_flush(void);
extern volatile uint8_t g_cheat_health; /* x64ctx.c */

#define INI_PATH "sdmc:/switch/gow3/gow3_nx.ini"
#define L(pt, en, es) gow3_tr(pt, en, es)

Gow3Settings g_settings;

void gow3_settings_defaults(Gow3Settings *s) {
    s->lines = GOW3_DEFAULT_LINES;
    s->fps_cap = GOW3_DEFAULT_FPS_CAP;
    s->cpu_mhz = GOW3_DEFAULT_CPU_MHZ;
    s->gpu_mhz = GOW3_DEFAULT_GPU_MHZ;
    s->mem_mhz = GOW3_DEFAULT_MEM_MHZ;
    s->overlay_fps = 1;
    s->overlay_shaders = 1;
    s->skip_cutscenes = 0;
    s->infinite_health = 0;
    s->depth_of_field = 1;
    s->bloom = 0; /* off by default (the user, 2026-12-02: ~4-5 ms of GPU, A256) */
    s->clock_mode = GOW3_CLOCK_PROJECT;
    s->language = GOW3_LANG_AUTO;
    s->vibration = 1;
}

/* an older flag file is on when it exists and does not start with '0' (as the renderer's FlagFile) */
static int file_exists(const char *name) {
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/switch/gow3/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    const int c = fgetc(f);
    fclose(f);
    return c != '0';
}

static int read_float(const char *name, float *out) {
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/switch/gow3/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    const int ok = fscanf(f, "%f", out) == 1;
    fclose(f);
    return ok;
}

/* the older files (before the menu): what a key missing from the .ini takes */
static void load_legacy(Gow3Settings *s) {
    float v;
    if (read_float("dk_scale", &v) && v >= 0.25f && v <= 1.f) s->lines = (int)(v * 1080.f + 0.5f);
    if (read_float("dk_fps_cap", &v)) s->fps_cap = (int)v;
    if (read_float("cpu_mhz", &v) && v > 0) s->cpu_mhz = (int)v;
    if (read_float("gpu_mhz", &v) && v > 0) s->gpu_mhz = (int)v;
    if (read_float("mem_mhz", &v) && v > 0) s->mem_mhz = (int)v;
    if (file_exists("no_fps")) s->overlay_fps = 0;
    if (file_exists("skip_cutscenes")) s->skip_cutscenes = 1;
    if (file_exists("clock_off")) s->clock_mode = GOW3_CLOCK_SYSTEM; /* the file that left the clocks alone (log 167) */
}

static const struct {
    const char *key;
    size_t offset;
} k_keys[] = {
    {"resolution", offsetof(Gow3Settings, lines)},
    {"fps_cap", offsetof(Gow3Settings, fps_cap)},
    {"cpu_mhz", offsetof(Gow3Settings, cpu_mhz)},
    {"gpu_mhz", offsetof(Gow3Settings, gpu_mhz)},
    {"mem_mhz", offsetof(Gow3Settings, mem_mhz)},
    {"overlay_fps", offsetof(Gow3Settings, overlay_fps)},
    {"overlay_shaders", offsetof(Gow3Settings, overlay_shaders)},
    {"skip_cutscenes", offsetof(Gow3Settings, skip_cutscenes)},
    {"infinite_health", offsetof(Gow3Settings, infinite_health)},
    {"depth_of_field", offsetof(Gow3Settings, depth_of_field)},
    {"bloom", offsetof(Gow3Settings, bloom)},
    {"clock_mode", offsetof(Gow3Settings, clock_mode)},
    {"language", offsetof(Gow3Settings, language)},
    {"vibration", offsetof(Gow3Settings, vibration)},
};
#define KEY_COUNT (sizeof(k_keys) / sizeof(k_keys[0]))

static int *field(Gow3Settings *s, size_t i) { return (int *)((char *)s + k_keys[i].offset); }

/* values outside what the menu offers are brought back in */
static void sanitize(Gow3Settings *s) {
    if (s->lines < 360) s->lines = 360;
    if (s->lines > 1080) s->lines = 1080;
    if (s->fps_cap != 0 && s->fps_cap != 20 && s->fps_cap != 30 && s->fps_cap != 60) s->fps_cap = s->fps_cap > 45 ? 60 : 30;
    if (s->cpu_mhz < 200 || s->cpu_mhz > 3000) s->cpu_mhz = GOW3_DEFAULT_CPU_MHZ;
    if (s->gpu_mhz < 70 || s->gpu_mhz > 2000) s->gpu_mhz = GOW3_DEFAULT_GPU_MHZ;
    if (s->mem_mhz < 600 || s->mem_mhz > 3200) s->mem_mhz = GOW3_DEFAULT_MEM_MHZ;
    s->overlay_fps = s->overlay_fps != 0;
    s->overlay_shaders = s->overlay_shaders != 0;
    s->skip_cutscenes = s->skip_cutscenes != 0;
    if (s->infinite_health != 0 && s->infinite_health != 1 && s->infinite_health != 3) s->infinite_health = 0;
    s->depth_of_field = s->depth_of_field != 0;
    s->bloom = s->bloom != 0;
    s->clock_mode = s->clock_mode == GOW3_CLOCK_SYSTEM ? GOW3_CLOCK_SYSTEM : GOW3_CLOCK_PROJECT;
    if (s->language < 0 || s->language >= GOW3_LANG_COUNT) s->language = GOW3_LANG_AUTO;
    s->vibration = s->vibration != 0;
}

void gow3_settings_load(void) {
    Gow3Settings s;
    gow3_settings_defaults(&s);
    load_legacy(&s);
    int from_ini = 0;
    FILE *f = fopen(INI_PATH, "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == ';' || *p == '\n' || !*p) continue;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = 0;
            char *end = eq;
            while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
            for (size_t i = 0; i < KEY_COUNT; i++)
                if (!strcmp(p, k_keys[i].key)) {
                    *field(&s, i) = atoi(eq + 1);
                    from_ini++;
                }
        }
        fclose(f);
    }
    sanitize(&s);
    g_settings = s;
    g_cheat_health = (uint8_t)s.infinite_health;
    {
        extern volatile uint8_t g_gfx_bloom; /* x64ctx.c (A256) */
        g_gfx_bloom = (uint8_t)s.bloom;
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file,
                "[CONFIG] %s: %d linhas, fps %d, clocks %d/%d/%d, overlay fps %d sh %d, pular cutscenes %d, vida infinita %d, "
                "profundidade de campo %d, bloom %d, modo de clock %s, idioma %s, vibracao %d\n",
                from_ini ? "gow3_nx.ini" : "padrao/arquivos antigos", s.lines, s.fps_cap, s.cpu_mhz, s.gpu_mhz, s.mem_mhz,
                s.overlay_fps, s.overlay_shaders, s.skip_cutscenes, s.infinite_health, s.depth_of_field, s.bloom,
                s.clock_mode == GOW3_CLOCK_SYSTEM ? "manual (sistema)" : "padrao do projeto",
                s.language == GOW3_LANG_AUTO ? "automatico" : gow3_lang_name(s.language), s.vibration);
        gow3_log_flush();
    }
}

int gow3_settings_save(void) {
    FILE *f = fopen(INI_PATH ".tmp", "w");
    if (!f) return 0;
    fprintf(f, "# GOW3 NX: configuracoes. O menu do jogo (+ e - juntos) grava este arquivo.\n"
               "# resolution: 360, 405, 477, 540 ou 720 (vale ao reiniciar). fps_cap: 30, 60 ou 0 (sem limite).\n"
               "# clock_mode: 0 padrao do projeto (o jogo usa cpu_mhz/gpu_mhz/mem_mhz, padrao 1785/768/1600),\n"
               "#   1 manual (o jogo nao mexe nos clocks: valem os do sistema ou do Horizon OC / sys-clk).\n"
               "# infinite_health: 0 desligada, 1 jogador, 3 todos. language: 0 automatico, 1 pt, 2 en, 3 es.\n"
               "# vibration: 1 o controle vibra, 0 nunca.\n");
    for (size_t i = 0; i < KEY_COUNT; i++) fprintf(f, "%s=%d\n", k_keys[i].key, *field(&g_settings, i));
    const int ok = fclose(f) == 0;
    if (ok) {
        remove(INI_PATH);
        if (rename(INI_PATH ".tmp", INI_PATH) != 0) return 0;
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[CONFIG] gow3_nx.ini %s\n", ok ? "gravado" : "nao gravado");
        gow3_log_flush();
    }
    return ok;
}

/* --- language (2026-12-13) ------------------------------------------------------------------------------------------- */

int gow3_lang_system(void) {
    static int s_system = -1;
    if (s_system < 0) {
        int lang = GOW3_LANG_EN;
        u64 code = 0;
        SetLanguage sl;
        if (R_SUCCEEDED(setInitialize())) {
            if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &sl))) {
                if (sl == SetLanguage_PT || sl == SetLanguage_PTBR) lang = GOW3_LANG_PT;
                else if (sl == SetLanguage_ES || sl == SetLanguage_ES419) lang = GOW3_LANG_ES;
            }
            setExit();
        }
        s_system = lang;
    }
    return s_system;
}

int gow3_lang(void) {
    const int l = g_settings.language;
    return l > GOW3_LANG_AUTO && l < GOW3_LANG_COUNT ? l : gow3_lang_system();
}

const char *gow3_lang_name(int lang) {
    switch (lang) {
    case GOW3_LANG_PT: return "Portugues";
    case GOW3_LANG_EN: return "English";
    case GOW3_LANG_ES: return "Espanol";
    default: return L("Automatico", "Automatic", "Automatico");
    }
}
