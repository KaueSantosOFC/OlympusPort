#include <switch.h>
#include "four_core.h"
#include "../include/lazy_mem.h"
#include "../include/gow3_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../include/switch_config.h"
#include "../include/gpu.h"
#include "../include/runtime_nx.h"
#include "../include/x64ctx.h"
#include "../include/hle.h"

typedef struct {
    uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module;
} LinkedModuleInfo;

typedef struct {
    uint64_t vaddr, memsz, flags;
} SegmentInfo;

typedef struct {
    uint64_t target, kind;
    int64_t value, addend;
} RelocInfo;


static bool check_file(const char *base, const char *rel, size_t *out_size) {
    char path[512];
    if (rel && strlen(rel) > 0) {
        snprintf(path, sizeof(path), "%s/%s", base, rel);
    } else {
        snprintf(path, sizeof(path), "%s", base);
    }
    FILE *f = fopen(path, "rb");
    if (f) {
        if (out_size) {
            fseek(f, 0, SEEK_END);
            *out_size = (size_t)ftell(f);
        }
        fclose(f);
        return true;
    }
    return false;
}

static bool read_sfo_info(const char *sfo_path, char *out_title_id, size_t tid_len, char *out_ver, size_t ver_len) {
    FILE *f = fopen(sfo_path, "rb");
    if (!f) return false;
    uint8_t header[20];
    if (fread(header, 1, 20, f) != 20) { fclose(f); return false; }
    if (memcmp(header, "\0PSF", 4) != 0) { fclose(f); return false; }

    uint32_t key_table_start = *(uint32_t*)(header + 8);
    uint32_t data_table_start = *(uint32_t*)(header + 12);
    uint32_t entry_count = *(uint32_t*)(header + 16);

    for (uint32_t i = 0; i < entry_count && i < 64; i++) {
        uint8_t entry[16];
        fseek(f, 20 + i * 16, SEEK_SET);
        if (fread(entry, 1, 16, f) != 16) break;
        uint16_t key_off = *(uint16_t*)(entry);
        uint32_t val_len = *(uint32_t*)(entry + 4);
        uint32_t val_off = *(uint32_t*)(entry + 12);

        char key_name[64] = {0};
        fseek(f, key_table_start + key_off, SEEK_SET);
        fread(key_name, 1, sizeof(key_name) - 1, f);

        if (strcmp(key_name, "TITLE_ID") == 0 && out_title_id) {
            fseek(f, data_table_start + val_off, SEEK_SET);
            size_t to_read = (val_len < tid_len - 1) ? val_len : (tid_len - 1);
            fread(out_title_id, 1, to_read, f);
            out_title_id[to_read] = '\0';
        } else if (strcmp(key_name, "APP_VER") == 0 && out_ver) {
            fseek(f, data_table_start + val_off, SEEK_SET);
            size_t to_read = (val_len < ver_len - 1) ? val_len : (ver_len - 1);
            fread(out_ver, 1, to_read, f);
            out_ver[to_read] = '\0';
        }
    }
    fclose(f);
    return true;
}

static HleTlsInfo s_tls_info;
static uint64_t s_fios_module_init;


/* The game's Video Arena (textures and other GPU data), 1.25 GiB stock. When it fills, the
 * engine gives the textures that did not fit its fallback ones: Gaia's skin drawn with three
 * normal maps read as every format and size (log 154, "T# com formatos diferentes"). cuesta4's
 * "Bug Fix - Texture Corruption Fix" (patches/God_of_War_III_Remastered.xml) raises it to
 * 2.25 GiB; the Switch gets 1.75 GiB by default (sdmc:/switch/gow3/video_arena_mb, 1280-2304; log 154
 * left 1.2 GB of heap free),
 * as only the touched part takes memory. The GPU pool the game maps grows by as much. */
#define ARENA_STOCK 0x50000000u
static const uint8_t k_arena_sig[20] = {0x00, 0x00, 0x00, 0x43, 0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x00, 0x50,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00};
static uint32_t video_arena_bytes(void) {
    static uint32_t s_bytes;
    if (s_bytes) return s_bytes;
    unsigned mb = 1792;
    FILE *f = fopen("sdmc:/switch/gow3/video_arena_mb", "r");
    if (f) {
        unsigned v = 0;
        if (fscanf(f, "%u", &v) == 1) mb = v;
        fclose(f);
    }
    if (mb < 1280) mb = 1280;
    if (mb > 2304) mb = 2304;
    s_bytes = (uint32_t)(mb & ~255u) << 20; /* multiples of 256 MB, like the patches */
    return s_bytes;
}

static void patch_video_arena(uint8_t *image, size_t size, FILE *log_f) {
    const uint32_t bytes = video_arena_bytes();
    uint8_t *at = NULL;
    for (size_t i = 0; i + sizeof(k_arena_sig) <= size; i += 4)
        if (image[i + 3] == 0x43 && !memcmp(image + i, k_arena_sig, sizeof(k_arena_sig))) { at = image + i; break; }
    if (!at) {
        if (log_f) fprintf(log_f, "[PATCH] Video Arena: assinatura nao encontrada, fica 1280 MB\n");
        return;
    }
    memcpy(at + 8, &bytes, 4);
    if (log_f) fprintf(log_f, "[PATCH] Video Arena: %u MB (padrao do jogo 1280 MB) em +0x%zx\n", bytes >> 20, (size_t)(at + 8 - image));
}

