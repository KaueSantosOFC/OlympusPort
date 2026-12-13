/* On-screen list for the system dialogs (save list of sceSaveDataDialog: "Save game",
 * "Load game", "Delete save"): the PS4 draws its own system window; here the list is drawn on
 * the CPU with the console's shared font (FreeType) into a panel that the renderer blits over
 * the frame (gow3_render_dk.cpp DrawChoiceOverlay). While it is open the game reads a neutral
 * controller (the PS4 gives the system window the input).
 *
 * Controls (by position, like the game): bottom button (B, Cross) chooses, right button (A,
 * Circle) goes back, Up/Down or the left stick move.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "../include/ui_choice.h"
#include "../include/gow3_settings.h"

#define L(pt, en, es) gow3_tr(pt, en, es)

extern FILE *g_gow3_log_file;
void hle_pad_ui_focus(int on);
uint64_t hle_pad_ui_take(uint64_t *held);

#define MAX_ITEMS 40
#define ITEM_TEXT 200
#define VISIBLE 4

static Mutex s_lock;
static struct {
    int active, count, focus, top;
    char title[64];
    char items[MAX_ITEMS][ITEM_TEXT];
    uint64_t open_ns, repeat_ns;
    int repeat_dir;
} s_ui;
static uint32_t s_panel[UI_PANEL_W * UI_PANEL_H];
static uint32_t s_version;

static void log_line(const char *fmt, const char *a, int b) {
    if (!g_gow3_log_file) return;
    fprintf(g_gow3_log_file, fmt, a, b);
    fflush(g_gow3_log_file);
}

/* ---- font ---- */
static FT_Library s_ft;
static FT_Face s_face;
static int s_font_state; /* 0 not tried, 1 ready, -1 failed */

static int font_ready(void) {
    if (s_font_state) return s_font_state > 0;
    s_font_state = -1;
    if (R_FAILED(plInitialize(PlServiceType_User))) return 0;
    PlFontData font;
    if (R_FAILED(plGetSharedFontByType(&font, PlSharedFontType_Standard))) return 0;
    if (FT_Init_FreeType(&s_ft)) return 0;
    if (FT_New_Memory_Face(s_ft, (const FT_Byte *)font.address, font.size, 0, &s_face)) return 0;
    s_font_state = 1;
    return 1;
}

static uint32_t next_utf8(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t c = *s++;
    int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : 3;
    if (extra) c &= 0x3F >> extra;
    for (int i = 0; i < extra && (*s & 0xC0) == 0x80; i++) c = (c << 6) | (*s++ & 0x3F);
    *p = (const char *)s;
    return c;
}

/* the face is shared with the settings menu (ui_settings.c, the pad thread): one drawer at a time */
static Mutex s_font_lock;

/* One line of text at (x, baseline y) in `rgb` on a UI_PANEL_W x UI_PANEL_H panel, clipped to max_x; returns the end x */
static int draw_text(uint32_t *panel, int x, int y, int px, uint32_t rgb, const char *text, int max_x) {
    if (s_font_state <= 0) return x;
    mutexLock(&s_font_lock);
    FT_Set_Pixel_Sizes(s_face, 0, px);
    const char *p = text;
    while (*p && *p != '\n') {
        const uint32_t c = next_utf8(&p);
        if (FT_Load_Char(s_face, c, FT_LOAD_RENDER)) continue;
        const FT_GlyphSlot g = s_face->glyph;
        if (x + (int)(g->advance.x >> 6) > max_x) break;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            const int py = y - g->bitmap_top + r;
            if (py < 0 || py >= UI_PANEL_H) continue;
            for (int col = 0; col < (int)g->bitmap.width; col++) {
                const int ppx = x + g->bitmap_left + col;
                if (ppx < 0 || ppx >= UI_PANEL_W) continue;
                const uint32_t a = g->bitmap.buffer[r * g->bitmap.pitch + col];
                if (!a) continue;
                uint32_t *d = &panel[py * UI_PANEL_W + ppx];
                uint32_t out = 0xff000000u;
                for (int ch = 0; ch < 24; ch += 8) {
                    const uint32_t dst = (*d >> ch) & 255, src = (rgb >> ch) & 255;
                    out |= ((src * a + dst * (255 - a)) / 255) << ch;
                }
                *d = out;
            }
        }
        x += g->advance.x >> 6;
    }
    mutexUnlock(&s_font_lock);
    return x;
}

static void fill_rect(uint32_t *panel, int x, int y, int w, int h, uint32_t abgr) {
    for (int r = y; r < y + h && r < UI_PANEL_H; r++)
        for (int c = x; c < x + w && c < UI_PANEL_W; c++)
            if (r >= 0 && c >= 0) panel[r * UI_PANEL_W + c] = abgr;
}

