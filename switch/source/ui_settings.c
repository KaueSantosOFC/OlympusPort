/* The in-game settings menu (A215): + and - pressed together open it (hle_pad.c), the game reads a neutral controller
 * while it is open, and the renderer blits its panel at the centre of the screen (gow3_render_dk.cpp). Tabs with L/R,
 * Up/Down choose, Left/Right or A change (A runs an action), + or B close; what changed is saved to gow3_nx.ini.
 * Everything applies at once except the resolution (at the next start). Drawn on the CPU with the console's shared
 * font, as the save list (ui_choice.c). Texts in Portuguese, English and Spanish (gow3_lang, the System tab's
 * Language; 2026-12-13). The Clock tab (2026-12-13): the project's rates or manual (the game leaves the clocks to the
 * system, Horizon OC or sys-clk); CPU/GPU/memory only show the rates in use. */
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
void hle_pad_vibration_stop(void);      /* hle_pad.c (A332) */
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
void nx_clock_set_mode(int mode);
int nx_clock_is_system(void);

#define L(pt, en, es) gow3_tr(pt, en, es)

/* RGBA8 in memory: 0xAABBGGRR */
#define COL(r, g, b) (0xff000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

enum { TAB_VIDEO, TAB_CLOCK, TAB_OVERLAY, TAB_GAME, TAB_SYSTEM, TAB_COUNT };

static const char *tab_name(int t) {
    switch (t) {
    case TAB_VIDEO: return L("Vídeo", "Video", "Vídeo");
    case TAB_CLOCK: return L("Clock", "Clock", "Reloj");
    case TAB_OVERLAY: return "Overlay";
    case TAB_GAME: return L("Jogo", "Game", "Juego");
    default: return L("Sistema", "System", "Sistema");
    }
}

enum {
    IT_RESOLUTION, IT_FPS, IT_DOF, IT_BLOOM,
    IT_CLOCK_MODE, IT_CPU, IT_GPU, IT_MEM,
    IT_OVL_FPS, IT_OVL_SH,
    IT_CUTSCENES, IT_HEALTH, IT_VIBRATION,
    IT_LANGUAGE, IT_DIAG, IT_CAMREC, IT_RESET_ALL,
};
static const int k_tab_items[TAB_COUNT][5] = {
    {IT_RESOLUTION, IT_FPS, IT_DOF, IT_BLOOM, -1},
    {IT_CLOCK_MODE, IT_CPU, IT_GPU, IT_MEM, -1},
    {IT_OVL_FPS, IT_OVL_SH, -1},
    {IT_CUTSCENES, IT_HEALTH, IT_VIBRATION, -1},
    {IT_LANGUAGE, IT_DIAG, IT_CAMREC, IT_RESET_ALL, -1},
};

static const int k_lines[] = {360, 405, 477, 540, 720};
static const int k_fps[] = {30, 60, 0};
static const int k_health[] = {0, 1, 3};
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static Mutex s_lock;
static uint32_t s_panel[UI_PANEL_W * UI_PANEL_H];
static uint32_t s_version;
static volatile int s_active, s_request;
static int s_tab, s_focus, s_dirty, s_lines_at_start = -1;
static uint64_t s_open_ns, s_repeat_ns, s_clock_draw_ns;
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

/* the mode, then (the project's mode only) the rates */
static void apply_clocks(void) {
    nx_clock_set_mode(g_settings.clock_mode);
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
    if (out)
        snprintf(s_status, sizeof(s_status), L("Gravado: diagnostico/%s (%u KB)", "Saved: diagnostico/%s (%u KB)", "Guardado: diagnostico/%s (%u KB)"),
                 strrchr(name, '/') + 1, (unsigned)(total >> 10));
    else
        snprintf(s_status, sizeof(s_status), "%s", L("Não foi possível gravar o diagnóstico", "Could not save the diagnostic",
                                                     "No se pudo guardar el diagnóstico"));
    log_text(s_status);
}

/* the menu's font has accents (gow3_lang_name is the launcher's plain ASCII) */
static const char *lang_name(int lang) {
    switch (lang) {
    case GOW3_LANG_PT: return "Português";
    case GOW3_LANG_EN: return "English";
    case GOW3_LANG_ES: return "Español";
    default: return L("Automático", "Automatic", "Automático");
    }
}