static bool load_game_image(const char *boot_path, FILE *log_f, X64Ctx *out_ctx, uint64_t *out_entry) {
    FILE *f = fopen(boot_path, "rb");
    if (!f) {
        if (log_f) fprintf(log_f, "[ERRO] Nao foi possivel abrir %s\n", boot_path);
        return false;
    }
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "G3PROBE5", 8) != 0) {
        if (log_f) fprintf(log_f, "[ERRO] Assinatura invalida de boot-linked.bin\n");
        fclose(f);
        return false;
    }
    uint64_t size, entry, ns, nr, ni, flags;
    fread(&size, 8, 1, f);
    fread(&entry, 8, 1, f);
    fread(&ns, 8, 1, f);
    fread(&nr, 8, 1, f);
    fread(&ni, 8, 1, f);
    fread(&flags, 8, 1, f);

    uint64_t procparam;
    fread(&procparam, 8, 1, f);
    uint64_t main_tls[4];
    fread(main_tls, 8, 4, f);
    uint64_t module_count;
    fread(&module_count, 8, 1, f);

    LinkedModuleInfo modules[8];
    for (uint64_t i = 0; i < module_count && i < 8; i++) {
        fread(&modules[i], sizeof(LinkedModuleInfo), 1, f);
    }

    uint64_t binding_count;
    fread(&binding_count, 8, 1, f);
    uint64_t *bound_addrs = calloc(ni > 0 ? ni : 1, sizeof(uint64_t));
    for (uint64_t i = 0; i < binding_count; i++) {
        uint64_t b[3];
        fread(b, 8, 3, f);
        if (bound_addrs && b[0] < ni) {
            bound_addrs[b[0]] = b[1]; /* b[0]=import index, b[1]=vaddr in linked module */
        }
    }

    SegmentInfo *segments = calloc(ns, sizeof(SegmentInfo));
    fread(segments, sizeof(SegmentInfo), ns, f);

    char (*import_names)[128] = calloc(ni > 0 ? ni : 1, 128);
    fread(import_names, 128, ni, f);

    RelocInfo *relocs = calloc(nr, sizeof(RelocInfo));
    fread(relocs, sizeof(RelocInfo), nr, f);

    /* Allocate memory for game image (64KB aligned) */
    size_t alloc_sz = (size + 0xFFFF) & ~0xFFFF;
    uint8_t *image = (uint8_t*)memalign(0x10000, alloc_sz);
    if (!image) {
        if (log_f) fprintf(log_f, "[ERRO] Falha ao alocar %zu bytes para imagem\n", alloc_sz);
        if (bound_addrs) free(bound_addrs);
        if (import_names) free(import_names);
        free(segments); free(relocs); fclose(f);
        return false;
    }
    memset(image, 0, alloc_sz);
    if (fread(image, 1, size, f) != size) {
        if (log_f) fprintf(log_f, "[ERRO] Leitura truncada da imagem\n");
        if (bound_addrs) free(bound_addrs);
        if (import_names) free(import_names);
        free(image); free(segments); free(relocs); fclose(f);
        return false;
    }
    fclose(f);

    /* Host stack canary and dummy data buffer for unresolved data imports */
    static uint64_t g_host_stack_chk_guard = 0x595e9fbd94fda766ULL;
    static uint64_t g_dummy_data[8] = { 0x595e9fbd94fda766ULL, 0, 0, 0, 0, 0, 0, 0 };

    /* Apply Relocations */
    uint64_t resolved_bindings = 0;
    for (uint64_t i = 0; i < nr; i++) {
        uint64_t tgt = relocs[i].target;
        if (tgt + 8 <= alloc_sz) {
            if (relocs[i].kind == 0) {
                *(uint64_t*)(image + tgt) = (uint64_t)(image + relocs[i].value + relocs[i].addend);
            } else if ((relocs[i].kind == 1 || relocs[i].kind == 2) && (uint64_t)relocs[i].value < ni) {
                uint64_t exp_vaddr = bound_addrs ? bound_addrs[relocs[i].value] : 0;
                if (relocs[i].kind == 1) {
                    /* All function imports (bound or unbound) route to HLE stub 0x70000000 + import_idx */
                    *(uint64_t*)(image + tgt) = 0x70000000ULL + relocs[i].value;
                    resolved_bindings++;
                } else if (exp_vaddr != 0) {
                    *(uint64_t*)(image + tgt) = (uint64_t)(image + exp_vaddr + relocs[i].addend);
                    resolved_bindings++;
                } else if (relocs[i].kind == 2) {
                    /* Data symbol (e.g. __stack_chk_guard) */
                    if (import_names && strstr(import_names[relocs[i].value], "f7uOxY9mM1U") != NULL) {
                        *(uint64_t*)(image + tgt) = (uint64_t)&g_host_stack_chk_guard;
                    } else {
                        *(uint64_t*)(image + tgt) = (uint64_t)&g_dummy_data[0];
                    }
                    resolved_bindings++;
                }
            }
        }
    }
    patch_video_arena(image, size, log_f);

    /* FIOS2 calls run the game's own libSceFios2 module (recompiled), bound by the linker */
    for (uint64_t i = 0; i < ni && i < X64_MAX_IMPORTS; i++) {
        if (bound_addrs && bound_addrs[i] && strstr(import_names[i], "#libSceFios2"))
            g_import_redirect[i] = bound_addrs[i];
    }
    s_fios_module_init = module_count > 1 ? modules[1].init : 0;

    /* Imports handled by NID-based HLE modules (threads, ...) */
    hle_registry_init((const char (*)[128])import_names, ni);
    s_tls_info.main_tls_image = main_tls[0];
    s_tls_info.main_tls_filesz = main_tls[1];
    s_tls_info.main_tls_memsz = main_tls[2];
    s_tls_info.main_tls_align = main_tls[3];
    for (uint64_t m = 0; m < module_count && m < 8; m++) {
        uint64_t id = modules[m].tls_module;
        if (id < 8) {
            s_tls_info.module_tls[id].image = modules[m].tls_address;
            s_tls_info.module_tls[id].filesz = modules[m].tls_filesz;
            s_tls_info.module_tls[id].memsz = modules[m].tls_memsz;
        }
    }
    if (bound_addrs) free(bound_addrs);
    if (import_names) free(import_names);

    free(segments);
    free(relocs);

    /* Engine globals (heaps, pools, descriptors) are set up by the game itself: its global
     * constructors run from .init (0x20) and its memory init from x64_run_memory_init(). */

    /* Allocate 8MB guest stack */
    size_t stack_sz = 8 * 1024 * 1024;
    void *stack = memalign(0x1000, stack_sz);
    x64_ctx_init(out_ctx, (uintptr_t)image, stack, stack_sz);
    *out_entry = entry;

    if (log_f) {
        fprintf(log_f, "[INFO] Imagem carregada: base=%p, tamanho=%zu MB, entry=0x%llx, relocs=%llu, modulos=%llu\n",
                image, alloc_sz / (1024*1024), (unsigned long long)entry, (unsigned long long)nr, (unsigned long long)module_count);
        for (uint64_t m = 0; m < module_count; m++) {
            fprintf(log_f, "  Modulo %llu: base=0x%llx, size=0x%llx, init=0x%llx\n",
                    (unsigned long long)m, (unsigned long long)modules[m].base,
                    (unsigned long long)modules[m].size, (unsigned long long)modules[m].init);
        }
        fflush(log_f);
    }
    return true;
}