/* for the settings menu (ui_settings.c) */
int ui_font_ready(void) {
    mutexLock(&s_font_lock);
    const int ok = font_ready();
    mutexUnlock(&s_font_lock);
    return ok;
}
int ui_draw_text(uint32_t *panel, int x, int y, int px, uint32_t rgb, const char *text, int max_x) {
    return draw_text(panel, x, y, px, rgb, text, max_x);
}
void ui_fill_rect(uint32_t *panel, int x, int y, int w, int h, uint32_t abgr) { fill_rect(panel, x, y, w, h, abgr); }

/* RGBA8 in memory: 0xAABBGGRR */
#define COL(r, g, b) (0xff000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

static void render_panel(void) {
    fill_rect(s_panel, 0, 0, UI_PANEL_W, UI_PANEL_H, COL(20, 16, 14));
    fill_rect(s_panel, 0, 0, UI_PANEL_W, 3, COL(150, 30, 24));
    fill_rect(s_panel, 0, UI_PANEL_H - 3, UI_PANEL_W, 3, COL(150, 30, 24));
    draw_text(s_panel, 28, 44, 28, COL(235, 225, 205), s_ui.title, UI_PANEL_W - 28);
    fill_rect(s_panel, 28, 58, UI_PANEL_W - 56, 1, COL(90, 70, 60));
    const int item_h = 84, list_y = 70;
    for (int i = s_ui.top; i < s_ui.count && i < s_ui.top + VISIBLE; i++) {
        const int y = list_y + (i - s_ui.top) * item_h;
        const int sel = i == s_ui.focus;
        if (sel) {
            fill_rect(s_panel, 20, y + 2, UI_PANEL_W - 40, item_h - 4, COL(110, 26, 20));
            fill_rect(s_panel, 20, y + 2, 6, item_h - 4, COL(230, 180, 90));
        }
        /* label lines: title, subtitle, date */
        const char *line = s_ui.items[i];
        int ly = y + 30, n = 0;
        while (line && n < 3) {
            draw_text(s_panel, 44, ly, n ? 18 : 22, n ? COL(190, 180, 165) : COL(250, 245, 235), line, UI_PANEL_W - 40);
            line = strchr(line, '\n');
            if (line) line++;
            ly += n ? 22 : 26;
            n++;
        }
    }
    if (s_ui.top > 0) draw_text(s_panel, UI_PANEL_W - 60, 44, 22, COL(230, 180, 90), "\xe2\x96\xb2", UI_PANEL_W);
    if (s_ui.top + VISIBLE < s_ui.count) draw_text(s_panel, UI_PANEL_W - 60, UI_PANEL_H - 18, 22, COL(230, 180, 90), "\xe2\x96\xbc", UI_PANEL_W);
    char footer[96];
    snprintf(footer, sizeof(footer), L("B: confirmar     A: voltar     %d/%d", "B: confirm     A: back     %d/%d", "B: confirmar     A: volver     %d/%d"),
             s_ui.focus + 1, s_ui.count);
    draw_text(s_panel, 28, UI_PANEL_H - 18, 18, COL(200, 190, 175), footer, UI_PANEL_W - 70);
    s_version++;
}

/* the game names its lists in English: shown in the launcher and menu language (2026-12-13) */
static const char *translate(const char *s) {
    if (!strcmp(s, "Save game")) return L("Salvar jogo", "Save game", "Guardar partida");
    if (!strcmp(s, "Load game")) return L("Carregar jogo", "Load game", "Cargar partida");
    if (!strcmp(s, "Delete save")) return L("Apagar jogo salvo", "Delete save", "Borrar partida guardada");
    if (!strcmp(s, "New save")) return L("Novo jogo salvo", "New save", "Nueva partida guardada");
    return s;
}

int gow3gpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus) {
    (void)images;
    if (count <= 0) return 0;
    if (!ui_font_ready()) {
        log_line("[UI] fonte do sistema indisponivel: lista '%s' (%d itens) cancelada\n", title, count);
        return 0;
    }
    mutexLock(&s_lock);
    memset(&s_ui, 0, sizeof(s_ui));
    snprintf(s_ui.title, sizeof(s_ui.title), "%s", translate(title));
    s_ui.count = count < MAX_ITEMS ? count : MAX_ITEMS;
    for (int i = 0; i < s_ui.count; i++) snprintf(s_ui.items[i], ITEM_TEXT, "%s", translate(items[i] ? items[i] : ""));
    s_ui.focus = focus >= 0 && focus < s_ui.count ? focus : 0;
    s_ui.top = s_ui.focus >= VISIBLE ? s_ui.focus - VISIBLE + 1 : 0;
    s_ui.open_ns = armTicksToNs(armGetSystemTick());
    hle_pad_ui_take(NULL); /* presses before the list opened do not count */
    hle_pad_ui_focus(1);
    render_panel();
    s_ui.active = 1;
    mutexUnlock(&s_lock);
    log_line("[UI] lista '%s' aberta com %d itens\n", title, count);
    return 1;
}

