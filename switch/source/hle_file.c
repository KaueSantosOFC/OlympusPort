/* libkernel file I/O, clocks and small system services for the recompiled game and its
 * libSceFios2 module (semantics of src/runtime_file.c in the PC port).
 *
 * Guest paths: /app0/... is the dumped game (read-only, case-insensitive lookup through
 * resolve_ps4_path); /temp0, /download0 and /data are writable folders under
 * sdmc:/switch/gow3/user/. Results are SCE errors (0x80020000 | FreeBSD errno).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <switch.h>
#include "../include/hle.h"
#include "../include/gow3_settings.h"
#include "../include/lazy_mem.h"
#include "../include/ui_choice.h"
#include "../include/wadz.h"

#define SCE_ERR(n) ((uint64_t)(int64_t)(int32_t)(0x80020000u | (uint32_t)(n)))
#define MAX_FILES 256
#define USER_ROOT "sdmc:/switch/gow3/user"

/* FreeBSD errno numbers seen by the guest */
static int bsd_errno(int e) {
    switch (e) {
    case EPERM: return 1;
    case ENOENT: return 2;
    case EIO: return 5;
    case EBADF: return 9;
    case ENOMEM: return 12;
    case EACCES: return 13;
    case EFAULT: return 14;
    case EEXIST: return 17;
    case ENOTDIR: return 20;
    case EISDIR: return 21;
    case EINVAL: return 22;
    case EMFILE: return 24;
    case ENOSPC: return 28;
    case EROFS: return 30;
    case ENAMETOOLONG: return 63;
    case ENOTEMPTY: return 66;
    default: return 5;
    }
}
static uint64_t sce_error(int host_errno) { return SCE_ERR(bsd_errno(host_errno)); }

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat) == 120, "FreeBSD stat layout");

typedef struct {
    int used;
    FILE *fp;            /* regular file */
    char **names;        /* directory listing */
    unsigned char *types;
    size_t count, position;
    char guest[256];
    char host[512];
    Mutex io;            /* position + read/write as one step: reads run without the HLE lock */
    WadZ *z;             /* a compressed WAD (A306, wadz.c): reads, seeks and sizes go through it; fp is its file */
    uint64_t zpos;       /* its position (plain bytes) */
    int music;           /* a stream in SOUNDS/STREAMS_PS4/MUSIC: its reads are counted (music_read) */
    uint64_t music_bytes;
} GFile;
static GFile s_files[MAX_FILES];
static uint64_t s_opens, s_reads, s_bytes;
static uint32_t s_read_retries; /* reads redone through a heap buffer (read_job) */

static int game_path(const char *p) {
    return !strncmp(p, "/app0", 5) && (!p[5] || p[5] == '/');
}

/* Guest mount points added at run time (save data: /savedata0.. -> folders under USER_ROOT) */
#define MAX_MOUNTS 16
static struct { char guest[64]; char host[512]; } s_mounts[MAX_MOUNTS];

int runtime_file_mount(const char *guest, const char *host) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!s_mounts[i].guest[0]) {
            snprintf(s_mounts[i].guest, sizeof(s_mounts[i].guest), "%s", guest);
            snprintf(s_mounts[i].host, sizeof(s_mounts[i].host), "%s", host);
            return 0;
        }
    }
    return -1;
}

void runtime_file_unmount(const char *guest) {
    for (int i = 0; i < MAX_MOUNTS; i++)
        if (!strcmp(s_mounts[i].guest, guest)) s_mounts[i].guest[0] = 0;
}

const char *runtime_file_user_dir(void) { return USER_ROOT; }

/* sdmc:/switch/gow3/skip_cutscenes: every cinematic video (.BSF under a CINEMATICS folder) is
 * skipped as the skip button does (FUN_001f1b50(0): byte 0x1a79258 = 1 while the video plays,
 * byte 0x1a7913d), once it has started (runtime_file_skip_video_tick). A video that does not open would end too, but its level
 * then never starts (log 101). */
static int is_skipped_video(const char *guest) {
    /* the menu's "Pular cutscenes" (gow3_nx.ini, or the older skip_cutscenes file; A215) */
    if (!g_settings.skip_cutscenes || !strstr(guest, "/CINEMATICS/")) return 0;
    const size_t n = strlen(guest);
    return n > 4 && !strcasecmp(guest + n - 4, ".BSF");
}

/* A video is playing (opened while skip_cutscenes is on): checked every flip until its first
 * frame is shown (byte 0x1a7913c), then skipped. Reads do not do: a short video is read whole
 * before it starts (log 101). */
static volatile int s_video_pending;
/* a cinematic video was opened (A223): [B] skips it while it plays, as in the PC ports */
static volatile int s_cinematic_open;
volatile int g_gow3_videos_opened; /* cinematic videos opened so far (the renderer's dk_video_diag, A229) */
int hle_pad_take_skip(void); /* hle_pad.c */

void runtime_file_skip_video_tick(X64Ctx *ctx) {
    const int skip_pressed = hle_pad_take_skip(); /* taken every flip: a press before the video does not count */
    if (!s_video_pending && !s_cinematic_open) return;
    volatile uint8_t *playing = (volatile uint8_t *)(ctx->image_base + 0x1a7913dULL);
    volatile uint8_t *shown = (volatile uint8_t *)(ctx->image_base + 0x1a7913cULL);
    volatile uint32_t *stop = (volatile uint32_t *)(ctx->image_base + 0x1a79258ULL);
    if (*playing != 1) {
        if (s_cinematic_open == 2) s_cinematic_open = 0; /* it played and ended */
        return;
    }
    if (s_cinematic_open) s_cinematic_open = 2;
    if (*shown != 1 || *stop) return;
    if (s_video_pending) {
        *stop = 1;
        s_video_pending = 0;
        s_cinematic_open = 0;
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] cutscene pulada (skip_cutscenes)\n"); gow3_log_flush(); }
        return;
    }
    if (skip_pressed && s_cinematic_open) {
        *stop = 1;
        s_cinematic_open = 0;
        if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] cutscene pulada pelo botao B\n"); gow3_log_flush(); }
    }
}