static bool g_console_initialized = false;

static void safe_console_init(void) {
    if (!g_console_initialized) {
        consoleInit(NULL);
        g_console_initialized = true;
    }
}

static void safe_console_update(void) {
    if (g_console_initialized) {
        consoleUpdate(NULL);
    }
}

static void safe_console_exit(void) {
    if (g_console_initialized) {
        consoleExit(NULL);
        g_console_initialized = false;
    }
}

/* The game's video arena (base at +0x14b92e8, size at +0x3cd918, both u64), for the renderer:
 * pointers inside it are stored arena-relative, the others as 32-bit self-relative offsets
 * (FUN_000dbaa0) that our far-apart regions overflow (log 162: the Styx water) */
static uintptr_t s_guest_image_base;
uint64_t gow3_video_arena(uint64_t *size) {
    if (!s_guest_image_base) { *size = 0; return 0; }
    *size = *(volatile uint64_t *)(s_guest_image_base + 0x3cd918ULL);
    return *(volatile uint64_t *)(s_guest_image_base + 0x14b92e8ULL);
}
/* the guest image, for readers of the engine's globals (hle_gnm.c, A269); 0 before it loads */
uintptr_t gow3_image_base(void) { return s_guest_image_base; }

/* --- [Y] pre-compilar (A204): the community tool's pre-loading run on the console itself ------------------------- */
#define PRECOMPILE_PROGRAMS 0 /* 0: the whole game (A205; A204 tested the first 2000) */
size_t gow3_heap_free_mb(void);
void gow3_rp_enable(int on); /* precomp/alloc_wrap.cpp (A210) */
void gow3_rp_thread_done(void);
int gow3_precompilar(const char *wads, const char *recipes, const char *out, int max, void (*say)(const char *),
                     int (*progress)(int done, int total),
                     int (*keepalive)(const char *what, int done, int total)); /* tools/aot/aot_main.cpp (GOW3_AOT_CONSOLE) */
static PadState s_pad_menu;
static u64 s_pre_t0, s_pre_rate_t0;
/* A300: the [Y] at the game's CPU rate (gow3_nx.ini, 1785 MHz by default). The clocks were set only by the game's
 * watchdog, which starts after this menu: the pre-compilation, all CPU, ran at the system's 1020 MHz (91070 programs,
 * over an hour, 2026-12-08). clocks_nx.c sets them up here and the progress callbacks set them again every 3 s (the
 * system resets them, e.g. on a performance mode change); sdmc:/switch/gow3/clock_off leaves them alone */
void nx_clock_tick(char *line, size_t size); /* clocks_nx.c */
unsigned nx_clock_get_mhz(int m);
static u64 s_pre_clock_at;
/* tools/aot/aot_main.cpp asks it before the blocks (A300): the SD card's free bytes, -1 unknown */
long long gow3_sd_free_bytes(void) {
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    s64 free_bytes = 0;
    return fs && R_SUCCEEDED(fsFsGetFreeSpace(fs, "/", &free_bytes)) ? (long long)free_bytes : -1;
}
static void precompile_clock(void) {
    if (s_pre_clock_at && armTicksToNs(armGetSystemTick() - s_pre_clock_at) < 3000000000ULL) return;
    s_pre_clock_at = armGetSystemTick();
    nx_clock_tick(NULL, 0);
}
static int s_pre_rate_first = -1;
static int s_pre_last_line;
static void precompile_say(const char *msg) {
    if (s_pre_last_line) printf("\n"), s_pre_last_line = 0;
    printf("%s\n", msg);
    if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[PRECOMPILAR] %s\n", msg); gow3_log_flush(); }
    safe_console_update();
}
static int precompile_progress(int done, int total) {
    /* done < 0: WADs scanned (-done of total); else programs tried of total. Called for every program (A208: [+] was
     * looked at every 10, seconds); the screen redrawn twice a second */
    static u64 last_draw;
    if (!appletMainLoop()) return 0;
    padUpdate(&s_pad_menu);
    if (padGetButtonsDown(&s_pad_menu) & HidNpadButton_Plus) {
        precompile_say("cancelado pelo [+]");
        return 0;
    }
    precompile_clock();
    if (last_draw && armTicksToNs(armGetSystemTick() - last_draw) < 500000000ULL && done % 100) return 1;
    last_draw = armGetSystemTick();
    const double s = (double)armTicksToNs(armGetSystemTick() - s_pre_t0) / 1e9;
    if (done < 0) {
        printf("\r      WAD %d de %d (%.0f s)   ", -done, total, s);
    } else {
        /* the rate of this session's programs (a resumed run starts past the blocks done) */
        if (s_pre_rate_first < 0) s_pre_rate_first = done, s_pre_rate_t0 = armGetSystemTick();
        const double run = (double)armTicksToNs(armGetSystemTick() - s_pre_rate_t0) / 1e9;
        const double rate = done > s_pre_rate_first ? run / (done - s_pre_rate_first) : 0;
        printf("\r      %d de %d programas, %.2f s cada, faltam ~%.0f min, CPU %u MHz   ", done, total, rate, rate * (total - done) / 60,
               nx_clock_get_mhz(0));
        if (g_gow3_log_file && done % 100 == 0) {
            fprintf(g_gow3_log_file, "[PRECOMPILAR] %d de %d, %.2f s cada, heap %u MB, CPU %u MHz\n", done, total, rate, (unsigned)gow3_heap_free_mb(),
                    nx_clock_get_mhz(0));
            gow3_log_flush();
        }
    }
    s_pre_last_line = 1;
    safe_console_update();
    return 1;
}
/* the long steps without programs (the recipes, writing the list, joining): the screen and the system kept alive (A207:
 * a still screen with HOME unanswered for minutes looked like a frozen console) */