static void value_text(int item, char *out, size_t size) {
    const char *on = L("Ligado", "On", "Activado"), *off = L("Desligado", "Off", "Desactivado");
    switch (item) {
    case IT_RESOLUTION: {
        const int l = g_settings.lines;
        snprintf(out, size, "%dp (%dx%d)", l, (l * 16 / 9 + 1) & ~1, l);
        break;
    }
    case IT_FPS:
        if (g_settings.fps_cap == 0) snprintf(out, size, "%s", L("Sem limite", "No limit", "Sin límite"));
        else snprintf(out, size, "%d fps", g_settings.fps_cap);
        break;
    case IT_CLOCK_MODE:
        snprintf(out, size, "%s", g_settings.clock_mode == GOW3_CLOCK_SYSTEM ? L("Manual (sistema)", "Manual (system)", "Manual (sistema)")
                                                                            : L("Padrão do projeto", "Project default", "Predeterminado"));
        break;
    case IT_CPU: case IT_GPU: case IT_MEM: {
        /* the rate in use; in the project's mode with the one asked when the system holds another */
        const int m = item - IT_CPU;
        const int want = m == 0 ? g_settings.cpu_mhz : m == 1 ? g_settings.gpu_mhz : g_settings.mem_mhz;
        const unsigned got = nx_clock_get_mhz(m);
        if (!got) snprintf(out, size, "%s", nx_clock_is_system() ? L("do sistema", "system's", "del sistema") : "?");
        else if (nx_clock_is_system() || (int)got == want) snprintf(out, size, "%u MHz", got);
        else snprintf(out, size, L("%u MHz (pedido %d)", "%u MHz (asked %d)", "%u MHz (pedido %d)"), got, want);
        break;
    }
    case IT_DOF: case IT_BLOOM: case IT_OVL_FPS: case IT_OVL_SH: {
        const int v = item == IT_DOF ? g_settings.depth_of_field : item == IT_BLOOM ? g_settings.bloom
                    : item == IT_OVL_FPS ? g_settings.overlay_fps : g_settings.overlay_shaders;
        snprintf(out, size, "%s", v ? on : off);
        break;
    }
    case IT_CUTSCENES: snprintf(out, size, "%s", g_settings.skip_cutscenes ? L("Sim", "Yes", "Sí") : L("Não", "No", "No")); break;
    case IT_VIBRATION: snprintf(out, size, "%s", g_settings.vibration ? on : off); break;
    case IT_HEALTH:
        snprintf(out, size, "%s", g_settings.infinite_health == 0 ? off
                                  : g_settings.infinite_health == 1 ? L("Jogador", "Player", "Jugador") : L("Todos", "Everyone", "Todos"));
        break;
    case IT_LANGUAGE:
        if (g_settings.language == GOW3_LANG_AUTO)
            snprintf(out, size, "%s (%s)", lang_name(GOW3_LANG_AUTO), lang_name(gow3_lang_system()));
        else snprintf(out, size, "%s", lang_name(g_settings.language));
        break;
    case IT_DIAG: case IT_CAMREC: snprintf(out, size, "%s", L("Gravar", "Save", "Guardar")); break;
    case IT_RESET_ALL: snprintf(out, size, "%s", L("Restaurar", "Restore", "Restaurar")); break;
    default: out[0] = 0;
    }
}

static const char *label(int item) {
    switch (item) {
    case IT_RESOLUTION: return L("Resolução", "Resolution", "Resolución");
    case IT_FPS: return L("Limite de FPS", "FPS limit", "Límite de FPS");
    case IT_CLOCK_MODE: return L("Modo de clock", "Clock mode", "Modo de reloj");
    case IT_CPU: return "CPU";
    case IT_GPU: return "GPU";
    case IT_MEM: return L("Memória", "Memory", "Memoria");
    case IT_DOF: return L("Profundidade de campo", "Depth of field", "Profundidad de campo");
    case IT_BLOOM: return "Bloom";
    case IT_OVL_FPS: return L("FPS na tela", "FPS on screen", "FPS en pantalla");
    case IT_OVL_SH: return L("Shaders (SH) na tela", "Shaders (SH) on screen", "Shaders (SH) en pantalla");
    case IT_CUTSCENES: return L("Pular cutscenes", "Skip cutscenes", "Saltar cinemáticas");
    case IT_HEALTH: return L("Vida infinita", "Infinite health", "Vida infinita");
    case IT_VIBRATION: return L("Vibração", "Vibration", "Vibración");
    case IT_LANGUAGE: return L("Idioma", "Language", "Idioma");
    case IT_DIAG: return L("Diagnóstico", "Diagnostic", "Diagnóstico");
    case IT_CAMREC: return L("Câmera (últimos 13 s)", "Camera (last 13 s)", "Cámara (últimos 13 s)");
    case IT_RESET_ALL: return L("Tudo ao padrão", "Reset everything", "Todo por defecto");
    default: return "";
    }
}