bool resolve_ps4_path_cached(const char *in_path, char *out_path, size_t out_size); /* x64ctx.c */
typedef struct { const char *in; char *out; size_t size; } ResolveJob;
static void resolve_job(void *arg) { ResolveJob *j = arg; resolve_ps4_path(j->in, j->out, j->size); }

static int translate(const char *guest, char *out, size_t size) {
    if (!guest || !*guest) return ENOENT;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        size_t n = strlen(s_mounts[i].guest);
        if (n && !strncmp(guest, s_mounts[i].guest, n) && (!guest[n] || guest[n] == '/')) {
            snprintf(out, size, "%s%s", s_mounts[i].host, guest + n);
            return 0;
        }
    }
    static const char *writable[] = {"/temp0", "/download0", "/data"};
    for (int i = 0; i < 3; i++) {
        size_t n = strlen(writable[i]);
        if (!strncmp(guest, writable[i], n) && (!guest[n] || guest[n] == '/')) {
            snprintf(out, size, USER_ROOT "%s", guest);
            return 0;
        }
    }
    if (guest[0] != '/' || game_path(guest) || !strncmp(guest, "/hostapp", 8)) {
        char app0[512];
        snprintf(app0, sizeof(app0), "%s%s", guest[0] == '/' ? "" : "/app0/",
                 !strncmp(guest, "/hostapp", 8) ? guest + 8 : guest);
        /* a path not seen yet is looked up on the IO thread (up to 10 stat() on the SD card) */
        if (!resolve_ps4_path_cached(app0, out, size)) {
            ResolveJob j = {app0, out, size};
            hle_offload(resolve_job, &j);
        }
        return 0;
    }
    return ENOENT;
}

int runtime_file_translate(const char *guest, char *out, size_t size) {
    return translate(guest, out, size);
}

static void ensure_user_dirs(void) {
    static int done;
    if (done) return;
    done = 1;
    mkdir("sdmc:/switch/gow3", 0755);
    mkdir(USER_ROOT, 0755);
    mkdir(USER_ROOT "/temp0", 0755);
    mkdir(USER_ROOT "/download0", 0755);
    mkdir(USER_ROOT "/data", 0755);
}

static void convert_stat(const struct stat *s, GuestStat *g) {
    memset(g, 0, sizeof(*g));
    g->ino = (uint32_t)s->st_ino;
    g->nlink = 1;
    g->size = s->st_size;
    g->mode = (uint16_t)(S_ISDIR(s->st_mode) ? 0040755 : 0100644);
    g->blocks = (s->st_size + 511) / 512;
    g->blksize = 0x10000;
    g->atime = (GuestTimespec){s->st_atime, 0};
    g->mtime = (GuestTimespec){s->st_mtime, 0};
    g->ctime = (GuestTimespec){s->st_ctime, 0};
    g->birthtime = g->ctime;
}

static GFile *file_of(int fd) {
    return (fd >= 3 && fd < MAX_FILES && s_files[fd].used == 1) ? &s_files[fd] : NULL; /* 2: being opened */
}

static void free_listing(GFile *f) {
    for (size_t i = 0; i < f->count; i++) free(f->names[i]);
    free(f->names); free(f->types);
    f->names = NULL; f->types = NULL; f->count = 0;
}

static int list_directory(GFile *f, const char *path) {
    DIR *d = opendir(path);
    if (!d) return 0;
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (f->count == cap) {
            cap = cap ? cap * 2 : 32;
            f->names = realloc(f->names, cap * sizeof(char*));
            f->types = realloc(f->types, cap);
        }
        f->names[f->count] = strdup(e->d_name);
        f->types[f->count] = e->d_type == DT_DIR ? 4 : 8;
        f->count++;
    }
    closedir(d);
    return 1;
}

/* stat/fopen/fclose on the SD card take 10-20 ms: on the IO thread (hle_offload), the guest thread
 * waits switched out and the HLE lock serves the others meanwhile (log 214: they held it) */
typedef struct { const char *path; struct stat *st; int rc, err; } StatJob;
static void stat_job(void *arg) { StatJob *j = arg; j->rc = stat(j->path, j->st); j->err = j->rc ? errno : 0; }
/* A304: the bonus videos (EXEC/CINEMATICS/BONUS*.BSF and their sound, SOUNDS/STREAMS_PS4/CINEMATICS/BONUS*.XVAG: 16.4 of
 * the 48 GB) may be left off the SD card. Opening one that is not there shows a notice; the game itself goes back to
 * its menu. sdmc:/switch/gow3/simular_sem_bonus makes them missing for a test, deleting nothing */
static int is_bonus_media(const char *path, int video_only) {
    static const char key[] = "/CINEMATICS/BONUS";
    const char *b = NULL;
    for (const char *c = path; *c && !b; c++)
        if (!strncasecmp(c, key, sizeof(key) - 1)) b = c;
    if (!b) return 0;
    const char *dot = strrchr(b, '.');
    return dot && (!strcasecmp(dot, ".BSF") || (!video_only && !strcasecmp(dot, ".XVAG")));
}
static int s_bonus_sim = -1;
static uint64_t s_bonus_notice_at;
static void bonus_missing(const char *path) {
    if (!is_bonus_media(path, 1)) return;
    const uint64_t now = armGetSystemTick();
    if (s_bonus_notice_at && armTicksToNs(now - s_bonus_notice_at) < 8000000000ULL) return;
    s_bonus_notice_at = now;
    if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] video bonus fora do SD: %s\n", path); gow3_log_flush(); }
    ui_notice_show(gow3_tr("Vídeo bônus fora do cartão SD", "Bonus video not on the SD card", "Vídeo extra fuera de la tarjeta SD"),
                   gow3_tr("Este vídeo não foi copiado (os bônus somam 16 GB). Para assistir,\n"
                           "copie para o cartão EXEC/CINEMATICS/BONUS*.BSF e\n"
                           "EXEC/SOUNDS/STREAMS_PS4/CINEMATICS/BONUS*.XVAG.",
                           "This video was not copied (the bonus videos take 16 GB). To watch it,\n"
                           "copy EXEC/CINEMATICS/BONUS*.BSF and\n"
                           "EXEC/SOUNDS/STREAMS_PS4/CINEMATICS/BONUS*.XVAG to the card.",
                           "Este vídeo no se copió (los extras ocupan 16 GB). Para verlo,\n"
                           "copia a la tarjeta EXEC/CINEMATICS/BONUS*.BSF y\n"
                           "EXEC/SOUNDS/STREAMS_PS4/CINEMATICS/BONUS*.XVAG."), 6);
}

