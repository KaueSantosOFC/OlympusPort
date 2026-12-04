/* The in-game settings menu (A215): + and - pressed together open it (hle_pad.c), the game reads a neutral controller
 * while it is open, and the renderer blits its panel at the centre of the screen (gow3_render_dk.cpp). Tabs with L/R,
 * Up/Down choose, Left/Right or A change (A runs an action), + or B close; what changed is saved to gow3_nx.ini.
 * Everything applies at once except the resolution (at the next start). Drawn on the CPU with the console's shared
 * font, as the save list (ui_choice.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <switch.h>
#include "../include/gow3_settings.h"
#include "../include/ui_choice.h"

extern FILE *g_gow3_log_file;
void gow3_log_flush(void);
extern volatile uint8_t g_cheat_health; /* x64ctx.c */
extern volatile uint8_t g_gfx_bloom; /* x64ctx.c (A256) */
void hle_pad_ui_focus(int on);
uint64_t hle_pad_ui_take(uint64_t *held);
int ui_font_ready(void);
int ui_draw_text(uint32_t *panel, int x, int y, int px, uint32_t rgb, const char *text, int max_x);
void ui_fill_rect(uint32_t *panel, int x, int y, int w, int h, uint32_t abgr);
int ui_choice_is_open(void);
void camera_diag_freeze(int on);            /* camera_diag.c (A272) */
int camera_diag_save(char *name, size_t size);
void gow3_dk_set_vcache(const char *what, int value); /* gow3_render_dk.cpp */
void nx_clock_set_mhz(int m, unsigned mhz);          /* clocks_nx.c */
unsigned nx_clock_get_mhz(int m);

/* RGBA8 in memory: 0xAABBGGRR */
#define COL(r, g, b) (0xff000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

enum { TAB_VIDEO, TAB_CLOCK, TAB_OVERLAY, TAB_GAME, TAB_SYSTEM, TAB_COUNT };
static const char *const k_tabs[TAB_COUNT] = {"Vídeo", "Clock", "Overlay", "Jogo", "Sistema"};

enum {
    IT_RESOLUTION, IT_FPS, IT_DOF, IT_BLOOM,
    IT_CLOCK_DEFAULT, IT_CPU, IT_GPU, IT_MEM,
    IT_OVL_FPS, IT_OVL_SH,
    IT_CUTSCENES, IT_HEALTH,
    IT_DIAG, IT_CAMREC, IT_RESET_ALL,
};
static const int k_tab_items[TAB_COUNT][5] = {
    {IT_RESOLUTION, IT_FPS, IT_DOF, IT_BLOOM, -1},
    {IT_CLOCK_DEFAULT, IT_CPU, IT_GPU, IT_MEM, -1},
    {IT_OVL_FPS, IT_OVL_SH, -1},
    {IT_CUTSCENES, IT_HEALTH, -1},
    {IT_DIAG, IT_CAMREC, IT_RESET_ALL, -1},
};

static const int k_lines[] = {360, 405, 477, 540, 720};
static const int k_fps[] = {30, 60, 0};
static const int k_cpu[] = {1020, 1224, 1428, 1581, 1785, 1963, 2091, 2295, 2397};
static const int k_gpu[] = {460, 614, 768, 921, 1075, 1228, 1267, 1305, 1536};
static const int k_mem[] = {1331, 1600, 1862, 2133};
static const int k_health[] = {0, 1, 3};
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static Mutex s_lock;
static uint32_t s_panel[UI_PANEL_W * UI_PANEL_H];
static uint32_t s_version;
static volatile int s_active, s_request;
static int s_tab, s_focus, s_dirty, s_lines_at_start = -1;
static uint64_t s_open_ns, s_repeat_ns;
static uint64_t s_repeat_bits;
static char s_status[96];

static void log_text(const char *text) {
    if (!g_gow3_log_file) return;
    fprintf(g_gow3_log_file, "[MENU] %s\n", text);
    gow3_log_flush();
}

static int tab_count(int tab) {
    int n = 0;
    while (n < 5 && k_tab_items[tab][n] >= 0) n++;
    return n;
}

/* the index of `value` in a list (the nearest one when it is not there) */
static int index_of(const int *list, int count, int value) {
    int best = 0;
    for (int i = 1; i < count; i++)
        if (abs(list[i] - value) < abs(list[best] - value)) best = i;
    return best;
}

static int step(const int *list, int count, int value, int dir) {
    const int i = index_of(list, count, value);
    return list[(i + dir + count) % count];
}

