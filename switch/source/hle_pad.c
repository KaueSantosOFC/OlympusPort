/* libScePad on the Switch controllers (contracts of the PC runtime's src/runtime_pad.c).
 *
 * One pad for user 1. Buttons are mapped by position: the bottom face button is Cross, the
 * right one Circle, left Square, top Triangle; ZL/ZR are L2/R2, Plus is Options and Minus is the
 * touchpad click on the pad's right half (the game's pause menu).
 */
#include <string.h>
#include "four_core.h"
#include <switch.h>
#include "../include/x64ctx.h"
#include "../include/hle.h"
#include "../include/gpu.h"
#include "../include/gow3_settings.h"

#define ERR_INVALID_ARG 0x80920001u
#define ERR_INVALID_HANDLE 0x80920003u
#define ERR_ALREADY_OPENED 0x80920004u
#define ERR_NOT_INITIALIZED 0x80920005u
#define PAD_HANDLE 1

enum {
    BTN_L3 = 0x2, BTN_R3 = 0x4, BTN_OPTIONS = 0x8, BTN_UP = 0x10, BTN_RIGHT = 0x20, BTN_DOWN = 0x40,
    BTN_LEFT = 0x80, BTN_L2 = 0x100, BTN_R2 = 0x200, BTN_L1 = 0x400, BTN_R1 = 0x800,
    BTN_TRIANGLE = 0x1000, BTN_CIRCLE = 0x2000, BTN_CROSS = 0x4000, BTN_SQUARE = 0x8000,
    BTN_TOUCHPAD = 0x100000,
};

typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    PadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} PadData;
typedef struct {
    float pixel_density; uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} ControllerInfo;
_Static_assert(sizeof(PadData) == 120, "OrbisPadData layout");
_Static_assert(__builtin_offsetof(PadData, timestamp) == 80, "OrbisPadData timestamp offset");
_Static_assert(sizeof(ControllerInfo) == 28, "OrbisPadControllerInformation layout");

static int s_initialized, s_opened;
static PadState s_pad;
static HidVibrationDeviceHandle s_vib[2];
static int s_vib_ready;

static const struct { uint64_t nx; uint32_t ps; } s_map[] = {
    {HidNpadButton_B, BTN_CROSS}, {HidNpadButton_A, BTN_CIRCLE},
    {HidNpadButton_Y, BTN_SQUARE}, {HidNpadButton_X, BTN_TRIANGLE},
    {HidNpadButton_L, BTN_L1}, {HidNpadButton_R, BTN_R1},
    {HidNpadButton_ZL, BTN_L2}, {HidNpadButton_ZR, BTN_R2},
    {HidNpadButton_StickL, BTN_L3}, {HidNpadButton_StickR, BTN_R3},
    {HidNpadButton_Plus, BTN_OPTIONS}, {HidNpadButton_Minus, BTN_TOUCHPAD},
    {HidNpadButton_Up, BTN_UP}, {HidNpadButton_Down, BTN_DOWN},
    {HidNpadButton_Left, BTN_LEFT}, {HidNpadButton_Right, BTN_RIGHT},
};

/* Stick -32768..32767 (up positive) to the PS4 0..255 (down positive) */
static uint8_t axis_x(int32_t v) { return (uint8_t)((v + 32768) >> 8); }
static uint8_t axis_y(int32_t v) { return (uint8_t)((32767 - v) >> 8); }

/* The controller is polled every 4 ms by its own thread. The game reads it once a frame: at
 * 10 fps a quick tap (pressed and released between two reads) was never seen, and the "press
 * Circle repeatedly" sequences could not be passed (log 150). Like the PS4, scePadRead returns
 * the states since the last read; scePadReadState (and a one-sample read) shows a button
 * tapped since the last read as held for that read. */
typedef struct { uint64_t held; HidAnalogStickState l, r; uint64_t us; } Snap;
#define HISTORY 64
static Snap s_history[HISTORY];
static uint32_t s_history_head, s_history_read; /* monotonic; entries head-HISTORY.. are valid */
static Snap s_now;
static uint64_t s_tapped; /* switch buttons held at some poll since the last read */
/* presses not yet shown to the game as their own press (rising edges since the last read, per
 * switch button bit) and what the last read reported: a read after a press shows the button
 * held, and when it was already shown held and another press came, released first, so every
 * press is an edge the game counts (log 151: Circle mashing still failed with the latch alone) */