static const char *hint(int item) {
    switch (item) {
    case IT_RESOLUTION:
        return g_settings.lines != s_lines_at_start ? L("Vale ao reiniciar o jogo. Padrão: 540p.", "Applies after restarting the game. Default: 540p.",
                                                        "Se aplica al reiniciar el juego. Por defecto: 540p.")
                                                    : L("Resolução interna do jogo (vale ao reiniciar). Padrão: 540p.",
                                                        "The game's internal resolution (applies after restarting). Default: 540p.",
                                                        "Resolución interna del juego (al reiniciar). Por defecto: 540p.");
    case IT_FPS:
        return L("Sem limite: sem sincronia vertical (pode cortar a imagem). Padrão: 30.",
                 "No limit: no vertical sync (the image may tear). Default: 30.",
                 "Sin límite: sin sincronía vertical (la imagen puede cortarse). Por defecto: 30.");
    case IT_CLOCK_MODE:
        return g_settings.clock_mode == GOW3_CLOCK_SYSTEM
                   ? L("Manual: o jogo não mexe nos clocks. Valem os do Horizon OC, sys-clk ou do console.",
                       "Manual: the game leaves the clocks alone (Horizon OC, sys-clk or the console's).",
                       "Manual: el juego no toca los relojes. Valen los de Horizon OC, sys-clk o la consola.")
                   : L("Padrão: o jogo usa CPU 1785, GPU 768 e memória 1600 MHz (recomendado).",
                       "Default: the game uses CPU 1785, GPU 768 and memory 1600 MHz (recommended).",
                       "Predeterminado: el juego usa CPU 1785, GPU 768 y memoria 1600 MHz (recomendado).");
    case IT_CPU: case IT_GPU: case IT_MEM:
        return L("Clock em uso. Para outros valores, use o modo Manual com o Horizon OC ou sys-clk.",
                 "The clock in use now. For other rates, use Manual mode with Horizon OC or sys-clk.",
                 "Reloj en uso ahora. Para otros valores, usa el modo Manual con Horizon OC o sys-clk.");
    case IT_DOF: return L("Desfoque do fundo em cutscenes e closes.", "Background blur in cutscenes and close-ups.",
                          "Desenfoque del fondo en cinemáticas y primeros planos.");
    case IT_BLOOM: return L("Brilho em volta das luzes. Desligado: menos GPU (os menus continuam com ele).",
                            "Glow around lights. Off: less GPU work (the menus keep it).",
                            "Resplandor alrededor de las luces. Apagado: menos GPU (los menús lo mantienen).");
    case IT_OVL_FPS: return L("Quadros por segundo no canto da tela.", "Frames per second in the corner of the screen.",
                              "Cuadros por segundo en la esquina de la pantalla.");
    case IT_OVL_SH: return L("Shaders sendo lidos ou compilados (SH) ao lado do FPS.", "Shaders being loaded or compiled (SH) next to the FPS.",
                             "Shaders cargándose o compilándose (SH) junto al FPS.");
    case IT_CUTSCENES: return L("Pula os vídeos das cutscenes assim que começam.", "Skips the cutscene videos as soon as they start.",
                                "Salta los vídeos de las cinemáticas en cuanto empiezan.");
    case IT_HEALTH: return L("Para testes: vida cheia o tempo todo.", "For testing: full health all the time.",
                             "Para pruebas: vida llena todo el tiempo.");
    case IT_VIBRATION: return L("Vibração do controle. O jogo não tem essa opção nos menus dele.",
                                "The controller's rumble. The game has no option for it in its own menus.",
                                "Vibración del mando. El juego no tiene esa opción en sus menús.");
    case IT_LANGUAGE: return L("Idioma do launcher e destes menus. O texto do jogo usa as Opções do próprio jogo.",
                               "Launcher and menu language. The game's own text follows the game's Options.",
                               "Idioma del launcher y de estos menús. El texto del juego usa las Opciones del juego.");
    case IT_DIAG: return L("Copia o log para sdmc:/switch/gow3/diagnostico/ (para relatar um problema).",
                           "Copies the log to sdmc:/switch/gow3/diagnostico/ (to report a problem).",
                           "Copia el log a sdmc:/switch/gow3/diagnostico/ (para reportar un problema).");
    case IT_CAMREC: return L("Abra o menu logo depois do problema: grava a câmera dos 13 s antes dele.",
                             "Open the menu right after the problem: saves the camera of the 13 s before it.",
                             "Abre el menú justo después del problema: guarda la cámara de los 13 s anteriores.");
    case IT_RESET_ALL: return L("Todas as opções ao padrão do projeto (o idioma fica).", "Every option back to the project's default (the language stays).",
                                "Todas las opciones por defecto (el idioma se mantiene).");
    default: return "";
    }
}