/* -1 still choosing, -2 cancelled, otherwise the chosen index */
int gow3gpu_choice_poll(void) {
    mutexLock(&s_lock);
    if (!s_ui.active) { mutexUnlock(&s_lock); return -2; }
    uint64_t held;
    const uint64_t down = hle_pad_ui_take(&held);
    const uint64_t now = armTicksToNs(armGetSystemTick());
    int result = -1, move = 0;
    const uint64_t up_bits = HidNpadButton_Up | HidNpadButton_StickLUp, down_bits = HidNpadButton_Down | HidNpadButton_StickLDown;
    if (down & up_bits) move = -1;
    else if (down & down_bits) move = 1;
    /* held: repeats after 0.4 s, every 0.12 s */
    const int dir = held & up_bits ? -1 : held & down_bits ? 1 : 0;
    if (move) { s_ui.repeat_dir = move; s_ui.repeat_ns = now + 400000000ull; }
    else if (dir && dir == s_ui.repeat_dir && now >= s_ui.repeat_ns) { move = dir; s_ui.repeat_ns = now + 120000000ull; }
    else if (!dir) s_ui.repeat_dir = 0;
    if (move) {
        s_ui.focus = (s_ui.focus + move + s_ui.count) % s_ui.count;
        if (s_ui.focus < s_ui.top) s_ui.top = s_ui.focus;
        if (s_ui.focus >= s_ui.top + VISIBLE) s_ui.top = s_ui.focus - VISIBLE + 1;
        render_panel();
    }
    /* a short delay so a press that opened the list is not taken as the choice */
    if (now - s_ui.open_ns > 250000000ull) {
        if (down & HidNpadButton_B) result = s_ui.focus;
        else if (down & HidNpadButton_A) result = -2;
    }
    if (result != -1) {
        s_ui.active = 0;
        hle_pad_ui_focus(0);
    }
    mutexUnlock(&s_lock);
    if (result != -1) log_line("[UI] lista fechada: %s %d\n", result < 0 ? "voltar" : "escolha", result);
    return result;
}

int ui_choice_is_open(void) { return s_ui.active; }

const uint32_t *ui_choice_panel_lock(uint32_t *version) {
    mutexLock(&s_lock);
    if (!s_ui.active) { mutexUnlock(&s_lock); return NULL; }
    *version = s_version;
    return s_panel;
}

void ui_choice_panel_unlock(void) { mutexUnlock(&s_lock); }

/* ---- the notice (A304) ---- */
static Mutex s_notice_lock;
static uint32_t s_notice[UI_PANEL_W * UI_NOTICE_H];
static uint32_t s_notice_version;
static uint64_t s_notice_until; /* system tick */

void ui_notice_show(const char *title, const char *text, int seconds) {
    if (!ui_font_ready()) return;
    mutexLock(&s_notice_lock);
    fill_rect(s_notice, 0, 0, UI_PANEL_W, UI_NOTICE_H, COL(20, 16, 14));
    fill_rect(s_notice, 0, 0, UI_PANEL_W, 3, COL(150, 30, 24));
    fill_rect(s_notice, 0, UI_NOTICE_H - 3, UI_PANEL_W, 3, COL(150, 30, 24));
    draw_text(s_notice, 28, 40, 26, COL(235, 225, 205), title, UI_PANEL_W - 28);
    const char *line = text;
    for (int n = 0, y = 76; line && n < 3; n++, y += 26) {
        draw_text(s_notice, 28, y, 20, COL(200, 190, 175), line, UI_PANEL_W - 28);
        line = strchr(line, '\n');
        if (line) line++;
    }
    s_notice_version++;
    s_notice_until = armGetSystemTick() + armNsToTicks((uint64_t)seconds * 1000000000ULL);
    mutexUnlock(&s_notice_lock);
    log_line("[UI] aviso: %s (%d s)\n", title, seconds);
}

const uint32_t *ui_notice_panel_lock(uint32_t *version) {
    if (!s_notice_until || armGetSystemTick() > s_notice_until) return NULL;
    mutexLock(&s_notice_lock);
    *version = s_notice_version;
    return s_notice;
}

void ui_notice_panel_unlock(void) { mutexUnlock(&s_notice_lock); }