static void apply_clocks(void) {
    nx_clock_set_mhz(0, (unsigned)g_settings.cpu_mhz);
    nx_clock_set_mhz(1, (unsigned)g_settings.gpu_mhz);
    nx_clock_set_mhz(2, (unsigned)g_settings.mem_mhz);
}

/* everything that applies while playing */
static void apply_all(void) {
    gow3_dk_set_vcache("fpscap", g_settings.fps_cap);
    gow3_dk_set_vcache("overlay", g_settings.overlay_fps);
    gow3_dk_set_vcache("overlaysh", g_settings.overlay_shaders);
    gow3_dk_set_vcache("dof", g_settings.depth_of_field);
    g_gfx_bloom = (uint8_t)g_settings.bloom;
    g_cheat_health = (uint8_t)g_settings.infinite_health;
    apply_clocks();
}

/* the log so far, copied to sdmc:/switch/gow3/diagnostico/ (to send with a bug report) */
static void save_diagnostic(void) {
    gow3_log_flush();
    svcSleepThread(300000000ULL); /* the log's writer thread empties its ring */
    mkdir("sdmc:/switch/gow3/diagnostico", 0777);
    char name[128];
    const time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(name, sizeof(name), "sdmc:/switch/gow3/diagnostico/diag_%04d%02d%02d_%02d%02d%02d.log", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    FILE *in = fopen("sdmc:/switch/gow3/gow3.log", "rb");
    FILE *out = in ? fopen(name, "wb") : NULL;
    size_t total = 0;
    if (in && out) {
        static char buf[64 * 1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) total += fwrite(buf, 1, n, out);
    }
    if (out) fclose(out);
    if (in) fclose(in);
    snprintf(s_status, sizeof(s_status), out ? "Gravado: diagnostico/%s (%u KB)" : "Não foi possível gravar o diagnóstico",
             out ? strrchr(name, '/') + 1 : "", (unsigned)(total >> 10));
    log_text(s_status);
}

static void value_text(int item, char *out, size_t size) {
    switch (item) {
    case IT_RESOLUTION: {
        const int l = g_settings.lines;
        snprintf(out, size, "%dp (%dx%d)", l, (l * 16 / 9 + 1) & ~1, l);
        break;
    }
    case IT_FPS:
        if (g_settings.fps_cap == 0) snprintf(out, size, "Sem limite");
        else snprintf(out, size, "%d fps", g_settings.fps_cap);
        break;
    case IT_CLOCK_DEFAULT: {
        const int is_default = g_settings.cpu_mhz == GOW3_DEFAULT_CPU_MHZ && g_settings.gpu_mhz == GOW3_DEFAULT_GPU_MHZ &&
                               g_settings.mem_mhz == GOW3_DEFAULT_MEM_MHZ;
        snprintf(out, size, is_default ? "Em uso" : "Aplicar (%d/%d/%d)", GOW3_DEFAULT_CPU_MHZ, GOW3_DEFAULT_GPU_MHZ, GOW3_DEFAULT_MEM_MHZ);
        break;
    }
    case IT_CPU: case IT_GPU: case IT_MEM: {
        const int m = item - IT_CPU;
        const int want = m == 0 ? g_settings.cpu_mhz : m == 1 ? g_settings.gpu_mhz : g_settings.mem_mhz;
        const unsigned got = nx_clock_get_mhz(m);
        if (!got) snprintf(out, size, "%d MHz", want);
        else if ((int)got == want) snprintf(out, size, "%d MHz", want);
        else snprintf(out, size, "%d MHz (em uso: %u)", want, got);
        break;
    }
    case IT_DOF: snprintf(out, size, "%s", g_settings.depth_of_field ? "Ligada" : "Desligada"); break;
    case IT_BLOOM: snprintf(out, size, "%s", g_settings.bloom ? "Ligado" : "Desligado"); break;
    case IT_OVL_FPS: snprintf(out, size, "%s", g_settings.overlay_fps ? "Ligado" : "Desligado"); break;
    case IT_OVL_SH: snprintf(out, size, "%s", g_settings.overlay_shaders ? "Ligado" : "Desligado"); break;
    case IT_CUTSCENES: snprintf(out, size, "%s", g_settings.skip_cutscenes ? "Sim" : "Não"); break;
    case IT_HEALTH:
        snprintf(out, size, "%s", g_settings.infinite_health == 0 ? "Desligada" : g_settings.infinite_health == 1 ? "Jogador" : "Todos");
        break;
    case IT_DIAG: snprintf(out, size, "Gravar"); break;
    case IT_CAMREC: snprintf(out, size, "Gravar"); break;
    case IT_RESET_ALL: snprintf(out, size, "Restaurar"); break;
    default: out[0] = 0;
    }
}

static const char *label(int item) {
    switch (item) {
    case IT_RESOLUTION: return "Resolução";
    case IT_FPS: return "Limite de FPS";
    case IT_CLOCK_DEFAULT: return "Clock padrão";
    case IT_CPU: return "CPU";
    case IT_GPU: return "GPU";
    case IT_MEM: return "Memória";
    case IT_DOF: return "Profundidade de campo";
    case IT_BLOOM: return "Bloom";
    case IT_OVL_FPS: return "FPS na tela";
    case IT_OVL_SH: return "Shaders (SH) na tela";
    case IT_CUTSCENES: return "Pular cutscenes";
    case IT_HEALTH: return "Vida infinita";
    case IT_DIAG: return "Diagnóstico";
    case IT_CAMREC: return "Câmera (últimos 13 s)";
    case IT_RESET_ALL: return "Tudo ao padrão";
    default: return "";
    }
}

static const char *hint(int item) {
    switch (item) {
    case IT_RESOLUTION:
        return g_settings.lines != s_lines_at_start ? "Vale ao reiniciar o jogo. Padrão: 540p."
                                                    : "Resolução interna do jogo (vale ao reiniciar). Padrão: 540p.";
    case IT_FPS: return "Sem limite: sem sincronia vertical (pode cortar a imagem). Padrão: 30.";
    case IT_CLOCK_DEFAULT: return "Volta CPU, GPU e memória ao padrão do projeto (1785/768/1600 MHz).";
    case IT_CPU: case IT_GPU: case IT_MEM:
        return "Acima do máximo do sistema só com overclock (sys-clk, Horizon OC). Use por sua conta.";
    case IT_DOF: return "Desfoque do fundo em cutscenes e closes.";
    case IT_BLOOM: return "Brilho em volta das luzes. Desligado: menos GPU (os menus continuam com ele).";
    case IT_OVL_FPS: return "Quadros por segundo no canto da tela.";
    case IT_OVL_SH: return "Shaders sendo lidos ou compilados (SH) ao lado do FPS.";
    case IT_CUTSCENES: return "Pula os vídeos das cutscenes assim que começam.";
    case IT_HEALTH: return "Para testes: vida cheia o tempo todo.";
    case IT_DIAG: return "Copia o log para sdmc:/switch/gow3/diagnostico/ (para relatar um problema).";
    case IT_CAMREC: return "Abra o menu logo depois do problema: grava a câmera dos 13 s antes dele.";
    case IT_RESET_ALL: return "Todas as opções ao padrão do projeto.";
    default: return "";
    }
}

static void render(void) {
    uint32_t *p = s_panel;
    ui_fill_rect(p, 0, 0, UI_PANEL_W, UI_PANEL_H, COL(20, 16, 14));
    ui_fill_rect(p, 0, 0, UI_PANEL_W, 3, COL(150, 30, 24));
    ui_fill_rect(p, 0, UI_PANEL_H - 3, UI_PANEL_W, 3, COL(150, 30, 24));
    ui_draw_text(p, 28, 40, 26, COL(235, 225, 205), "Configurações", UI_PANEL_W - 28);
    /* tabs */
    int x = 28;
    for (int t = 0; t < TAB_COUNT; t++) {
        const int sel = t == s_tab;
        const int start = x;
        const int end = ui_draw_text(p, x + 10, 80, 20, sel ? COL(250, 245, 235) : COL(170, 160, 145), k_tabs[t], UI_PANEL_W - 20);
        if (sel) {
            ui_fill_rect(p, start, 86, end - start + 10, 3, COL(230, 180, 90));
        }
        x = end + 22;
    }
    ui_draw_text(p, UI_PANEL_W - 70, 80, 16, COL(150, 140, 125), "L / R", UI_PANEL_W);
    ui_fill_rect(p, 28, 94, UI_PANEL_W - 56, 1, COL(90, 70, 60));
    /* items */
    const int n = tab_count(s_tab), item_h = 50, list_y = 104;
    char value[96];
    for (int i = 0; i < n; i++) {
        const int item = k_tab_items[s_tab][i];
        const int y = list_y + i * item_h;
        const int sel = i == s_focus;
        if (sel) {
            ui_fill_rect(p, 20, y + 2, UI_PANEL_W - 40, item_h - 4, COL(110, 26, 20));
            ui_fill_rect(p, 20, y + 2, 6, item_h - 4, COL(230, 180, 90));
        }
        ui_draw_text(p, 44, y + 32, 21, COL(250, 245, 235), label(item), 400);
        value_text(item, value, sizeof(value));
        char shown[110];
        snprintf(shown, sizeof(shown), sel ? "\xe2\x97\x80  %s  \xe2\x96\xb6" : "%s", value);
        ui_draw_text(p, sel ? 390 : 412, y + 32, 20, sel ? COL(240, 200, 120) : COL(200, 190, 175), shown, UI_PANEL_W - 30);
    }
    /* the focused item's note, the last action's result, the buttons */
    if (n > 0) ui_draw_text(p, 28, UI_PANEL_H - 64, 16, COL(190, 180, 165), hint(k_tab_items[s_tab][s_focus]), UI_PANEL_W - 28);
    if (s_status[0]) ui_draw_text(p, 28, UI_PANEL_H - 42, 16, COL(140, 210, 140), s_status, UI_PANEL_W - 28);
    ui_draw_text(p, 28, UI_PANEL_H - 14, 16, COL(200, 190, 175),
                 "\xe2\x86\x91\xe2\x86\x93 escolher    \xe2\x86\x90\xe2\x86\x92 / A mudar    L / R abas    + ou B fechar e salvar",
                 UI_PANEL_W - 20);
    s_version++;
}

/* Left/Right (dir -1/1) or A (dir 1, or run an action) on the focused item */
static void change(int item, int dir, int action) {
    switch (item) {
    case IT_RESOLUTION: g_settings.lines = step(k_lines, COUNT(k_lines), g_settings.lines, dir); break;
    case IT_FPS:
        g_settings.fps_cap = step(k_fps, COUNT(k_fps), g_settings.fps_cap, dir);
        gow3_dk_set_vcache("fpscap", g_settings.fps_cap);
        break;
    case IT_CLOCK_DEFAULT:
        if (!action) return;
        g_settings.cpu_mhz = GOW3_DEFAULT_CPU_MHZ;
        g_settings.gpu_mhz = GOW3_DEFAULT_GPU_MHZ;
        g_settings.mem_mhz = GOW3_DEFAULT_MEM_MHZ;
        apply_clocks();
        snprintf(s_status, sizeof(s_status), "Clocks no padrão (%d/%d/%d MHz)", GOW3_DEFAULT_CPU_MHZ, GOW3_DEFAULT_GPU_MHZ, GOW3_DEFAULT_MEM_MHZ);
        break;
    case IT_CPU:
        g_settings.cpu_mhz = step(k_cpu, COUNT(k_cpu), g_settings.cpu_mhz, dir);
        nx_clock_set_mhz(0, (unsigned)g_settings.cpu_mhz);
        break;
    case IT_GPU:
        g_settings.gpu_mhz = step(k_gpu, COUNT(k_gpu), g_settings.gpu_mhz, dir);
        nx_clock_set_mhz(1, (unsigned)g_settings.gpu_mhz);
        break;
    case IT_MEM:
        g_settings.mem_mhz = step(k_mem, COUNT(k_mem), g_settings.mem_mhz, dir);
        nx_clock_set_mhz(2, (unsigned)g_settings.mem_mhz);
        break;
    case IT_DOF:
        g_settings.depth_of_field = !g_settings.depth_of_field;
        gow3_dk_set_vcache("dof", g_settings.depth_of_field);
        break;
    case IT_BLOOM:
        g_settings.bloom = !g_settings.bloom;
        g_gfx_bloom = (uint8_t)g_settings.bloom;
        break;
    case IT_OVL_FPS:
        g_settings.overlay_fps = !g_settings.overlay_fps;
        gow3_dk_set_vcache("overlay", g_settings.overlay_fps);
        break;
    case IT_OVL_SH:
        g_settings.overlay_shaders = !g_settings.overlay_shaders;
        gow3_dk_set_vcache("overlaysh", g_settings.overlay_shaders);
        break;
    case IT_CUTSCENES: g_settings.skip_cutscenes = !g_settings.skip_cutscenes; break;
    case IT_HEALTH:
        g_settings.infinite_health = step(k_health, COUNT(k_health), g_settings.infinite_health, dir);
        g_cheat_health = (uint8_t)g_settings.infinite_health;
        break;
    case IT_DIAG:
        if (!action) return;
        save_diagnostic();
        return;
    case IT_CAMREC: {
        if (!action) return;
        char name[128];
        const int n = camera_diag_save(name, sizeof(name));
        if (n > 0) snprintf(s_status, sizeof(s_status), "Gravado: diagnostico/%s (%d quadros)", strrchr(name, '/') + 1, n);
        else snprintf(s_status, sizeof(s_status), n ? "Não foi possível gravar a câmera" : "Câmera: nada gravado ainda");
        log_text(s_status);
        return;
    }
    case IT_RESET_ALL:
        if (!action) return;
        gow3_settings_defaults(&g_settings);
        apply_all();
        snprintf(s_status, sizeof(s_status), "Tudo ao padrão (a resolução vale ao reiniciar)");
        break;
    default: return;
    }
    s_dirty = 1;
}

static void open_menu(void) {
    if (ui_choice_is_open()) return; /* the save list has the input */
    if (!ui_font_ready()) {
        log_text("fonte do sistema indisponivel: menu nao aberto");
        return;
    }
    mutexLock(&s_lock);
    if (s_lines_at_start < 0) s_lines_at_start = g_settings.lines;
    s_focus = 0;
    s_dirty = 0;
    s_status[0] = 0;
    s_repeat_bits = 0;
    s_open_ns = armTicksToNs(armGetSystemTick());
    camera_diag_freeze(1); /* what led to the menu stays for its Camera item */
    hle_pad_ui_take(NULL);
    hle_pad_ui_focus(1);
    render();
    s_active = 1;
    mutexUnlock(&s_lock);
    log_text("aberto");
}

static void close_menu(void) {
    mutexLock(&s_lock);
    s_active = 0;
    mutexUnlock(&s_lock);
    camera_diag_freeze(0);
    hle_pad_ui_focus(0);
    if (s_dirty) gow3_settings_save();
    log_text(s_dirty ? "fechado (configuracoes gravadas)" : "fechado");
}

void ui_settings_request(void) { s_request = 1; }
int ui_settings_active(void) { return s_active; }

void ui_settings_tick(void) {
    if (s_request) {
        s_request = 0;
        if (!s_active) open_menu();
        return;
    }
    if (!s_active) return;
    uint64_t held;
    const uint64_t down = hle_pad_ui_take(&held);
    const uint64_t now = armTicksToNs(armGetSystemTick());
    if (now - s_open_ns < 200000000ull) return; /* the presses that opened it */
    if (down & (HidNpadButton_Plus | HidNpadButton_B)) {
        close_menu();
        return;
    }
    const uint64_t up_b = HidNpadButton_Up | HidNpadButton_StickLUp, down_b = HidNpadButton_Down | HidNpadButton_StickLDown;
    const uint64_t left_b = HidNpadButton_Left | HidNpadButton_StickLLeft, right_b = HidNpadButton_Right | HidNpadButton_StickLRight;
    const uint64_t dirs = up_b | down_b | left_b | right_b;
    /* held directions repeat after 0.4 s, every 0.12 s */
    uint64_t press = down;
    if (down & dirs) {
        s_repeat_bits = down & dirs;
        s_repeat_ns = now + 400000000ull;
    } else if (s_repeat_bits && (held & s_repeat_bits) && now >= s_repeat_ns) {
        press |= held & s_repeat_bits;
        s_repeat_ns = now + 120000000ull;
    } else if (!(held & s_repeat_bits)) {
        s_repeat_bits = 0;
    }
    if (!press) return;
    mutexLock(&s_lock);
    const int n = tab_count(s_tab);
    if (press & (HidNpadButton_L | HidNpadButton_ZL)) s_tab = (s_tab + TAB_COUNT - 1) % TAB_COUNT, s_focus = 0, s_status[0] = 0;
    else if (press & (HidNpadButton_R | HidNpadButton_ZR)) s_tab = (s_tab + 1) % TAB_COUNT, s_focus = 0, s_status[0] = 0;
    else if (press & up_b) s_focus = (s_focus + n - 1) % n;
    else if (press & down_b) s_focus = (s_focus + 1) % n;
    else if (press & left_b) change(k_tab_items[s_tab][s_focus], -1, 0);
    else if (press & right_b) change(k_tab_items[s_tab][s_focus], 1, 0);
    else if (press & HidNpadButton_A) {
        if (k_tab_items[s_tab][s_focus] == IT_DIAG) {
            /* copying the log takes a moment: not with the panel locked (the renderer would wait) */
            mutexUnlock(&s_lock);
            save_diagnostic();
            mutexLock(&s_lock);
        } else {
            change(k_tab_items[s_tab][s_focus], 1, 1);
        }
    }
    render();
    mutexUnlock(&s_lock);
}

const uint32_t *ui_settings_panel_lock(uint32_t *version) {
    mutexLock(&s_lock);
    if (!s_active) {
        mutexUnlock(&s_lock);
        return NULL;
    }
    *version = s_version;
    return s_panel;
}

void ui_settings_panel_unlock(void) { mutexUnlock(&s_lock); }
