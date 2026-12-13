/* CPU / GPU / memory clocks (log 167).
 *
 * The Switch Lite runs the GPU at 307-460 MHz in handheld mode; the renderer is GPU bound (Hades:
 * 60-117 ms of GPU a frame). Two modes (gow3_nx.ini clock_mode, the menu's Clock tab and the launcher's [-]):
 *   - the project's (default): the game sets cpu_mhz/gpu_mhz/mem_mhz (1785/768/1600; the highest rate the system
 *     allows at or below each one is used);
 *   - manual (2026-12-13, players with Horizon OC could not set their own rates: the game's override put ours back
 *     every 3 s): the game never sets a rate and never talks to a clock manager; it only reads the rates in use to
 *     show them. Switching to it while playing gives back what the game had set (the manager's override released,
 *     or without one the rates read before the game changed them). The older sdmc:/switch/gow3/clock_off file means
 *     manual (settings.c).
 * In the project's mode, a clock manager (Horizon OC's hoc:clk or sys-clk's sysclk:ipc) puts its own rates back on
 * every tick, so when one runs the rates go through its temporary override (command 8, what its
 * overlay does; module 0 CPU, 1 GPU, 2 memory, 0 Hz = no override), released at exit. Without
 * one, clkrst sets them and the watchdog sets them again every few seconds (the system resets
 * them, e.g. on a performance mode change). */
#include <switch.h>
void gow3_log_flush(void); /* x64ctx.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/gow3_settings.h"

extern FILE *g_gow3_log_file;

static int s_state;              /* 0 untried, 1 ready, -1 unavailable */
static bool s_control;           /* the project's mode: the game sets the rates */
static bool s_manager_looked;
static u32 s_initial[3];         /* the rates before the game changed them */
static Mutex s_lock;             /* the watchdog's tick, the menu and the launcher */
static ClkrstSession s_sess[3];  /* CPU, GPU, memory */
static bool s_sess_ok[3];
static u32 s_target[3];          /* Hz chosen from the allowed rates */
/* A251c: the rate the system reports at the last watchdog tick, and the target already reported as held back (sys-clk
 * accepts an override above its own safety cap, 768 MHz for the GPU here, and keeps the cap: the requested rate is
 * no evidence) */
static u32 s_actual[3], s_mismatch[3], s_warned[3];
static u64 s_read_tick; /* nx_clock_get_mhz's last read of the rates; 0 reads again at once */
static Service s_manager;
static bool s_manager_ok, s_override_set[3];
static const char *const k_names[3] = {"CPU", "GPU", "memoria"};
static const PcvModuleId k_modules[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};

static void log_text(const char *text, const char *arg) {
    if (!g_gow3_log_file) return;
    fprintf(g_gow3_log_file, "[CLOCK] %s%s\n", text, arg ? arg : "");
    gow3_log_flush();
}

/* the highest allowed rate at or below `mhz` (the lowest one when none is) */
static u32 pick_rate(int m, u32 mhz) {
    u32 rates[48] = {0};
    s32 count = 0;
    PcvClockRatesListType type = PcvClockRatesListType_Invalid;
    if (R_FAILED(clkrstGetPossibleClockRates(&s_sess[m], rates, 48, &type, &count)) || type != PcvClockRatesListType_Discrete || count <= 0)
        return 0;
    if (count > 48) count = 48;
    u32 pick = rates[0];
    for (s32 i = 0; i < count; i++)
        if (rates[i] / 1000000u <= mhz && rates[i] > pick) pick = rates[i];
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[CLOCK] %s: taxas permitidas (MHz):", k_names[m]);
        for (s32 i = 0; i < count; i++) fprintf(g_gow3_log_file, " %u", (unsigned)(rates[i] / 1000000u));
        fprintf(g_gow3_log_file, "; pedido %u, escolhido %u\n", (unsigned)mhz, (unsigned)(pick / 1000000u));
        gow3_log_flush();
    }
    return pick;
}

static bool manager_override(int m, u32 hz) {
    if (!s_manager_ok) return false;
    struct {
        u32 module;
        u32 hz;
    } args = {(u32)m, hz};
    const Result rc = serviceDispatchIn(&s_manager, 8, args);
    if (R_FAILED(rc)) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[CLOCK] o gerenciador de clock recusou %s a %u MHz (0x%x)\n", k_names[m], (unsigned)(hz / 1000000u), rc);
            gow3_log_flush();
        }
        return false;
    }
    s_override_set[m] = hz != 0;
    return true;
}