static uint8_t s_presses[64];
static uint64_t s_reported;
static Mutex s_poll_lock;
static Thread s_poll_thread;
/* an on-screen list of the port (ui_choice.c) has the input: the game reads a neutral pad */
static volatile int s_ui_focus;
static uint64_t s_ui_pressed; /* rising edges since the list last read them */

/* The settings menu opens with + and - together (A215; ui_settings.c). Either one pressed alone is kept from the game
 * for a moment (PM_WAIT_NS): when the other comes meanwhile it is the menu's and the game sees neither (+ alone opens
 * the game's pause menu); otherwise the press goes on to the game, late by that moment. */
#define PM_BITS (HidNpadButton_Plus | HidNpadButton_Minus)
#define PM_WAIT_NS 150000000ull
static volatile uint64_t s_pm_held_back; /* hidden from the game until the deadline */
static uint64_t s_skip_pressed;          /* B presses for the cutscene skip (hle_file.c, A223) */
static uint64_t s_pm_pending;            /* their presses, to count then */
static uint64_t s_pm_deadline_ns;

static int bit_index(uint64_t bit) { return __builtin_ctzll(bit); }

static void poll_once(void) {
    padUpdate(&s_pad);
    Snap n = {padGetButtons(&s_pad), padGetStickPos(&s_pad, 0), padGetStickPos(&s_pad, 1), armTicksToNs(armGetSystemTick()) / 1000};
    mutexLock(&s_poll_lock);
    const uint64_t rising = n.held & ~s_now.held;
    const uint64_t now_ns = n.us * 1000ull;
    uint64_t counted = rising;
    if (!s_ui_focus && !ui_settings_active()) {
        const uint64_t pm_rise = rising & PM_BITS;
        if (pm_rise && (n.held & PM_BITS) == PM_BITS) {
            /* the menu's combo: neither press reaches the game */
            counted &= ~PM_BITS;
            s_pm_pending = 0;
            s_pm_held_back = 0;
            ui_settings_request();
        } else if (pm_rise) {
            counted &= ~pm_rise;
            s_pm_pending |= pm_rise;
            s_pm_held_back |= pm_rise;
            s_pm_deadline_ns = now_ns + PM_WAIT_NS;
        }
    }
    if (s_pm_held_back && now_ns >= s_pm_deadline_ns) {
        /* no combo: the game gets the press it was kept from */
        for (uint64_t bits = s_pm_pending; bits; bits &= bits - 1) {
            const int b = bit_index(bits & -bits);
            if (s_presses[b] < 8) s_presses[b]++;
        }
        s_pm_pending = 0;
        s_pm_held_back = 0;
    }
    for (int b = 0; counted >> b; b++)
        if ((counted >> b & 1) && s_presses[b] < 8) s_presses[b]++;
    if (!s_ui_focus) s_skip_pressed |= rising & HidNpadButton_B;
    if (n.held != s_now.held) {
        s_history[s_history_head++ % HISTORY] = n;
        if (s_history_head - s_history_read > HISTORY) s_history_read = s_history_head - HISTORY;
    }
    s_tapped |= n.held;
    s_ui_pressed |= rising;
    s_now = n;
    mutexUnlock(&s_poll_lock);
}

/* B pressed since the last call (the cutscene skip, A223: taken at every flip, so an old press never skips a video) */
int hle_pad_take_skip(void) {
    mutexLock(&s_poll_lock);
    const int pressed = s_skip_pressed != 0;
    s_skip_pressed = 0;
    mutexUnlock(&s_poll_lock);
    return pressed;
}

/* the sticks and buttons as last polled (camera_diag.c records them every frame) */
void hle_pad_sticks(int32_t out[4], uint64_t *held) {
    mutexLock(&s_poll_lock);
    out[0] = s_now.l.x, out[1] = s_now.l.y, out[2] = s_now.r.x, out[3] = s_now.r.y;
    *held = s_now.held;
    mutexUnlock(&s_poll_lock);
}

/* presses since the last call (switch bits), and what is held now */
uint64_t hle_pad_ui_take(uint64_t *held) {
    mutexLock(&s_poll_lock);
    const uint64_t pressed = s_ui_pressed;
    s_ui_pressed = 0;
    if (held) *held = s_now.held;
    mutexUnlock(&s_poll_lock);
    return pressed;
}

/* on: the game sees nothing pressed. off: the presses made on the list are forgotten (the
 * choosing press is not replayed to the game); a button still held is not a new press */