static int precompile_keepalive(const char *what, int done, int total) {
    if (!appletMainLoop()) return 0;
    padUpdate(&s_pad_menu);
    if (padGetButtonsDown(&s_pad_menu) & HidNpadButton_Plus) {
        precompile_say("cancelado pelo [+]");
        return 0;
    }
    precompile_clock();
    printf("\r      %s: %d de %d   ", what, done, total);
    s_pre_last_line = 1;
    safe_console_update();
    return 1;
}

/* true: the run ended well and the game starts next, in this process (A214: A212 started the NRO again through the
 * loader, envSetNextLoad; under the Sphaira forwarder the second copy met the first one's threads and mappings and
 * the loader died, 0xD401 in hbl's selfExit). can_start: the game's image is there. */
static bool precompile_menu(const char *found_path, bool can_start) {
    printf("\n\x1b[1;36m[Pre-compilacao dos shaders no console]\x1b[0m\n");
    if (!found_path) {
        printf("  arquivos do jogo nao encontrados\n");
        safe_console_update();
        svcSleepThread(3000000000ULL);
        return false;
    }
    char wads[512];
    snprintf(wads, sizeof(wads), "%s/EXEC/WAD/PS4_LE", found_path);
    printf("  WADs:     %s\n  receitas: sdmc:/switch/gow3/recipes-hash2-aes.bin\n  saida:    sdmc:/switch/gow3/precompilado (no fim, instalado no lugar do cache)\n", wads);
    printf("  [+] cancela\n\n");
    safe_console_update();
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&s_pad_menu);
    precompile_clock();
    {
        char cpu[64];
        /* the rate asked (the menu's Clock tab, gow3_nx.ini); the progress line shows the one in use */
        snprintf(cpu, sizeof(cpu), nx_clock_get_mhz(0) ? "CPU: %d MHz pedidos (aba Clock do menu)" : "CPU no clock do sistema (clock_off ou sem clkrst)",
                 g_settings.cpu_mhz);
        precompile_say(cpu);
    }
    /* A305: no sleep while it runs (an hour with no button pressed: the console slept at block 122 of 199 and the run
     * waited for it, 2026-12-08); the screen may still dim. Back on at the end */
    const Result sleep_rc = appletSetAutoSleepDisabled(true);
    precompile_say(R_SUCCEEDED(sleep_rc) ? "o console nao entra em repouso ate o fim (deixe-o na tomada)"
                                         : "aviso: nao deu para impedir o repouso; se o console dormir, a pre-compilacao espera");
    if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[PRECOMPILAR] repouso automatico desligado: 0x%x\n", sleep_rc); gow3_log_flush(); }
    s_pre_t0 = armGetSystemTick();
    const size_t heap_before = gow3_heap_free_mb();
    /* per-thread heaps while it runs (A210: newlib's malloc has one lock; precomp/alloc_wrap.cpp) */
    gow3_rp_enable(1);
    const int rc = gow3_precompilar(wads, "sdmc:/switch/gow3/recipes-hash2-aes.bin", "sdmc:/switch/gow3/precompilado",
                                    PRECOMPILE_PROGRAMS, precompile_say, precompile_progress, precompile_keepalive);
    gow3_rp_enable(0);
    gow3_rp_thread_done(); /* this thread's cached memory back to the heap (A216) */
    if (R_SUCCEEDED(sleep_rc)) appletSetAutoSleepDisabled(false);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[PRECOMPILAR] heap livre: %u MB antes, %u MB depois\n", (unsigned)heap_before,
                (unsigned)gow3_heap_free_mb());
        gow3_log_flush();
    }
    const bool go = rc == 0 && can_start;
    if (go) {
        printf("\n\x1b[1;32mTerminado. O jogo inicia em 5 s ([+] para sair).\x1b[0m\n");
    } else {
        printf("\n\x1b[1;33m%s. Pressione qualquer botao para sair.\x1b[0m\n", rc ? "Terminou com erro" : "Terminado");
    }
    safe_console_update();
    for (int waited = 0; appletMainLoop(); waited++) {
        padUpdate(&s_pad_menu);
        const u64 down = padGetButtonsDown(&s_pad_menu);
        if (go && (down & HidNpadButton_Plus)) return false;
        if (go && (waited >= 250 || down)) return true;
        if (!go && down) break;
        svcSleepThread(20000000ULL);
    }
    return false;
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    /* the process's cores, and the forwarder's four-core NPDM (A181), before any thread is made */
    four_core_init();

    SwitchConfig config = {
        .render_width  = SWITCH_RENDER_540P_WIDTH,
        .render_height = SWITCH_RENDER_540P_HEIGHT,
        .target_fps    = 30,
        .enable_boost  = true,
        .show_overlay  = true,
    };

    /* address space for the game's direct memory on demand, before any thread takes stack space */
    lazy_mem_set_pool_size((size_t)0x59200000 + (video_arena_bytes() - ARENA_STOCK));
    lazy_mem_init(1600u << 20);

    /* The kernel places the process's main stack at random in the stack region; now and then
     * it splits the region so that no span holds the game's GPU pool nor its engine arena, which
     * then come out of the heap and leave it nearly empty (log 108: black screen, no sound).
     * Only a new process changes it: loading the NRO again through the homebrew loader keeps the
     * process, its stack and the mappings (log 109: the reloaded NRO crashed in tmemCreate). */
    const bool bad_layout = !lazy_mem_pool_fits();

    if (!nx_runtime_init(&config)) {
        return 1;
    }

    /* Initialize diagnostic text console so menu and hardware checks are immediately visible */
    safe_console_init();

    NxInput input;
    padInitializeDefault(&input.pad);

    /* Open diagnostic engine log */
    FILE *log_f = fopen("sdmc:/switch/gow3/gow3.log", "w");
    if (!log_f) {
        log_f = fopen("gow3.log", "w");
    }
    if (log_f) {
        /* 256 KB buffer: the log reaches the SD card when the watchdog flushes it (log 214) */
        static char log_buf[256 * 1024];
        setvbuf(log_f, log_buf, _IOFBF, sizeof(log_buf));
        /* writes go to a memory ring, a writer thread takes them to the SD card (log_ring.c) */
        extern FILE *gow3_log_ring_open(FILE *real);
        log_f = gow3_log_ring_open(log_f);
        g_gow3_log_file = log_f;
        /* Mesa and nouveau report GPU errors on stderr */
        freopen("sdmc:/switch/gow3/stderr.log", "w", stderr);
        setvbuf(stderr, NULL, _IONBF, 0);
        fprintf(log_f, "=== God of War III Remastered — Switch Lite Log ===\n");
        fprintf(log_f, "[LAUNCHER] Console de diagnostico inicializado.\n");
        gow3_log_flush();
    }
    lazy_mem_report_init();
    /* the player's settings (gow3_nx.ini, the in-game menu; A215): before the renderer, the clocks and the pad */
    gow3_settings_load();
    {
        FILE *flag = fopen("sdmc:/switch/gow3/mem_stack_region", "r");
        lazy_mem_set_force_code(!flag);
        if (flag) fclose(flag);
        FILE *no_near = fopen("sdmc:/switch/gow3/mem_no_near", "r");
        lazy_mem_set_near(!no_near);
        if (no_near) fclose(no_near);
        if (log_f) fprintf(log_f, "[MEM] regiao proxima da arena: %s\n", no_near ? "desligada (mem_no_near)" : "ligada");
        if (log_f) fprintf(log_f, "[MEM] reservas grandes (pool da GPU, arena): %s\n",
                           flag ? "onde couberem primeiro (mem_stack_region)" : "sempre na regiao ASLR, como memoria de codigo");
    }
    /* A302: the bad layout comes from the kernel's draw for this process; only a new process draws again. Started by the
     * HOME menu's forwarder, the program restarts itself (appletRestartProgram: the forwarder loads this NRO again in a
     * new process; SwitchWakerHD's reload). Under a title takeover a restart would open that other game: closed by hand.
     * sdmc:/switch/gow3/relayout_count stops it after 5 bad draws in a row (a layout that never fits) */
    {
        const char *count_path = "sdmc:/switch/gow3/relayout_count";
        int tries = 0;
        FILE *cf = fopen(count_path, "r");
        if (cf) {
            if (fscanf(cf, "%d", &tries) != 1) tries = 0;
            fclose(cf);
        }
        if (!bad_layout && tries) remove(count_path);
        if (bad_layout) {
            const bool can_restart = four_core_is_forwarder() && appletGetAppletType() == AppletType_Application && tries < 5;
            if (log_f) {
                fprintf(log_f, "[MEM] layout sem lugar para o pool nem para a arena: o jogo nao inicia neste processo%s (tentativa %d)\n",
                        can_restart ? ", reabrindo sozinho" : ", feche e abra de novo", tries + 1);
                fclose(log_f);
                g_gow3_log_file = NULL;
            }
            printf("\n\x1b[1;31m[ERRO]\x1b[0m O sistema posicionou a memoria deste processo de um jeito\n");
            printf("em que o jogo nao cabe (acontece de vez em quando, ao acaso).\n\n");
            bool cancelled = false;
            if (can_restart) {
                printf("Reabrindo sozinho em 2 s ([+] para sair)...\n");
                safe_console_update();
                for (int i = 0; i < 200 && appletMainLoop(); i++) {
                    nx_input_poll(&input);
                    if (input.buttons_down & HidNpadButton_Plus) {
                        cancelled = true;
                        break;
                    }
                    svcSleepThread(10000000ULL);
                }
                if (!cancelled) {
                    if ((cf = fopen(count_path, "w"))) {
                        fprintf(cf, "%d\n", tries + 1);
                        fclose(cf);
                    }
                    static const char arg[] = "gow3 relayout";
                    const Result rc = appletRestartProgram(arg, sizeof arg); /* on success the system ends this process */
                    printf("Nao reabriu (0x%x).\n", (unsigned)rc);
                }
            }
            if (!cancelled) {
                printf("Feche o jogo pelo menu HOME e abra de novo.\n\n");
                printf("Pressione [+] para sair.\n");
                safe_console_update();
                while (appletMainLoop()) {
                    nx_input_poll(&input);
                    if (input.buttons_down & HidNpadButton_Plus) break;
                    svcSleepThread(10000000ULL);
                }
            }
            safe_console_exit();
            return 0;
        }
    }
    lazy_mem_selftest();

    /* Candidate search paths for the game dump */
    const char *candidates[] = {
        "sdmc:/switch/gow3/game",
        "sdmc:/switch/gow3/game/CUSA01623",
        "sdmc:/switch/gow3/CUSA01623",
        "sdmc:/switch/gow3",
        "game",
        "game/CUSA01623",
        "romfs:/game",
        NULL
    };

    const char *found_path = NULL;
    size_t eboot_sz = 0;
    for (int i = 0; candidates[i] != NULL; i++) {
        if (check_file(candidates[i], "eboot.bin", &eboot_sz)) {
            found_path = candidates[i];
            break;
        }
    }

    size_t libc_sz = 0, fios_sz = 0, sfo_sz = 0, boot_linked_sz = 0, dep_sz = 0;
    bool has_libc = false, has_fios = false, has_sfo = false, has_dep = false;
    char title_id[32] = "Desconhecido";
    char app_ver[16] = "0.00";

    if (found_path) {
        strncpy(g_game_base_path, found_path, sizeof(g_game_base_path) - 1);
        g_game_base_path[sizeof(g_game_base_path) - 1] = '\0';
        has_libc = check_file(found_path, "sce_module/libc.prx", &libc_sz);
        has_fios = check_file(found_path, "sce_module/libSceFios2.prx", &fios_sz);
        has_sfo  = check_file(found_path, "sce_sys/param.sfo", &sfo_sz);
        has_dep  = check_file(found_path, "EXEC/WAD/PS4_LE/DEPENDENCYGRAPH.IFF", &dep_sz);
        if (has_sfo) {
            char sfo_file[512];
            snprintf(sfo_file, sizeof(sfo_file), "%s/sce_sys/param.sfo", found_path);
            read_sfo_info(sfo_file, title_id, sizeof(title_id), app_ver, sizeof(app_ver));
        }
    }
    if (!has_dep) {
        has_dep = check_file("sdmc:/switch/gow3", "EXEC/WAD/PS4_LE/DEPENDENCYGRAPH.IFF", &dep_sz);
    }

    /* Check boot-linked.bin in switch/gow3/ or found_path */
    char boot_linked_path[512] = "";
    bool has_boot_linked = false;
    if (check_file("sdmc:/switch/gow3", "boot-linked.bin", &boot_linked_sz)) {
        snprintf(boot_linked_path, sizeof(boot_linked_path), "sdmc:/switch/gow3/boot-linked.bin");
        has_boot_linked = true;
    } else if (found_path && check_file(found_path, "boot-linked.bin", &boot_linked_sz)) {
        snprintf(boot_linked_path, sizeof(boot_linked_path), "%s/boot-linked.bin", found_path);
        has_boot_linked = true;
    }

    /* Process Memory Information */
    u64 total_mem = 0, used_mem = 0;
    svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    bool is_app = (appletGetAppletType() == AppletType_Application);

    printf("\x1b[1;33m===============================================================\x1b[0m\n");
    printf("\x1b[1;37m   God of War III Remastered — Nintendo Switch Lite Launcher  \x1b[0m\n");
    printf("\x1b[1;33m===============================================================\x1b[0m\n\n");

    /* System Stats */
    printf("\x1b[1;36m[Hardware & Sistema]:\x1b[0m\n");
    printf("  Dispositivo:  Nintendo Switch Lite (Tegra X1 Maxwell)\n");
    /* A302b: the clocks of the menu's Clock tab (gow3_nx.ini) from the launcher on (they were applied only by the game's
     * watchdog, and this line was fixed text: "CPU 1224MHz", the system's rate, 2026-12-08) */
    precompile_clock();
    if (nx_clock_get_mhz(0))
        printf("  Clocks:       CPU %dMHz | GPU %dMHz | EMC %dMHz (aba Clock do menu)\n", g_settings.cpu_mhz, g_settings.gpu_mhz,
               g_settings.mem_mhz);
    else
        printf("  Clocks:       os do sistema (clock_off ou sem clkrst)\n");
    printf("  Modo:         %s\n", !is_app ? "\x1b[1;31mApplet/Album (Limitado a ~450 MB!)\x1b[0m"
                                    : four_core_is_forwarder() ? "\x1b[1;32mAtalho na tela inicial (Memoria Alta: ~3.28 GB)\x1b[0m"
                                                               : "\x1b[1;32mTitle Takeover (Memoria Alta: ~3.28 GB)\x1b[0m");
    printf("  Memoria Proc: %llu MB livres / %llu MB alocados\n\n",
           (unsigned long long)((total_mem - used_mem) / (1024 * 1024)),
           (unsigned long long)(total_mem / (1024 * 1024)));

    /* Dump File Diagnostics */
    printf("\x1b[1;36m[Diagnostico dos Arquivos do Jogo]:\x1b[0m\n");
    if (found_path) {
        printf("  Pasta detectada: \x1b[1;32m%s\x1b[0m\n", found_path);
        printf("  - eboot.bin:           \x1b[1;32m[OK]\x1b[0m (%.2f MB)\n", (double)eboot_sz / (1024.0 * 1024.0));
        if (has_libc) {
            printf("  - sce_module/libc.prx: \x1b[1;32m[OK]\x1b[0m (%.2f MB)\n", (double)libc_sz / (1024.0 * 1024.0));
        } else {
            printf("  - sce_module/libc.prx: \x1b[1;31m[FALTANDO]\x1b[0m\n");
        }
        if (has_fios) {
            printf("  - libSceFios2.prx:     \x1b[1;32m[OK]\x1b[0m (%.2f MB)\n", (double)fios_sz / (1024.0 * 1024.0));
        } else {
            printf("  - libSceFios2.prx:     \x1b[1;31m[FALTANDO]\x1b[0m\n");
        }
        printf("  - sce_sys/param.sfo:   %s (%s v%s)\n", has_sfo ? "\x1b[1;32m[OK]\x1b[0m" : "\x1b[1;31m[FALTANDO]\x1b[0m", title_id, app_ver);
        printf("  - boot-linked.bin:     %s (%.1f MB)\n", has_boot_linked ? "\x1b[1;32m[OK]\x1b[0m" : "\x1b[1;33m[OPCIONAL]\x1b[0m", (double)boot_linked_sz / (1024.0 * 1024.0));
        printf("  - DEPENDENCYGRAPH.IFF: %s (%.1f KB)\n", has_dep ? "\x1b[1;32m[OK]\x1b[0m" : "\x1b[1;33m[OPCIONAL - FALLBACK]\x1b[0m", (double)dep_sz / 1024.0);
        if (log_f) {
            fprintf(log_f, "[INFO] DEPENDENCYGRAPH.IFF: %s (%.1f KB)\n", has_dep ? "ENCONTRADO" : "FALLBACK SEGURO", (double)dep_sz / 1024.0);
            fflush(log_f);
        }
    } else {
        printf("  \x1b[1;31m[AVISO] Arquivos do jogo NAO encontrados!\x1b[0m\n");
        printf("  Locais verificados:\n");
        printf("    1. sdmc:/switch/gow3/game/eboot.bin\n");
        printf("    2. sdmc:/switch/gow3/game/CUSA01623/eboot.bin\n");
        printf("    3. sdmc:/switch/gow3/CUSA01623/eboot.bin\n\n");
    }

    printf("\n\x1b[1;33m---------------------------------------------------------------\x1b[0m\n");
    if (!is_app) {
        printf("\x1b[1;31mATENCAO: Inicie o Homebrew Menu segurando [R] ao abrir um jogo\x1b[0m\n");
        printf("\x1b[1;31mpara liberar os 3.28 GB de RAM necessarios!\x1b[0m\n\n");
    }
    printf("Controles:\n");
    printf("  \x1b[1;32m[A]\x1b[0m Iniciar Carregamento e Execucao da Engine (DMEM + x64 Dispatch)\n");
    printf("  \x1b[1;36m[Y]\x1b[0m Pre-compilar todos os shaders no console ([+] para; continua depois do ultimo bloco de 500)\n");
    printf("  \x1b[1;31m[+]\x1b[0m Sair para o Homebrew Menu\n");
    if (has_boot_linked) {
        printf("  \x1b[1;33m(Pressione [A] para iniciar imediatamente ou aguarde 10s...)\x1b[0m\n");
    }
    printf("\x1b[1;33m===============================================================\x1b[0m\n");

    safe_console_update();

    bool start_engine = false;
    int autostart_timer = 1000; /* 10.0s (1000 * 10ms): time to pick [Y] (A204) */
    while (appletMainLoop()) {
        nx_input_poll(&input);

        if (input.buttons_down & HidNpadButton_Plus) {
            break;
        }

        if (input.buttons_down & HidNpadButton_Y) {
            if (precompile_menu(found_path, has_boot_linked)) start_engine = true; /* the game now, with the new cache */
            break;
        }

        if (input.buttons_down & HidNpadButton_A) {
            start_engine = true;
            break;
        }

        if (has_boot_linked) {
            if (--autostart_timer <= 0) {
                start_engine = true;
                break;
            }
        }

        svcSleepThread(10000000ULL); /* 10ms */
    }

    if (start_engine && has_boot_linked) {
        printf("\n\x1b[1;33m[Iniciando Engine de God of War III]...\x1b[0m\n");
        safe_console_update();

        X64Ctx ctx;
        uint64_t entry_point = 0;

        printf("  Carregando %s...\n", boot_linked_path);
        safe_console_update();

        if (load_game_image(boot_linked_path, log_f, &ctx, &entry_point)) {
            g_gow3_log_file = log_f;
            s_guest_image_base = ctx.image_base;
            ctx.dispatch_table = g_x64_dispatch_table;
            ctx.dispatch_count = g_x64_dispatch_count;

            printf("  \x1b[1;32m[OK]\x1b[0m Imagem mapeada! Entry: 0x%llx\n", (unsigned long long)entry_point);
            printf("  \x1b[1;32m[OK]\x1b[0m 15.940 Relocacoes aplicadas e modulos vinculados!\n");
            printf("  \x1b[1;32m[OK]\x1b[0m Tabela de despacho: %zu funcoes nativas compiladas\n", g_x64_dispatch_count);
            printf("  Iniciando despacho da thread principal de God of War III...\n");
            printf("  (Alternando para o renderizador grafico Deko3D)...\n");
            safe_console_update();
            svcSleepThread(500000000ULL); /* 500ms */

            /* Exit the text console before the GPU thread takes the window */
            safe_console_exit();
            /* stdout from here on: a file (A212b: a printf after the exit drew into the closed console, a crash in
             * ConsoleSwRenderer_drawChar a few seconds into the game; UAM/mesa print some messages there) */
            if (freopen("sdmc:/switch/gow3/stdout.log", "w", stdout)) setvbuf(stdout, NULL, _IOLBF, 4096);

            /* OpenGL (switch-mesa) on the GPU thread; sdmc:/switch/gow3/no_gpu skips it */
            size_t dummy_sz = 0;
            bool skip_gpu = check_file("sdmc:/switch/gow3", "no_gpu", &dummy_sz);
            if (!skip_gpu && gpu_start(1280, 720)) {
                if (log_f) {
                    fprintf(log_f, "[GPU] Thread de GPU pronta, janela 1280x720.\n");
                    gow3_log_flush();
                }
            } else if (log_f) {
                fprintf(log_f, "[GPU] %s.\n", skip_gpu ? "Desativada (no_gpu)" : "Falha ao criar o contexto OpenGL");
                gow3_log_flush();
            }

            /* What the PS4 libc does before main: user_malloc_init (0xa0) ends in the engine
             * platform/memory init 0x15cdc0. The mspace part is not needed (malloc is HLE). */
            if (log_f) {
                fprintf(log_f, "[INIT] Init de memoria do motor (f_0x15cdc0)...\n");
                gow3_log_flush();
            }
            {   /* Emulator check: does a null access reach the crash handler? (file present = test) */
                FILE *probe = fopen("sdmc:/switch/gow3/probe_nullderef", "r");
                if (probe) {
                    fclose(probe);
                    if (log_f) { fprintf(log_f, "[PROBE] acesso nulo proposital...\n"); gow3_log_flush(); }
                    volatile uint32_t *null_ptr = (volatile uint32_t *)(uintptr_t)8;
                    *null_ptr = 1;
                    if (log_f) { fprintf(log_f, "[PROBE] acesso nulo foi IGNORADO pelo ambiente\n"); gow3_log_flush(); }
                }
            }
            x64_watch_init(&ctx);
            /* Guest threads run on the three cores an application gets; the file
             * sdmc:/switch/gow3/single_core keeps them on one (the cooperative mode of old builds) */
            size_t single_sz = 0;
            hle_thread_init_main(&ctx, &s_tls_info, check_file("sdmc:/switch/gow3", "single_core", &single_sz) ? 1
                                                     /* a 4th host on core 3 only on request (quatro_hosts): at 0x2C it
                                                      * took the system core while the game's threads spun and the whole
                                                      * console froze at start (A184, 25/11); no gain measured (A183) */
                                                     : four_core_background(-1) == 3 && check_file("sdmc:/switch/gow3", "quatro_hosts", &single_sz) ? 4 : 3);
            x64_call(&ctx, 0x15cdc0ULL);
            if (s_fios_module_init) {
                /* module_start(argc, argv, ...) of libSceFios2: its static constructors */
                ctx.rdi = 0; ctx.rsi = 0; ctx.rdx = 0;
                uint64_t r = x64_call(&ctx, s_fios_module_init);
                if (log_f) { fprintf(log_f, "[INIT] libSceFios2 module_start retornou %d\n", (int)r); gow3_log_flush(); }
            }
            if (log_f) {
                fprintf(log_f, "[INIT] Memoria do motor pronta: base=0x%llx heap_atual=0x%llx\n",
                        (unsigned long long)*(uint64_t*)(ctx.image_base + 0x46feb0ULL),
                        (unsigned long long)*(uint64_t*)(ctx.image_base + 0x4762f8ULL));
                gow3_log_flush();
            }

            /* Reset stack pointer for guest _start entry */
            ctx.rsp = (ctx.stack_top - 64) & ~((uintptr_t)15);

            if (log_f) {
                fprintf(log_f, "[INIT] Subsystems de memoria prontos: string_pool=%p, string_base=%p, dynastring_head=%p, tree_root=%p\n",
                        (void*)*(uint64_t*)(ctx.image_base + 0x15c47c0ULL),
                        (void*)*(uint64_t*)(ctx.image_base + 0x15c47c8ULL),
                        (void*)*(uint64_t*)(ctx.image_base + 0x15c2190ULL),
                        (void*)*(uint64_t*)(ctx.image_base + 0x15c21a0ULL));
                gow3_log_flush();
            }

            gpu_present(-1);

            if (log_f) {
                fprintf(log_f, "[INFO] Disparando f_0x144060 (_start)...\n");
                gow3_log_flush();
            }

            /* Setup Guest Arguments for f_0x144060 (_start) */
            static const char *guest_argv[] = {"/app0/eboot.bin", NULL};
            struct {
                uint64_t argc;
                const char **argv;
            } guest_params = { 1, guest_argv };
            ctx.rdi = (uintptr_t)&guest_params;
            ctx.rsi = 0; /* exit callback */

            x64_watchdog_start(&ctx);

            /* Execute entry point of God of War III on AArch64 (_start never returns normally) */
            x64_call(&ctx, 0x144060ULL);

            if (log_f) {
                fprintf(log_f, "[INFO] f_0x144060 retornou (terminado=%d, exit_code=%d)\n",
                        ctx.terminated, ctx.exit_code);
                gow3_log_flush();
            }

            gpu_stop();

            safe_console_init();
            printf("\n\x1b[1;32m[Engine God of War III executada]\x1b[0m\n");
            printf("Pressione [+] para sair ao Homebrew Menu.\n");
            safe_console_update();

            while (appletMainLoop()) {
                nx_input_poll(&input);
                if (input.buttons_down & HidNpadButton_Plus) {
                    break;
                }
                svcSleepThread(10000000ULL); /* 10ms */
            }
            safe_console_exit();
        } else {
            printf("  \x1b[1;31m[ERRO]\x1b[0m Falha ao carregar imagem do jogo!\n");
            printf("Pressione [+] para sair ao Homebrew Menu.\n");
            safe_console_update();
            while (appletMainLoop()) {
                nx_input_poll(&input);
                if (input.buttons_down & HidNpadButton_Plus) break;
                svcSleepThread(10000000ULL);
            }
            safe_console_exit();
        }
    } else {
        safe_console_exit();
    }

    if (log_f) {
        fprintf(log_f, "=== Execucao finalizada com sucesso ===\n");
        fclose(log_f);
    }

    nx_runtime_exit();
    return 0;
}