/* A321 (issue #3: a player's downloaded copy of the game lacked EXEC/WAD/PS4_LE/R_W_SOUL2.WAD, and the game waited for
 * it with its loading symbol turning, forever). No log of a complete copy has a .WAD the game opens missing, so one that
 * is gets a notice naming it. sdmc:/switch/gow3/simular_wad_faltando holds a WAD name (R_HARPY10.WAD) that is then
 * treated as missing, for a test (nothing is deleted) */
static char s_wad_sim[64];
static int s_wad_sim_read;
static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
static int is_game_wad(const char *guest) {
    const size_t len = strlen(guest);
    return len > 4 && !strcasecmp(guest + len - 4, ".WAD") && strstr(guest, "/WAD/");
}
static int wad_simulated_missing(const char *guest) {
    if (!s_wad_sim_read) {
        s_wad_sim_read = 1;
        FILE *fp = fopen("sdmc:/switch/gow3/simular_wad_faltando", "rb");
        if (fp) {
            const size_t n = fread(s_wad_sim, 1, sizeof(s_wad_sim) - 1, fp);
            fclose(fp);
            s_wad_sim[n] = 0;
            s_wad_sim[strcspn(s_wad_sim, " \r\n")] = 0;
        }
    }
    return s_wad_sim[0] && is_game_wad(guest) && !strcasecmp(base_name(guest), s_wad_sim);
}
static void wad_missing(const char *guest) {
    static uint64_t at;
    if (!is_game_wad(guest)) return;
    const uint64_t now = armGetSystemTick();
    if (at && armTicksToNs(now - at) < 8000000000ULL) return;
    at = now;
    const char *rel = strstr(guest, "/EXEC/");
    rel = rel ? rel + 1 : guest;
    char text[400];
    snprintf(text, sizeof(text),
             gow3_tr("Falta no cartão SD: %s\n"
                     "A cópia do jogo está incompleta: gere de novo pelo gerador\n"
                     "(\"Preparar o jogo para o cartão SD\") a partir da sua cópia.",
                     "Not on the SD card: %s\n"
                     "The game copy is incomplete: make it again with the generator\n"
                     "(\"Prepare the game for the SD card\") from your own copy.",
                     "No está en la tarjeta SD: %s\n"
                     "La copia del juego está incompleta: hazla de nuevo con el generador\n"
                     "(\"Preparar el juego para la tarjeta SD\") a partir de tu copia."),
             rel);
    if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] arquivo do jogo faltando: %s (aviso na tela)\n", guest); gow3_log_flush(); }
    ui_notice_show(gow3_tr("Arquivo do jogo faltando", "Game file missing", "Falta un archivo del juego"), text, 120);
}

static int stat_off(const char *path, struct stat *st, int *err) {
    if (s_bonus_sim < 0) s_bonus_sim = access("sdmc:/switch/gow3/simular_sem_bonus", F_OK) == 0;
    if (s_bonus_sim && is_bonus_media(path, 0)) {
        bonus_missing(path);
        if (err) *err = ENOENT;
        errno = ENOENT;
        return -1;
    }
    StatJob j = {path, st, 0, 0};
    hle_offload(stat_job, &j);
    if (err) *err = j.err;
    if (j.rc && j.err == ENOENT) bonus_missing(path);
    return j.rc;
}
/* A306: a .WAD path (the only files that can be compressed, wadz.h) */
static int is_wad(const char *path) {
    const size_t n = strlen(path);
    return n > 4 && !strcasecmp(path + n - 4, ".WAD");
}
/* the plain size of a compressed WAD for stat, kept by path (the files do not change while the game runs); 0 plain */
static Mutex s_wad_size_lock;
static struct { uint64_t key, size; } s_wad_sizes[1024];
static uint64_t path_key(const char *p) {
    uint64_t h = 14695981039346656037ull;
    while (*p) h = (h ^ (uint8_t)*p++) * 1099511628211ull;
    return h | 1;
}
static uint64_t wad_plain_size(const char *path) {
    const uint64_t key = path_key(path);
    const unsigned slot0 = (unsigned)(key % 1024);
    mutexLock(&s_wad_size_lock);
    for (unsigned i = 0; i < 1024; i++) {
        const unsigned k = (slot0 + i) % 1024;
        if (s_wad_sizes[k].key == key) { const uint64_t v = s_wad_sizes[k].size; mutexUnlock(&s_wad_size_lock); return v; }
        if (!s_wad_sizes[k].key) break;
    }
    mutexUnlock(&s_wad_size_lock);
    uint64_t size = 0;
    if (wadz_probe(path, &size) != 1) size = 0;
    mutexLock(&s_wad_size_lock);
    for (unsigned i = 0; i < 1024; i++) {
        const unsigned k = (slot0 + i) % 1024;
        if (!s_wad_sizes[k].key || s_wad_sizes[k].key == key) { s_wad_sizes[k].key = key, s_wad_sizes[k].size = size; break; }
    }
    mutexUnlock(&s_wad_size_lock);
    return size;
}

typedef struct { const char *path, *mode; FILE *fp; int err; WadZ *z; } OpenJob;
static void open_job(void *arg) {
    OpenJob *j = arg;
    j->fp = fopen(j->path, j->mode);
    j->err = j->fp ? 0 : errno;
    /* A306: a compressed WAD read through its reader (the header and the block table now, on the IO thread) */
    if (j->fp && !strcmp(j->mode, "rb") && is_wad(j->path)) {
        j->z = wadz_attach(j->fp);
        if (!j->z && errno == EIO && g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[FILE] WAD compactado com cabecalho estragado: %s (lido como arquivo comum)\n", j->path);
            gow3_log_flush();
        }
    }
}
static void close_job(void *arg) { fclose((FILE *)arg); }