void hle_pad_ui_focus(int on) {
    mutexLock(&s_poll_lock);
    s_ui_focus = on;
    if (!on) {
        memset(s_presses, 0, sizeof(s_presses));
        s_reported = s_now.held;
        s_tapped = s_now.held;
        s_history_read = s_history_head;
    }
    mutexUnlock(&s_poll_lock);
}

static void poll_main(void *arg) {
    (void)arg;
    for (;;) {
        poll_once();
        ui_settings_tick();
        svcSleepThread(4000000);
    }
}

static void fill(PadData *d, const Snap *snap, uint64_t extra) {
    memset(d, 0, sizeof(*d));
    d->left_x = d->left_y = d->right_x = d->right_y = 128;
    d->orientation[3] = 1.0f;
    d->connected = 1;
    d->connected_count = 1;
    d->timestamp = snap->us;
    const uint64_t held = s_ui_focus ? 0 : (snap->held | extra) & ~s_pm_held_back;
    for (size_t i = 0; i < sizeof(s_map) / sizeof(s_map[0]); i++)
        if (held & s_map[i].nx) d->buttons |= s_map[i].ps;
    /* The touchpad click comes with a finger on the pad's right half (2026-12-14): the game opens its pause menu
     * (options, load, quit) on a click there and its photo mode on the left half, by the touch's position, so the bit
     * alone (no finger) opened nothing. It acts on the release with the finger still on the pad: the touch lifts 50 ms
     * after the button, as a finger does (GOW3rehooked's controller.h m_touch_linger; its Back key is the same right
     * half touch, x 0.75, y 0.5). */
    {
        static uint8_t touch_id;
        static int touching;
        static uint64_t touch_until_ns;
        const uint64_t t_ns = armTicksToNs(armGetSystemTick());
        if (d->buttons & BTN_TOUCHPAD) {
            if (!touching) touch_id = (uint8_t)((touch_id + 1) & 0x7f); /* a new finger */
            touching = 1;
            touch_until_ns = t_ns + 50000000ull;
        } else if (touching && t_ns >= touch_until_ns) {
            touching = 0;
        }
        if (touching) {
            d->touch_count = 1;
            d->touches[0].x = 1440; /* of 1920 (pad_info) */
            d->touches[0].y = 471;  /* of 943 */
            d->touches[0].id = touch_id;
        }
    }
    const HidAnalogStickState none = {0, 0};
    const HidAnalogStickState l = s_ui_focus ? none : snap->l, r = s_ui_focus ? none : snap->r;
    d->left_x = axis_x(l.x); d->left_y = axis_y(l.y);
    d->right_x = axis_x(r.x); d->right_y = axis_y(r.y);
    /* sdmc:/switch/gow3/auto_press (debug, for the emulator): after 60 s, presses Options and
     * Cross in turn every 3 s for 0.3 s */
    static int auto_press = -1;
    static uint64_t start_ns;
    if (auto_press < 0) {
        FILE *f = fopen("sdmc:/switch/gow3/auto_press", "r");
        auto_press = f != NULL;
        if (f) fclose(f);
        start_ns = armTicksToNs(armGetSystemTick());
    }
    if (auto_press) {
        const uint64_t ms = (armTicksToNs(armGetSystemTick()) - start_ns) / 1000000;
        if (ms > 60000 && ms % 3000 < 300) d->buttons |= (ms / 3000) % 2 ? BTN_CROSS : BTN_OPTIONS;
    }
    /* the debug combos below only with sdmc:/switch/gow3/debug_combos (A220: a tester pressing L3+R3 got the GPU A/B's
     * white or empty frames) */
    static int debug_combos = -1;
    if (debug_combos < 0) {
        FILE *f = fopen("sdmc:/switch/gow3/debug_combos", "r");
        debug_combos = f != NULL;
        if (f) fclose(f);
    }
    /* L+R+ZL+ZR held: the next frame captured (render targets and draws, gpu_capture) */
    static bool capture_held;
    const uint64_t combo = HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR;
    const bool capture = debug_combos && (held & combo) == combo;
    if (capture && !capture_held) {
        gpu_capture();
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[PAD] L+R+ZL+ZR: captura do proximo frame\n"); gow3_log_flush(); }
    }
    capture_held = capture;
    /* L3+R3: the next mode of the GPU A/B (gow3_dk_ab_cycle) */
    static bool ab_held;
    const uint64_t ab_combo = HidNpadButton_StickL | HidNpadButton_StickR;
    const bool ab = debug_combos && (held & ab_combo) == ab_combo;
    if (ab && !ab_held) {
        gpu_ab_cycle();
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[PAD] L3+R3: proximo modo do A/B da GPU\n"); gow3_log_flush(); }
    }
    ab_held = ab;
    if (d->buttons & BTN_L2) d->l2 = 255;
    if (d->buttons & BTN_R2) d->r2 = 255;
    /* button changes go to the log (shows whether input reaches the game): the first 40, then
     * at most one every 5 s so a long session still shows input late in the game */
    static uint32_t last, reports;
    static uint64_t last_report_ns;
    const uint64_t now_ns = armTicksToNs(armGetSystemTick());
    if (d->buttons != last && g_gow3_log_file && (reports < 40 || now_ns - last_report_ns > 5000000000ull)) {
        reports++;
        last_report_ns = now_ns;
        fprintf(g_gow3_log_file, "[PAD] botoes 0x%08x (switch 0x%llx), leitura pelo jogo\n", d->buttons,
                (unsigned long long)held);
        gow3_log_flush();
    }
    last = d->buttons;
}