static void apply(void) {
    for (int m = 0; m < 3; m++) {
        if (!s_sess_ok[m] || !s_target[m]) continue;
        if (s_manager_ok && manager_override(m, s_target[m])) continue;
        clkrstSetClockRate(&s_sess[m], s_target[m]);
    }
}

static void release(void) {
    for (int m = 0; m < 3; m++)
        if (s_override_set[m]) manager_override(m, 0);
    for (int m = 0; m < 3; m++)
        if (s_sess_ok[m]) clkrstCloseSession(&s_sess[m]);
    if (s_manager_ok) serviceClose(&s_manager);
    clkrstExit();
    s_state = -1;
}

/* Clock managers by the service names in use (sys-clk, Horizon OC and forks; nfsmw-nx's list) */
static const char *const k_manager_names[] = {"sys:clk", "hoc:clk", "hocclk", "sysclk", "clk:sys", "sys:oc"};

/* Whether a service is registered: sm command 65100 (Atmosphere's HasService), which answers at
 * once. smGetService on a service not registered waits until it is (logs 168-170: the watchdog
 * blocked and the save list's IPC to sm waited behind it, a black screen; a lookup on a session of
 * its own found nothing in 1 s with sys-clk 2.0.1+r28 running). */
static bool service_registered(const char *name) {
    const SmServiceName encoded = smEncodeName(name);
    bool has = false;
    if (hosversionAtLeast(12, 0, 0)) {
        TipcService *sm = smGetServiceSessionTipc();
        if (!sm || R_FAILED(tipcDispatchInOut(sm, 65100, encoded, has))) return false;
    } else {
        Service *sm = smGetServiceSession();
        if (!sm || R_FAILED(serviceDispatchInOut(sm, 65100, encoded, has))) return false;
    }
    return has;
}

static void find_manager(void) {
    if (s_manager_looked) return;
    s_manager_looked = true;
    for (size_t i = 0; i < sizeof(k_manager_names) / sizeof(k_manager_names[0]) && !s_manager_ok; i++) {
        if (!service_registered(k_manager_names[i])) continue;
        s_manager_ok = R_SUCCEEDED(smGetService(&s_manager, k_manager_names[i]));
        log_text(s_manager_ok ? "gerenciador de clock encontrado, os clocks vao pelo override dele: " : "gerenciador de clock registrado mas sem sessao: ",
                 k_manager_names[i]);
    }
    if (!s_manager_ok) log_text("nenhum gerenciador de clock registrado (sys:clk, hoc:clk, hocclk, sysclk, clk:sys, sys:oc): clkrst direto", NULL);
}

/* the project's mode: the rates of gow3_nx.ini (the menu's Clock tab), which fall back to cpu_mhz/gpu_mhz/mem_mhz (A215) */
static void take_control(void) {
    find_manager();
    const u32 want[3] = {(u32)g_settings.cpu_mhz, (u32)g_settings.gpu_mhz, (u32)g_settings.mem_mhz};
    for (int m = 0; m < 3; m++) {
        s_target[m] = s_sess_ok[m] ? pick_rate(m, want[m]) : 0;
        s_mismatch[m] = s_warned[m] = 0;
    }
    s_control = true;
    s_read_tick = 0;
    apply();
    log_text("modo padrao do projeto: o jogo define os clocks", NULL);
}

/* manual: what the game set is given back and nothing is set again */
static void let_go(void) {
    for (int m = 0; m < 3; m++)
        if (s_override_set[m]) manager_override(m, 0);
    if (!s_manager_ok)
        for (int m = 0; m < 3; m++)
            if (s_sess_ok[m] && s_initial[m] && s_target[m]) clkrstSetClockRate(&s_sess[m], s_initial[m]);
    for (int m = 0; m < 3; m++) s_target[m] = 0;
    s_control = false;
    s_read_tick = 0;
    log_text("modo manual: o jogo nao mexe nos clocks (valem os do sistema, do Horizon OC ou do sys-clk)", NULL);
}

static void setup(void) {
    s_state = -1;
    if (R_FAILED(clkrstInitialize())) {
        log_text("clkrst indisponivel: clocks do sistema", NULL);
        return;
    }
    for (int m = 0; m < 3; m++) {
        s_sess_ok[m] = R_SUCCEEDED(clkrstOpenSession(&s_sess[m], k_modules[m], 3));
        if (s_sess_ok[m] && R_FAILED(clkrstGetClockRate(&s_sess[m], &s_initial[m]))) s_initial[m] = 0;
    }
    atexit(release);
    s_state = 1;
    if (g_settings.clock_mode == GOW3_CLOCK_SYSTEM) {
        log_text("modo manual: o jogo nao mexe nos clocks (valem os do sistema, do Horizon OC ou do sys-clk)", NULL);
        return;
    }
    take_control();
}