/* sceKernelOpen(path, flags, mode) */
static uint64_t k_open(X64Ctx *ctx) {
    const char *guest = (const char*)(uintptr_t)ctx->rdi;
    int flags = (int)ctx->rsi;
    if (!guest) return SCE_ERR(14);
    if (game_path(guest) && (flags & (3 | 0x8 | 0x200 | 0x400 | 0x800))) return SCE_ERR(30);
    ensure_user_dirs();
    char path[512];
    int e = translate(guest, path, sizeof(path));
    if (e) return sce_error(e);
    int fd = -1;
    for (int i = 3; i < MAX_FILES; i++) if (!s_files[i].used) { fd = i; break; }
    if (fd < 0) return SCE_ERR(24);
    GFile *f = &s_files[fd];
    memset(f, 0, sizeof(*f));
    f->used = 2; /* reserved: other guest threads run while the IO thread opens it */
    struct stat st;
    int exists = !wad_simulated_missing(guest) && stat_off(path, &st, NULL) == 0;
    if (exists && S_ISDIR(st.st_mode)) {
        if ((flags & 3) || !list_directory(f, path)) { f->used = 0; return (flags & 3) ? SCE_ERR(21) : SCE_ERR(13); }
    } else {
        if (flags & 0x20000) { f->used = 0; return exists ? SCE_ERR(20) : SCE_ERR(2); } /* O_DIRECTORY */
        if (!exists && !(flags & 0x200)) {
            f->used = 0;
            if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] open(%s) -> nao encontrado (%s)\n", guest, path); gow3_log_flush(); }
            wad_missing(guest);
            return SCE_ERR(2);
        }
        if (exists && (flags & 0x800) && (flags & 0x200)) { f->used = 0; return SCE_ERR(17); }
        const char *mode = (flags & 3) == 0 ? "rb" : (flags & 0x400) || !exists ? ((flags & 3) == 1 ? "wb" : "w+b")
                         : (flags & 0x8) ? "ab" : "r+b";
        OpenJob j = {path, mode, NULL, 0, NULL};
        hle_offload(open_job, &j);
        f->fp = j.fp;
        f->z = j.z;
        f->zpos = 0;
        if (!f->fp) { f->used = 0; return sce_error(j.err); }
    }
    f->used = 1;
    if (strstr(guest, "/CINEMATICS/") && strlen(guest) > 4 && !strcasecmp(guest + strlen(guest) - 4, ".BSF")) g_gow3_videos_opened++;
    if (is_skipped_video(guest)) s_video_pending = 1;
    else if (strstr(guest, "/CINEMATICS/") && strlen(guest) > 4 && !strcasecmp(guest + strlen(guest) - 4, ".BSF")) s_cinematic_open = 1;
    snprintf(f->guest, sizeof(f->guest), "%s", guest);
    snprintf(f->host, sizeof(f->host), "%s", path);
    f->music = strstr(guest, "/MUSIC/") != NULL;
    s_opens++;
    if (g_gow3_log_file) { fprintf(g_gow3_log_file, "[FILE] open(%s) -> fd %d\n", guest, fd); gow3_log_flush(); }
    return (uint64_t)fd;
}

static uint64_t k_close(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f) return SCE_ERR(9);
    /* sound streams: shows whether the game stops one (the opening's kept playing over the menu) */
    if (g_gow3_log_file && strstr(f->guest, ".XVAG")) {
        fprintf(g_gow3_log_file, "[FILE] close(%s) fd %d\n", f->guest, (int)ctx->rdi);
        gow3_log_flush();
    }
    FILE *fp = f->fp;
    WadZ *z = f->z;
    free_listing(f);
    memset(f, 0, sizeof(*f));
    wadz_free(z);
    if (fp) hle_offload(close_job, fp); /* the slot is free already */
    return 0;
}

/* Large reads are logged after they return: the last line shows the read the game waits on */
/* The last WAD reads (file, offset, destination), for the renderer: a broken descriptor found in
 * guest memory is named by the read that put it there (hle_file_describe_addr) */
#define WAD_RING 8192
typedef struct { uint64_t dst, len; int64_t at; uint16_t name; } WadRead;
static WadRead s_wad_ring[WAD_RING];
static uint32_t s_wad_next;
static char s_wad_names[96][48];
static int s_wad_name_count;
static Mutex s_wad_lock;

static void remember_wad_read(const GFile *f, const void *dst, uint64_t len, int64_t at) {
    const char *base = strrchr(f->guest, '/');
    base = base ? base + 1 : f->guest;
    mutexLock(&s_wad_lock);
    int name = -1;
    for (int i = 0; i < s_wad_name_count; i++)
        if (!strcmp(s_wad_names[i], base)) { name = i; break; }
    if (name < 0 && s_wad_name_count < 96) {
        name = s_wad_name_count++;
        snprintf(s_wad_names[name], sizeof(s_wad_names[name]), "%s", base);
    }
    if (name >= 0) {
        WadRead *r = &s_wad_ring[s_wad_next++ % WAD_RING];
        r->dst = (uint64_t)(uintptr_t)dst, r->len = len, r->at = at, r->name = (uint16_t)name;
    }
    mutexUnlock(&s_wad_lock);
}

/* Which WAD read (latest first) wrote addr: "POS250.WAD+0x1234 (leitura N de M atras)" */
int hle_file_describe_addr(uint64_t addr, char *buf, size_t size) {
    int found = 0;
    mutexLock(&s_wad_lock);
    const uint32_t n = s_wad_next < WAD_RING ? s_wad_next : WAD_RING;
    for (uint32_t k = 1; k <= n; k++) {
        const WadRead *r = &s_wad_ring[(s_wad_next - k) % WAD_RING];
        if (addr - r->dst < r->len) {
            snprintf(buf, size, "%s+0x%llx, leitura %u atras", s_wad_names[r->name],
                     (unsigned long long)(r->at + (int64_t)(addr - r->dst)), k - 1);
            found = 1;
            break;
        }
    }
    mutexUnlock(&s_wad_lock);
    if (!found) snprintf(buf, size, "nenhuma leitura de WAD recente");
    return found;
}