/* The current state, every press since the last read shown as its own edge */
static void sample(PadData *d) {
    mutexLock(&s_poll_lock);
    Snap now = s_now;
    uint64_t shown = 0;
    for (int b = 0; b < 64; b++) {
        const uint64_t bit = 1ull << b;
        int held = (now.held & bit) != 0;
        if (s_reported & bit) {
            if (s_presses[b]) held = 0;      /* another press waits: a release first */
        } else if (s_presses[b]) {
            held = 1;                        /* a press since the last read: shown held */
            s_presses[b]--;
        }
        if (held) shown |= bit;
    }
    s_reported = shown;
    s_tapped = now.held;
    s_history_read = s_history_head;
    mutexUnlock(&s_poll_lock);
    now.held = shown;
    fill(d, &now, 0);
}

/* which read the game uses (logged once per kind and count) */
static void log_api(const char *what, int count) {
    static int seen[3][65];
    const int k = what[0] == 'S' ? 0 : what[0] == 'R' ? 1 : 2;
    if (count < 0 || count > 64 || seen[k][count] || !g_gow3_log_file) return;
    seen[k][count] = 1;
    fprintf(g_gow3_log_file, "[PAD] o jogo usa %s (amostras pedidas: %d)\n", what, count);
    gow3_log_flush();
}

static uint64_t pad_init(X64Ctx *ctx) {
    (void)ctx;
    if (!s_initialized) {
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&s_pad);
        mutexInit(&s_poll_lock);
        poll_once();
        /* 128 KiB: the settings menu runs here too (A217: FreeType's rasterizer overflowed the 16 KiB stack it had) */
        if (R_SUCCEEDED(threadCreate(&s_poll_thread, poll_main, NULL, NULL, 0x20000, 0x2B, four_core_background(-2))))
            threadStart(&s_poll_thread);
        s_initialized = 1;
    }
    return 0;
}

static uint64_t pad_open(X64Ctx *ctx) {
    int32_t user = (int32_t)ctx->rdi, type = (int32_t)ctx->rsi, index = (int32_t)ctx->rdx;
    if (!s_initialized) return ERR_NOT_INITIALIZED;
    if (user != 1 || (type != 0 && type != 2) || index) return ERR_INVALID_ARG;
    if (s_opened) return ERR_ALREADY_OPENED;
    s_opened = 1;
    if (R_SUCCEEDED(hidInitializeVibrationDevices(s_vib, 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld)))
        s_vib_ready = 1;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[PAD] controle aberto para o usuario 1\n");
        gow3_log_flush();
    }
    return PAD_HANDLE;
}

static int valid(X64Ctx *ctx) { return (int32_t)ctx->rdi == PAD_HANDLE && s_opened; }

static uint64_t pad_close(X64Ctx *ctx) {
    if (!valid(ctx)) return ERR_INVALID_HANDLE;
    s_opened = 0;
    return 0;
}

static uint64_t pad_read_state(X64Ctx *ctx) {
    if (!valid(ctx)) return ERR_INVALID_HANDLE;
    if (!ctx->rsi) return ERR_INVALID_ARG;
    log_api("ScePadReadState", 1);
    /* reads per second (the presses the game can count are at most half of them) */
    static uint64_t window_ns, reads;
    const uint64_t now_ns = armTicksToNs(armGetSystemTick());
    reads++;
    if (!window_ns) window_ns = now_ns;
    if (now_ns - window_ns >= 20000000000ull) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[PAD] %.1f leituras por segundo\n", reads * 1e9 / (double)(now_ns - window_ns));
            gow3_log_flush();
        }
        window_ns = now_ns;
        reads = 0;
    }
    sample((PadData*)(uintptr_t)ctx->rsi);
    return 0;
}

