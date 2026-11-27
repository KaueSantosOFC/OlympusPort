/* The player's settings (A215): sdmc:/switch/gow3/gow3_nx.ini (key=value, # comments), with the older single-value
 * files as the fallback for a key the file does not have. See include/gow3_settings.h. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/gow3_settings.h"

extern FILE *g_gow3_log_file;
void gow3_log_flush(void);
extern volatile uint8_t g_cheat_health; /* x64ctx.c */

#define INI_PATH "sdmc:/switch/gow3/gow3_nx.ini"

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
                "profundidade de campo %d, bloom %d\n",
                from_ini ? "gow3_nx.ini" : "padrao/arquivos antigos", s.lines, s.fps_cap, s.cpu_mhz, s.gpu_mhz, s.mem_mhz,
                s.overlay_fps, s.overlay_shaders, s.skip_cutscenes, s.infinite_health, s.depth_of_field, s.bloom);
        gow3_log_flush();
    }
}

int gow3_settings_save(void) {
    FILE *f = fopen(INI_PATH ".tmp", "w");
    if (!f) return 0;
    fprintf(f, "# GOW3 NX: configuracoes. O menu do jogo (+ e - juntos) grava este arquivo.\n"
               "# resolution: 360, 405, 477, 540 ou 720 (vale ao reiniciar). fps_cap: 30, 60 ou 0 (sem limite).\n"
               "# cpu_mhz/gpu_mhz/mem_mhz: padrao 1785/768/1600 (acima do maximo do sistema: precisa de overclock).\n"
               "# infinite_health: 0 desligada, 1 jogador, 3 todos.\n");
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