/* HDS600's hounds died as they spawned (2026-12-14, GOW3rehooked ea3b6af, its issue 130): the room's exit sensor
 * (ExitSensor1) follows a bone that dips below the floor in the hounds' spawn animation, so they left the volume, fired
 * evtDieGrp and died. The WAD's volume, its bounding sphere and the zone mesh (big-endian) reach down to -35 instead of
 * -33. Each value is checked first: another version of the file is left alone. The game reads the WAD in 512 KB
 * blocks, so the 640 bytes come in one read. */
static void patch_gameplay_assets(const GFile *f, uint8_t *buf, size_t got, int64_t at) {
    enum { VOLUME = 0x24aa238, MESH = 0x24aa378, END = 0x24aa4b8 };
    if (at < 0 || (uint64_t)at > VOLUME || (uint64_t)at + got < END) return;
    const char *base = strrchr(f->guest, '/');
    if (!base || strcmp(base + 1, "HDS600.WAD")) return;
    uint8_t *const p = buf - at;
    if (memcmp(p + VOLUME, "ENV_evtDieGrp", sizeof("ENV_evtDieGrp")) || memcmp(p + MESH, "ENZ_evtDieGrp", sizeof("ENZ_evtDieGrp")))
        return;
    static const struct { uint32_t at; float expected, replacement; int big_endian; } fields[] = {
        {0x24aa288, -24.f, -25.f, 0}, {0x24aa290, 19.865171f, 20.337772f, 0}, {0x24aa34c, -33.f, -35.f, 0},
        {0x24aa404, -33.f, -35.f, 1}, {0x24aa414, -33.f, -35.f, 1}, {0x24aa464, -33.f, -35.f, 1},
        {0x24aa474, -33.f, -35.f, 1}, {0x24aa4b4, -24.f, -25.f, 1},
    };
    enum { COUNT = sizeof(fields) / sizeof(fields[0]) };
    uint32_t want[COUNT];
    for (int i = 0; i < COUNT; i++) {
        uint32_t expected, now;
        memcpy(&expected, &fields[i].expected, 4);
        memcpy(&want[i], &fields[i].replacement, 4);
        if (fields[i].big_endian) expected = __builtin_bswap32(expected), want[i] = __builtin_bswap32(want[i]);
        memcpy(&now, p + fields[i].at, 4);
        if (now != expected) return;
    }
    for (int i = 0; i < COUNT; i++) memcpy(p + fields[i].at, &want[i], 4);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[FILE] HDS600.WAD: sensor de saida dos caes estendido ate -35 (GOW3rehooked ea3b6af)\n");
        gow3_log_flush();
    }
}

static void log_big_read(GFile *f, uint64_t want, size_t got, void *dst, int64_t at) {
    if (at < 0 && f->fp) at = (int64_t)ftello(f->fp) - (int64_t)got;
    if (got) patch_gameplay_assets(f, (uint8_t *)dst, got, at);
    if (got && strstr(f->guest, ".WAD")) remember_wad_read(f, dst, got, at);
    if (!g_gow3_log_file) return;
    /* WAD reads with their destinations: a descriptor found broken in a capture can be matched
     * to the read that brought it (or did not) */
    if (want >= 0x10000 && strstr(f->guest, ".WAD")) {
        static uint32_t s_wad_logged;
        if (s_wad_logged++ < 4000)
            fprintf(g_gow3_log_file, "[FILE] WAD %s: %llu KB em %lld -> %p..%p%s\n", f->guest, (unsigned long long)(want >> 10),
                    (long long)at, dst, (const uint8_t *)dst + want, got < want ? " (CURTA)" : "");
    }
    if (got < want && ferror(f->fp)) {
        static uint32_t s_short;
        if (s_short++ < 64)
            fprintf(g_gow3_log_file, "[FILE] ERRO de leitura: %llu de %llu bytes de %s\n", (unsigned long long)got,
                    (unsigned long long)want, f->host);
        return;
    }
    if (want < 0x400000) return;
    fprintf(g_gow3_log_file, "[FILE] leitura de %llu KB de %s -> %llu KB%s\n", (unsigned long long)(want >> 10),
            f->host, (unsigned long long)(got >> 10), got < want && ferror(f->fp) ? " (ERRO)" : "");
    gow3_log_flush();
}

/* A333 (issue #5: a player's CAV200.WAD could not be read to its end, errno 5, the same spot in every build: the game
 * took the short read, built the level from part of its file and crashed a moment later). A WAD read that fails before
 * the end of the file is tried again (an SD card error can pass); when it still fails the read never returns, so the
 * game waits on it with its loading symbol turning, under a notice naming the file. sdmc:/switch/gow3/
 * simular_wad_danificado holds a WAD name (R_HARPY10.WAD) whose reads then fail from the middle of the file on, for a
 * test (nothing is changed on the card) */