/* Buffered read: one sample per call */
static uint64_t pad_read(X64Ctx *ctx) {
    if (!valid(ctx)) return ERR_INVALID_HANDLE;
    int32_t count = (int32_t)ctx->rdx;
    if (!ctx->rsi || count < 1 || count > 64) return ERR_INVALID_ARG;
    PadData *out = (PadData*)(uintptr_t)ctx->rsi;
    log_api("Read (scePadRead)", count);
    if (count == 1) { /* one sample: the latched state */
        sample(out);
        return 1;
    }
    /* the states since the last read, oldest first; at least the current one */
    Snap snaps[64];
    int n = 0;
    mutexLock(&s_poll_lock);
    uint32_t from = s_history_read;
    if (s_history_head - from > (uint32_t)count) from = s_history_head - (uint32_t)count;
    for (uint32_t i = from; i != s_history_head; i++) snaps[n++] = s_history[i % HISTORY];
    if (!n) snaps[n++] = s_now;
    s_history_read = s_history_head;
    s_tapped = s_now.held;
    s_reported = s_now.held;
    memset(s_presses, 0, sizeof(s_presses));
    mutexUnlock(&s_poll_lock);
    for (int i = 0; i < n; i++) fill(&out[i], &snaps[i], 0);
    return (uint64_t)n;
}

static uint64_t pad_info(X64Ctx *ctx) {
    if (!valid(ctx)) return ERR_INVALID_HANDLE;
    ControllerInfo *info = (ControllerInfo*)(uintptr_t)ctx->rsi;
    if (!info) return ERR_INVALID_ARG;
    memset(info, 0, sizeof(*info));
    info->pixel_density = 44.86f; info->resolution_x = 1920; info->resolution_y = 943;
    info->dead_zone_left = info->dead_zone_right = 2;
    info->connected = 1; info->connected_count = 1;
    return 0;
}

/* A332 (issue #6): the menu's "Vibration" off: the motors stopped now, and the game's requests dropped from then on */
void hle_pad_vibration_stop(void) {
    if (!s_vib_ready) return;
    HidVibrationValue v[2];
    for (int i = 0; i < 2; i++) v[i].amp_low = 0.f, v[i].freq_low = 160.f, v[i].amp_high = 0.f, v[i].freq_high = 320.f;
    hidSendVibrationValues(s_vib, v, 2);
}

/* OrbisPadVibrationParam: large motor, small motor (0..255) */
static uint64_t pad_vibration(X64Ctx *ctx) {
    if (!valid(ctx)) return ERR_INVALID_HANDLE;
    const uint8_t *p = (const uint8_t*)(uintptr_t)ctx->rsi;
    if (!p) return ERR_INVALID_ARG;
    if (s_vib_ready && g_settings.vibration) {
        HidVibrationValue v[2];
        for (int i = 0; i < 2; i++) {
            v[i].amp_low = p[0] / 255.0f;
            v[i].freq_low = 160.0f;
            v[i].amp_high = p[1] / 255.0f;
            v[i].freq_high = 320.0f;
        }
        hidSendVibrationValues(s_vib, v, 2);
    }
    return 0;
}

static uint64_t pad_ok_handle(X64Ctx *ctx) { return valid(ctx) ? 0 : ERR_INVALID_HANDLE; }

const HleExport g_hle_pad_exports[] = {
    {"hv1luiJrqQM#libScePad", pad_init},
    {"xk0AcarP3V4#libScePad", pad_open},
    {"6ncge5+l5Qs#libScePad", pad_close},
    {"YndgXqQVV7c#libScePad", pad_read_state},
    {"q1cHNfGycLI#libScePad", pad_read},
    {"gjP9-KQzoUk#libScePad", pad_info},
    {"yFVnOdGxvZY#libScePad", pad_vibration},
    {"RR4novUEENY#libScePad", pad_ok_handle}, /* scePadSetLightBar */
    {"DscD1i9HX1w#libScePad", pad_ok_handle}, /* scePadResetLightBar */
};
const uint64_t g_hle_pad_export_count = sizeof(g_hle_pad_exports) / sizeof(g_hle_pad_exports[0]);