static void render(void) {
    uint32_t *p = s_panel;
    ui_fill_rect(p, 0, 0, UI_PANEL_W, UI_PANEL_H, COL(20, 16, 14));
    ui_fill_rect(p, 0, 0, UI_PANEL_W, 3, COL(150, 30, 24));
    ui_fill_rect(p, 0, UI_PANEL_H - 3, UI_PANEL_W, 3, COL(150, 30, 24));
    ui_draw_text(p, 28, 40, 26, COL(235, 225, 205), L("Configurações", "Settings", "Configuración"), UI_PANEL_W - 28);
    /* tabs */
    int x = 28;
    for (int t = 0; t < TAB_COUNT; t++) {
        const int sel = t == s_tab;
        const int start = x;
        const int end = ui_draw_text(p, x + 10, 80, 20, sel ? COL(250, 245, 235) : COL(170, 160, 145), tab_name(t), UI_PANEL_W - 20);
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
                 L("\xe2\x86\x91\xe2\x86\x93 escolher    \xe2\x86\x90\xe2\x86\x92 / A mudar    L / R abas    + ou B fechar e salvar",
                   "\xe2\x86\x91\xe2\x86\x93 choose    \xe2\x86\x90\xe2\x86\x92 / A change    L / R tabs    + or B close and save",
                   "\xe2\x86\x91\xe2\x86\x93 elegir    \xe2\x86\x90\xe2\x86\x92 / A cambiar    L / R pestañas    + o B cerrar y guardar"),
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
    case IT_CLOCK_MODE:
        g_settings.clock_mode = g_settings.clock_mode == GOW3_CLOCK_SYSTEM ? GOW3_CLOCK_PROJECT : GOW3_CLOCK_SYSTEM;
        apply_clocks();
        snprintf(s_status, sizeof(s_status), "%s",
                 g_settings.clock_mode == GOW3_CLOCK_SYSTEM
                     ? L("Clocks com o sistema (Horizon OC, sys-clk ou o console)", "Clocks left to the system (Horizon OC, sys-clk or the console)",
                         "Relojes en manos del sistema (Horizon OC, sys-clk o la consola)")
                     : L("Clocks do projeto: 1785 / 768 / 1600 MHz", "Project clocks: 1785 / 768 / 1600 MHz", "Relojes del proyecto: 1785 / 768 / 1600 MHz"));
        break;
    case IT_CPU: case IT_GPU: case IT_MEM: return; /* shown only */
    case IT_LANGUAGE:
        g_settings.language = (g_settings.language + (dir < 0 ? GOW3_LANG_COUNT - 1 : 1)) % GOW3_LANG_COUNT;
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
    case IT_VIBRATION:
        g_settings.vibration = !g_settings.vibration;
        if (!g_settings.vibration) hle_pad_vibration_stop(); /* a rumble going on now stops at once */
        break;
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
        if (n > 0)
            snprintf(s_status, sizeof(s_status), L("Gravado: diagnostico/%s (%d quadros)", "Saved: diagnostico/%s (%d frames)",
                                                   "Guardado: diagnostico/%s (%d cuadros)"), strrchr(name, '/') + 1, n);
        else
            snprintf(s_status, sizeof(s_status), "%s", n ? L("Não foi possível gravar a câmera", "Could not save the camera", "No se pudo guardar la cámara")
                                                         : L("Câmera: nada gravado ainda", "Camera: nothing recorded yet", "Cámara: nada grabado todavía"));
        log_text(s_status);
        return;
    }
    case IT_RESET_ALL: {
        if (!action) return;
        const int language = g_settings.language; /* a reset should not change the language under the player */
        gow3_settings_defaults(&g_settings);
        g_settings.language = language;
        apply_all();
        snprintf(s_status, sizeof(s_status), "%s", L("Tudo ao padrão (a resolução vale ao reiniciar)", "Everything at default (the resolution applies after a restart)",
                                                     "Todo por defecto (la resolución se aplica al reiniciar)"));
        break;
    }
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
    if (!press) {
        /* the Clock tab shows the rates in use: drawn again every second (a clock manager such as sys-clk applies a
         * change at its own next tick, after the press that asked for it) */
        if (s_tab == TAB_CLOCK && now - s_clock_draw_ns >= 1000000000ull) {
            s_clock_draw_ns = now;
            mutexLock(&s_lock);
            render();
            mutexUnlock(&s_lock);
        }
        return;
    }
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