static char s_wad_bad_sim[64];
static int s_wad_bad_sim_read;
static uint64_t wad_damage_cap(const GFile *f, uint64_t size) {
    if (!s_wad_bad_sim_read) {
        s_wad_bad_sim_read = 1;
        FILE *fp = fopen("sdmc:/switch/gow3/simular_wad_danificado", "rb");
        if (fp) {
            const size_t n = fread(s_wad_bad_sim, 1, sizeof(s_wad_bad_sim) - 1, fp);
            fclose(fp);
            s_wad_bad_sim[n] = 0;
            s_wad_bad_sim[strcspn(s_wad_bad_sim, " \r\n")] = 0;
        }
    }
    return s_wad_bad_sim[0] && is_game_wad(f->guest) && !strcasecmp(base_name(f->guest), s_wad_bad_sim) ? size / 2 : UINT64_MAX;
}
/* plain bytes of a compressed WAD at `at`, as wadz_pread, with the simulated damage */
static size_t wad_zread(GFile *f, void *dst, size_t n, uint64_t at) {
    const uint64_t cap = wad_damage_cap(f, wadz_size(f->z));
    if (at >= cap) {
        errno = EIO;
        return 0;
    }
    const size_t want = n;
    if (at + n > cap) n = (size_t)(cap - at);
    const size_t got = wadz_pread(f->z, dst, n, at);
    if (got == n && n < want) errno = EIO; /* the simulated damage */
    return got;
}
/* On the IO thread: the read cannot be completed. Never returns */
static void wad_damaged(const GFile *f, uint64_t at, size_t got, size_t want, int err) {
    const char *rel = strstr(f->guest, "/EXEC/");
    rel = rel ? rel + 1 : f->guest;
    char text[400];
    snprintf(text, sizeof(text),
             gow3_tr("Não foi possível ler %s\n"
                     "até o fim no cartão SD: o arquivo está danificado ou incompleto.\n"
                     "Copie esse arquivo de novo para o cartão (ou gere o jogo de novo).",
                     "%s could not be read\n"
                     "to its end on the SD card: the file is damaged or incomplete.\n"
                     "Copy that file to the card again (or make the game again).",
                     "No se pudo leer %s\n"
                     "hasta el final en la tarjeta SD: el archivo está dañado o incompleto.\n"
                     "Copia ese archivo de nuevo a la tarjeta (o genera el juego de nuevo)."),
             rel);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[FILE] WAD danificado: %s, %zu de %zu bytes em %llu (errno %d): o jogo espera nesta leitura (aviso na tela)\n",
                f->host, got, want, (unsigned long long)at, err);
        gow3_log_flush();
    }
    for (;;) {
        ui_notice_show(gow3_tr("Arquivo do jogo danificado", "Damaged game file", "Archivo del juego dañado"), text, 120);
        svcSleepThread(120000000000ULL);
    }
}

/* Reads release the HLE lock: other cores keep running HLE calls while the SD card works */
typedef struct {
    GFile *f;
    void *dst;
    size_t want;
    off_t at;     /* pread: the offset; read: -1 */
    size_t got;
    int seek_err;
} ReadJob;

/* On the IO thread (hle_offload) */
static void read_job(void *arg) {
    ReadJob *j = (ReadJob*)arg;
    mutexLock(&j->f->io);
    if (j->f->z) {
        /* A306: a compressed WAD: its blocks unpacked by the CPU into the destination */
        lazy_mem_commit_range(j->dst, j->want);
        const uint64_t at = j->at >= 0 ? (uint64_t)j->at : j->f->zpos;
        j->got = wad_zread(j->f, j->dst, j->want, at);
        for (int tries = 0; j->got < j->want && at + j->got < wadz_size(j->f->z); tries++) {
            const int err = errno;
            if (g_gow3_log_file) {
                static uint32_t s_zerr;
                if (s_zerr++ < 64)
                    fprintf(g_gow3_log_file, "[FILE] ERRO no WAD compactado %s: %zu de %zu bytes em %llu (errno %d)%s\n", j->f->host,
                            j->got, j->want, (unsigned long long)at, err, tries < 3 ? ", lendo de novo" : "");
            }
            if (tries == 3) wad_damaged(j->f, at, j->got, j->want, err); /* does not return */
            svcSleepThread(100000000ULL);
            j->got += wad_zread(j->f, (uint8_t *)j->dst + j->got, j->want - j->got, at + j->got);
        }
        if (j->at < 0) j->f->zpos = at + j->got;
        mutexUnlock(&j->f->io);
        return;
    }
    long saved = 0;
    if (j->at >= 0) {
        saved = ftell(j->f->fp);
        j->seek_err = fseeko(j->f->fp, j->at, SEEK_SET) ? errno : 0;
    }
    lazy_mem_commit_range(j->dst, j->want);
    const long start = j->seek_err ? -1 : ftell(j->f->fp);
    j->got = j->seek_err ? 0 : fread(j->dst, 1, j->want, j->f->fp);
    if (!j->seek_err && j->got < j->want && ferror(j->f->fp)) {
        /* the kernel refused the destination (memory on demand, as stack or code memory, that
         * the FS IPC could not map): the rest through a heap buffer, copied by the CPU. Before,
         * the read came back short in silence and the WAD loader left its texture descriptors
         * half done (log 144: menu with offsets as addresses, enemies black). */
        const int err = errno;
        const size_t direct = j->got;
        clearerr(j->f->fp);
        fseeko(j->f->fp, (off_t)start + (off_t)j->got, SEEK_SET);
        enum { BOUNCE = 1u << 20 };
        uint8_t *tmp = (uint8_t *)malloc(BOUNCE);
        while (tmp && j->got < j->want) {
            const size_t want = j->want - j->got < BOUNCE ? j->want - j->got : BOUNCE;
            const size_t n = fread(tmp, 1, want, j->f->fp);
            memcpy((uint8_t *)j->dst + j->got, tmp, n);
            j->got += n;
            if (n < want) break;
        }
        free(tmp);
        if (j->got < j->want && ferror(j->f->fp) && is_game_wad(j->f->guest)) /* A333 */
            wad_damaged(j->f, (uint64_t)start, j->got, j->want, errno);
        s_read_retries++;
        if (g_gow3_log_file && s_read_retries <= 64)
            fprintf(g_gow3_log_file, "[FILE] leitura direta recusada (errno %d) em %p, %zu de %zu bytes de %s: refeita por buffer -> %zu bytes%s\n",
                    err, j->dst, direct, j->want, j->f->host, j->got, lazy_mem_contains(j->dst) ? " (memoria sob demanda)" : "");
    }
    if (j->at >= 0) fseek(j->f->fp, saved, SEEK_SET);
    mutexUnlock(&j->f->io);
}

/* Music streams (the .XVAG files in EXEC/SOUNDS/STREAMS_PS4/MUSIC): bytes read from each open one, in the log every
   10 s while one is read. Players hear two tracks at once in several places (PENDENCIAS item 2), and the files of a
   loop and of the track that replaces it stay open together until the next level: a loop still read is still playing. */