/* the menu's Clock tab and the launcher's [-]: GOW3_CLOCK_PROJECT or GOW3_CLOCK_SYSTEM, from now on */
void nx_clock_set_mode(int mode) {
    mutexLock(&s_lock);
    if (s_state == 0) setup(); /* reads g_settings.clock_mode itself */
    else if (s_state > 0) {
        if (mode == GOW3_CLOCK_SYSTEM && s_control) let_go();
        else if (mode != GOW3_CLOCK_SYSTEM && !s_control) take_control();
    }
    mutexUnlock(&s_lock);
}

/* 1: the clocks are the system's (manual, or clkrst unavailable) */
int nx_clock_is_system(void) { return s_state <= 0 || !s_control; }

/* live_cmd.txt "clock cpu|gpu|mem MHz" (log 205: how much each clock is worth, measured by going
 * below the stock maximum): the nearest allowed rate at or under it, kept from then on */
void nx_clock_set_mhz(int m, unsigned mhz) {
    if (m < 0 || m > 2 || s_state <= 0 || !s_control || !s_sess_ok[m]) return;
    mutexLock(&s_lock);
    const u32 hz = pick_rate(m, mhz);
    if (!hz) {
        mutexUnlock(&s_lock);
        return;
    }
    s_target[m] = hz;
    if (!(s_manager_ok && manager_override(m, hz))) clkrstSetClockRate(&s_sess[m], hz);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[CLOCK] %s em %u MHz (pedido %u)\n", k_names[m], (unsigned)(hz / 1000000u), mhz);
        gow3_log_flush();
    }
    mutexUnlock(&s_lock);
}

/* the rate in use for `m` (0 CPU, 1 GPU, 2 memory) in MHz, in either mode; 0 unknown (no clkrst) */
unsigned nx_clock_get_mhz(int m) {
    if (m < 0 || m > 2 || s_state <= 0 || !s_sess_ok[m]) return 0;
    /* read again at most every half second (A309: with only the watchdog's tick, every 3 s, the menu kept showing the
     * project's rates for a while after the switch to Manual) */
    const u64 tick = armGetSystemTick();
    if (!s_read_tick || tick - s_read_tick > armNsToTicks(500000000ULL)) {
        s_read_tick = tick;
        for (int k = 0; k < 3; k++) {
            u32 now = 0;
            if (s_sess_ok[k] && R_SUCCEEDED(clkrstGetClockRate(&s_sess[k], &now)) && now) s_actual[k] = now;
        }
    }
    u32 hz = s_actual[m];
    if (!hz) hz = s_target[m];
    return (unsigned)(hz / 1000000u);
}

/* From the watchdog (every 3 s): the first call sets up (the log is open by then), later ones set
 * the rates again when no clock manager holds them. Fills `line` with the current rates. */
void nx_clock_tick(char *line, size_t size) {
    if (line && size) line[0] = 0;
    mutexLock(&s_lock);
    if (s_state == 0) setup();
    if (s_state <= 0) {
        mutexUnlock(&s_lock);
        return;
    }
    if (s_control && !s_manager_ok) apply();
    u32 now[3] = {0};
    for (int m = 0; m < 3; m++) {
        if (!s_sess_ok[m] || R_FAILED(clkrstGetClockRate(&s_sess[m], &now[m])) || !now[m]) continue;
        s_actual[m] = now[m];
        /* two ticks in a row (a manager applies an override at its own next tick) */
        const bool differs = s_control && s_target[m] && now[m] / 1000000u != s_target[m] / 1000000u;
        s_mismatch[m] = differs ? s_mismatch[m] + 1 : 0;
        if (s_mismatch[m] >= 2 && s_warned[m] != s_target[m] && g_gow3_log_file) {
            s_warned[m] = s_target[m];
            fprintf(g_gow3_log_file, "[CLOCK] %s pedido em %u MHz, mas o sistema segue em %u MHz (limite do %s)\n", k_names[m],
                    (unsigned)(s_target[m] / 1000000u), (unsigned)(now[m] / 1000000u), s_manager_ok ? "gerenciador de clock" : "sistema");
            gow3_log_flush();
        }
    }
    if (line && size)
        snprintf(line, size, "clocks CPU %u GPU %u memoria %u MHz (%s)", (unsigned)(now[0] / 1000000u), (unsigned)(now[1] / 1000000u),
                 (unsigned)(now[2] / 1000000u), s_control ? "do projeto" : "do sistema");
    mutexUnlock(&s_lock);
}