static uint64_t s_music_tick;
static void music_read(GFile *f, size_t n) {
    if (!f->music || !n) return;
    __atomic_add_fetch(&f->music_bytes, n, __ATOMIC_RELAXED);
    const uint64_t now = armGetSystemTick();
    uint64_t last = __atomic_load_n(&s_music_tick, __ATOMIC_RELAXED);
    if (last && now - last < armNsToTicks(10000000000ULL)) return;
    if (!__atomic_compare_exchange_n(&s_music_tick, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || !last) return;
    char line[600] = "";
    size_t m = 0;
    for (int i = 3; i < MAX_FILES && m < sizeof(line) - 64; i++) {
        GFile *g = &s_files[i];
        if (g->used != 1 || !g->music) continue;
        const unsigned long long kb = __atomic_exchange_n(&g->music_bytes, 0, __ATOMIC_RELAXED) >> 10;
        const char *name = strrchr(g->guest, '/');
        name = name ? name + 1 : g->guest;
        m += (size_t)snprintf(line + m, sizeof(line) - m, " %.*s %llu KB;", (int)strcspn(name, "."), name, kb);
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[MUSICA] lido em %.1f s:%s\n", (double)armTicksToNs(now - last) * 1e-9, line);
        gow3_log_flush();
    }
}

static uint64_t k_read(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f || !f->fp) return SCE_ERR(9);
    ReadJob j = {f, (void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx, -1, 0, 0};
    hle_offload(read_job, &j);
    size_t n = j.got;
    s_reads++; s_bytes += n;
    music_read(f, n);
    log_big_read(f, ctx->rdx, n, j.dst, f->z ? (int64_t)(f->zpos - n) : -1);
    return n;
}

static uint64_t k_pread(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f || !f->fp) return SCE_ERR(9);
    ReadJob j = {f, (void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx, (off_t)ctx->rcx, 0, 0};
    hle_offload(read_job, &j);
    size_t n = j.got;
    if (j.seek_err) return sce_error(j.seek_err);
    s_reads++; s_bytes += n;
    music_read(f, n);
    log_big_read(f, ctx->rdx, n, j.dst, (int64_t)ctx->rcx);
    return n;
}

static uint64_t k_write(X64Ctx *ctx) {
    int fd = (int)ctx->rdi;
    if (fd == 1 || fd == 2) {
        if (g_gow3_log_file) { fwrite((const void*)(uintptr_t)ctx->rsi, 1, (size_t)ctx->rdx, g_gow3_log_file); gow3_log_flush(); }
        return ctx->rdx;
    }
    GFile *f = file_of(fd);
    if (!f || !f->fp) return SCE_ERR(9);
    return fwrite((const void*)(uintptr_t)ctx->rsi, 1, (size_t)ctx->rdx, f->fp);
}

static uint64_t k_pwrite(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f || !f->fp) return SCE_ERR(9);
    long saved = ftell(f->fp);
    if (fseeko(f->fp, (off_t)ctx->rcx, SEEK_SET)) return sce_error(errno);
    size_t n = fwrite((const void*)(uintptr_t)ctx->rsi, 1, (size_t)ctx->rdx, f->fp);
    fseek(f->fp, saved, SEEK_SET);
    return n;
}

static uint64_t k_lseek(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    int64_t offset = (int64_t)ctx->rsi;
    int whence = (int)ctx->rdx;
    if (!f) return SCE_ERR(9);
    if (whence < 0 || whence > 2) return SCE_ERR(22);
    if (!f->fp) {
        if (whence == 0 && offset >= 0) { f->position = (size_t)offset; return (uint64_t)offset; }
        return SCE_ERR(22);
    }
    mutexLock(&f->io);
    if (f->z) {
        /* A306: the position in the plain bytes */
        const int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->zpos : (int64_t)wadz_size(f->z);
        const int64_t to = base + offset;
        if (to >= 0) f->zpos = (uint64_t)to;
        mutexUnlock(&f->io);
        return to < 0 ? SCE_ERR(22) : (uint64_t)to;
    }
    int err = fseeko(f->fp, (off_t)offset, whence) ? errno : 0;
    uint64_t pos = (uint64_t)ftello(f->fp);
    mutexUnlock(&f->io);
    return err ? sce_error(err) : pos;
}

static uint64_t k_stat(X64Ctx *ctx) {
    const char *guest = (const char*)(uintptr_t)ctx->rdi;
    GuestStat *out = (GuestStat*)(uintptr_t)ctx->rsi;
    char path[512];
    int e = translate(guest, path, sizeof(path));
    if (e) return sce_error(e);
    if (!out) return SCE_ERR(14);
    struct stat st;
    int err = 0;
    if (stat_off(path, &st, &err)) return sce_error(err);
    if (S_ISREG(st.st_mode) && is_wad(path)) {
        /* A306: a compressed WAD shows its plain size */
        const uint64_t plain = wad_plain_size(path);
        if (plain) st.st_size = (off_t)plain, st.st_blocks = (blkcnt_t)((plain + 511) / 512);
    }
    convert_stat(&st, out);
    return 0;
}

static uint64_t k_fstat(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    GuestStat *out = (GuestStat*)(uintptr_t)ctx->rsi;
    if (!f) return SCE_ERR(9);
    if (!out) return SCE_ERR(14);
    struct stat st;
    if (stat(f->host, &st)) return sce_error(errno);
    if (f->z) st.st_size = (off_t)wadz_size(f->z), st.st_blocks = (blkcnt_t)((wadz_size(f->z) + 511) / 512);
    convert_stat(&st, out);
    return 0;
}

static uint64_t k_fsync(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f) return SCE_ERR(9);
    if (f->fp) fflush(f->fp);
    fsdevCommitDevice("sdmc");
    return 0;
}

/* sceKernelGetdirentries(fd, buf, nbytes, basep): FreeBSD dirent records */
static uint64_t k_getdents(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    char *buffer = (char*)(uintptr_t)ctx->rsi;
    uint64_t size = ctx->rdx;
    int64_t *basep = (int64_t*)(uintptr_t)ctx->rcx;
    if (!f) return SCE_ERR(9);
    if (f->fp) return SCE_ERR(22);
    if (!buffer) return SCE_ERR(14);
    if (size < 512) return SCE_ERR(22);
    if (basep) *basep = (int64_t)f->position;
    uint64_t written = 0;
    while (f->position < f->count) {
        const char *name = f->names[f->position];
        size_t n = strlen(name);
        if (n > 255) n = 255;
        uint16_t reclen = (uint16_t)((8 + n + 1 + 7) & ~(size_t)7);
        if (written + reclen > size) break;
        char *p = buffer + written;
        memset(p, 0, reclen);
        uint32_t ino = (uint32_t)f->position + 1;
        memcpy(p, &ino, 4);
        memcpy(p + 4, &reclen, 2);
        p[6] = (char)f->types[f->position];
        p[7] = (char)n;
        memcpy(p + 8, name, n);
        written += reclen;
        f->position++;
    }
    return written;
}

static uint64_t path_op(X64Ctx *ctx, int op) {
    const char *guest = (const char*)(uintptr_t)ctx->rdi;
    if (!guest) return SCE_ERR(14);
    if (game_path(guest)) return SCE_ERR(30);
    ensure_user_dirs();
    char path[512];
    int e = translate(guest, path, sizeof(path));
    if (e) return sce_error(e);
    int r = op == 0 ? mkdir(path, 0755) : op == 1 ? rmdir(path) : unlink(path);
    return r ? sce_error(errno) : 0;
}
static uint64_t k_mkdir(X64Ctx *ctx) { return path_op(ctx, 0); }
static uint64_t k_rmdir(X64Ctx *ctx) { return path_op(ctx, 1); }
static uint64_t k_unlink(X64Ctx *ctx) { return path_op(ctx, 2); }

static uint64_t k_rename(X64Ctx *ctx) {
    const char *from = (const char*)(uintptr_t)ctx->rdi, *to = (const char*)(uintptr_t)ctx->rsi;
    if (!from || !to) return SCE_ERR(14);
    if (game_path(from) || game_path(to)) return SCE_ERR(30);
    char a[512], b[512];
    int e = translate(from, a, sizeof(a));
    if (!e) e = translate(to, b, sizeof(b));
    if (e) return sce_error(e);
    remove(b);
    return rename(a, b) ? sce_error(errno) : 0;
}

static uint64_t k_ftruncate(X64Ctx *ctx) {
    GFile *f = file_of((int)ctx->rdi);
    if (!f || !f->fp) return SCE_ERR(9);
    fflush(f->fp);
    return ftruncate(fileno(f->fp), (off_t)ctx->rsi) ? sce_error(errno) : 0;
}
static uint64_t k_truncate(X64Ctx *ctx) {
    const char *guest = (const char*)(uintptr_t)ctx->rdi;
    if (!guest) return SCE_ERR(14);
    if (game_path(guest)) return SCE_ERR(30);
    char path[512];
    int e = translate(guest, path, sizeof(path));
    if (e) return sce_error(e);
    return truncate(path, (off_t)ctx->rsi) ? sce_error(errno) : 0;
}

static uint64_t k_error(X64Ctx *ctx) { (void)ctx; return (uint64_t)(uintptr_t)hle_thread_errno(); }

/* Clocks: CLOCK_REALTIME(0) follows the host clock, monotonic clocks the system tick */
static void now_timespec(int clock_id, GuestTimespec *ts) {
    uint64_t ns = armTicksToNs(armGetSystemTick());
    if (clock_id == 0) {
        static uint64_t s_epoch_ns;
        if (!s_epoch_ns) s_epoch_ns = (uint64_t)time(NULL) * 1000000000ULL - ns;
        ns += s_epoch_ns;
    }
    ts->sec = (int64_t)(ns / 1000000000ULL);
    ts->nsec = (int64_t)(ns % 1000000000ULL);
}
static uint64_t k_clock_gettime(X64Ctx *ctx) {
    GuestTimespec *ts = (GuestTimespec*)(uintptr_t)ctx->rsi;
    if (!ts) return SCE_ERR(14);
    now_timespec((int)ctx->rdi, ts);
    return 0;
}
static uint64_t k_gettimeofday(X64Ctx *ctx) {
    int64_t *tv = (int64_t*)(uintptr_t)ctx->rdi;
    if (!tv) return SCE_ERR(14);
    GuestTimespec ts;
    now_timespec(0, &ts);
    tv[0] = ts.sec;
    tv[1] = ts.nsec / 1000;
    return 0;
}

static uint64_t ok(X64Ctx *ctx) { (void)ctx; return 0; }

const HleExport g_hle_file_exports[] = {
    {"1G3lF1Gg1k8#libkernel", k_open},
    {"UK2Tl2DWUns#libkernel", k_close},
    {"Cg4srZ6TKbU#libkernel", k_read},
    {"+r3rMFwItV4#libkernel", k_pread},
    {"4wSze92BhLI#libkernel", k_write},
    {"nKWi-N2HBV4#libkernel", k_pwrite},
    {"oib76F-12fk#libkernel", k_lseek},
    {"eV9wAD2riIA#libkernel", k_stat},
    {"kBwCPsYX-m4#libkernel", k_fstat},
    {"fTx66l5iWIA#libkernel", k_fsync},
    {"taRWhTJFTgE#libkernel", k_getdents},
    {"1-LFLmRFxxM#libkernel", k_mkdir},
    {"naInUjYt3so#libkernel", k_rmdir},
    {"AUXVxWeJU-A#libkernel", k_unlink},
    {"52NcYU9+lEo#libkernel", k_rename},
    {"VW3TVZiM4-E#libkernel", k_ftruncate},
    {"WlyEA-sLDf0#libkernel", k_truncate},
    {"9BcDykPmo1I#libkernel", k_error},
    {"QBi7HCK03hw#libkernel", k_clock_gettime},
    {"ejekcaNQNq0#libkernel", k_gettimeofday},
};
const uint64_t g_hle_file_export_count = sizeof(g_hle_file_exports) / sizeof(g_hle_file_exports[0]);
