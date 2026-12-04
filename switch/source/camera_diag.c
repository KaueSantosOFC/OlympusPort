/* A270: the active camera measured every frame, to find why it jumps instead of following Kratos smoothly (the 2nd
 * mini boss, POS400, walking to the edge of the framing; the PS4 follows smoothly, and none of our speed-ups is the
 * cause: the safe-mode run jumped the same).
 *
 * The camera manager (IMG+0x44bf68, f_0xc0020, the photo mode's start) holds the active camera at +0x10; its 4x4
 * world matrix is at +0x40, or the copy at +0x90 when the short at +0x80 is not -1 (row 3 = position, row 2 = the axis
 * it looks along). Kratos: *(IMG+0x44c098)+0x18 (GOW3rehooked's MainActor), matrix rows at +0x70 (+0xa0 = position).
 *
 * Every 300 flips the log has the camera's motion per frame, its spikes (a frame that moved >= 3x both neighbours) and
 * its switches to another camera object; live_cmd "camlog 1" also writes every frame to sdmc:/switch/gow3/camlog.bin
 * (tools/camlog.py reads it), "camlog 0" writes what is buffered and stops.
 *
 * A272: the last CAMRING frames are always kept (a ring, ~13 s at 30 fps). The settings menu freezes it while open
 * and its "Camera" item writes it to sdmc:/switch/gow3/diagnostico/camera_<time>.bin, so a player who sees the camera
 * misbehave opens the menu and saves what led to it. Each record also has the camera the manager selected
 * (f_0x3d9e0: its name at +0x218, the one before at +0x250), the candidates it chose from (DAT_0044bf40: the camera
 * zones around Kratos, FUN_00158bc0, and the cameras scripts asked for, DAT_0044bf50) and the sticks. */
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <time.h>
#include <sys/stat.h>
#include "../include/x64ctx.h"

int gow3_guest_data_at(uint64_t addr, uint64_t size); /* lazy_mem.c */

typedef struct {
    uint32_t frame, ms;
    uint64_t cam_obj;
    float cam[3], kratos[3], look[3];
    uint32_t flags; /* bit 0: matrix from the copy at +0x90, bit 1: Kratos read */
    uint32_t step_ticks; /* the engine's last frame step in TSC ticks (+0x1a77f40, low 32 bits): unchanged = no step ran */
    float dt;            /* the dt it applied (+0x3cdca0), seconds */
    /* the blend (f_0x3e500): the manager's weighted list at +0x160 (next at +0, camera node at +0x20, weight at +0x28)
     * and its transition queue at +0x170 (time +0x30 of duration +0x2c) */
    float fov;           /* **(cam+0x138) */
    uint32_t nblend;     /* entries in the +0x160 list */
    uint64_t node0, node1;
    float w0, w1;
    float p0[10];        /* node0 +0xa0..+0xc4: the parameters its update solves (angles, distance, target) */
    float nfov0, nd4;    /* node0 +0xd0 (its fov), +0xd4 */
    uint32_t def0;       /* node0's definition flags: *(*(node+0xf0)+0x30)+0x90 (which update path, f_0x45d10) */
    float q_t, q_dur;    /* the transition queue's head */
    uint32_t pad;
    /* v2 (A272) */
    char sel[32], prev[32]; /* the selected camera's name (mgr+0x218) and the one before (mgr+0x250) */
    uint32_t ncand, nreq;   /* entries in the candidate list (DAT_0044bf40) and the script requests (DAT_0044bf50) */
    struct {
        char name[24];
        int32_t prio; /* candidates: the priority (+0x20); requests: the references (+0x54) */
        float weight; /* candidates: +0x24; requests: +0x50 */
    } cand[4], req[2];
    float p1[10];       /* node1 +0xa0..+0xc4 */
    int32_t stick[4];   /* left x, y and right x, y as the pad read them (-32767..32767, y up) */
    uint64_t buttons;   /* switch buttons held */
} CamRec;
_Static_assert(sizeof(CamRec) == 488, "camlog.py reads 488-byte records after the CAM2 header");

#define CAMLOG_PATH "sdmc:/switch/gow3/camlog.bin"
#define CAMRING 400      /* frames kept: ~13 s at 30 fps */
#define CAMLOG_CHUNK 256 /* camlog 1 writes every this many frames */
static CamRec s_ring[CAMRING];
static uint32_t s_seq;      /* records ever made: the next goes to s_ring[s_seq % CAMRING] */
static uint32_t s_log_from; /* camlog 1: the first record not yet written */
static volatile int s_frozen; /* the settings menu is open: the ring keeps what led to it */
static volatile int s_cmd = -1; /* camlog request, applied by the flip */
static int s_logging;
void hle_pad_sticks(int32_t out[4], uint64_t *held); /* hle_pad.c */

static struct {
    uint32_t frames, spikes, switches, kratos_frames;
    float sum, max, ksum, kmax;
} s_win;
static uint64_t s_last_cam, s_ok_mgr, s_ok_cam, s_ok_table, s_ok_actor;
static float s_last_pos[3], s_last_k[3], s_d[2];
static int s_have, s_have_k;
static uint32_t s_frame;
static uint64_t s_t0;

static int valid(uint64_t addr, uint64_t size, uint64_t *ok) {
    if (addr < 0x10000) return 0;
    if (*ok == addr) return 1;
    if (!gow3_guest_data_at(addr, size)) return 0;
    *ok = addr;
    return 1;
}

static float dist3(const float *a, const float *b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x * x + y * y + z * z);
}

/* records [from, to) of the ring, in order (the caller keeps to - from <= CAMRING) */
static void write_records(FILE *f, uint32_t from, uint32_t to) {
    while (from != to) {
        const uint32_t i = from % CAMRING;
        uint32_t n = to - from;
        if (n > CAMRING - i) n = CAMRING - i;
        fwrite(&s_ring[i], sizeof(CamRec), n, f);
        from += n;
    }
}

static void write_header(FILE *f) {
    const uint32_t h[2] = {0x324d4143u /* "CAM2" */, (uint32_t)sizeof(CamRec)};
    fwrite(h, sizeof(h), 1, f);
}

static void flush_log(void) {
    if (s_log_from == s_seq) return;
    if (s_seq - s_log_from > CAMRING) s_log_from = s_seq - CAMRING; /* lost (frozen ring, should not happen) */
    FILE *f = fopen(CAMLOG_PATH, "ab");
    if (f) {
        write_records(f, s_log_from, s_seq);
        fclose(f);
    }
    s_log_from = s_seq;
}

void camera_diag_cmd(int on) { s_cmd = on != 0; }

void camera_diag_freeze(int on) { s_frozen = on != 0; }

/* The settings menu's "Camera" item: the ring (frozen while the menu is open) to the diagnostic folder */
int camera_diag_save(char *name, size_t size) {
    const uint32_t to = s_seq, from = to > CAMRING ? to - CAMRING : 0;
    if (to == from) return 0;
    mkdir("sdmc:/switch/gow3/diagnostico", 0777);
    const time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(name, size, "sdmc:/switch/gow3/diagnostico/camera_%04d%02d%02d_%02d%02d%02d.bin", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    FILE *f = fopen(name, "wb");
    if (!f) return -1;
    write_header(f);
    write_records(f, from, to);
    fclose(f);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[CAMERA] %u quadros gravados em %s\n", to - from, name);
        gow3_log_flush();
    }
    return (int)(to - from);
}

/* The watch (WATCH=1 builds): live_cmd "vigia cam <offset> <len>" watches the active camera object from +offset,
 * "vigia 0x<addr> <len>" any range, "vigia 0" stops. Every access in it is counted by x86 RVA; a change of the watched
 * bytes seen at an access is credited to the access before it (the store that made it: the address is checked before
 * the store runs). Every 300 flips the log lists the writers and the most frequent readers. */
static volatile int s_watch_req;           /* 1: set from s_watch_* below, 2: stop */
static volatile uint64_t s_watch_addr, s_watch_off, s_watch_len_req;
static volatile int s_watch_cam; /* 0 absolute, 1 the active camera, 2 Kratos */
static uint64_t s_kratos;   /* the actor read by the last frame */
#ifdef X64_MEM_WATCH
uint64_t g_x64_watch_lo = ~0ull, g_x64_watch_len;
#define WATCH_SLOTS 1024
#define WATCH_MAX 256
typedef struct { uint32_t rva, reads, writes, last_write; uint16_t off_min, off_max; } WatchHit;
static uint32_t s_rare_lines;
static WatchHit s_hits[WATCH_SLOTS];
static uint8_t s_shadow[WATCH_MAX];
static uint32_t s_last_rva;
static uint16_t s_last_off;
static uint32_t s_hits_lost;

static WatchHit *watch_slot(uint32_t rva) {
    uint32_t h = (rva * 2654435761u) % WATCH_SLOTS;
    for (int i = 0; i < 16; i++, h = (h + 1) % WATCH_SLOTS) {
        if (s_hits[h].rva == rva) return &s_hits[h];
        if (!s_hits[h].rva) {
            s_hits[h].rva = rva;
            s_hits[h].off_min = 0xffff;
            return &s_hits[h];
        }
    }
    s_hits_lost++;
    return NULL;
}

static void note(WatchHit *w, uint16_t off) {
    if (off < w->off_min) w->off_min = off;
    if (off > w->off_max) w->off_max = off;
}

void x64_watch_hit(uint64_t addr, uint32_t rva) {
    const uint8_t *now = (const uint8_t *)(uintptr_t)g_x64_watch_lo;
    if (s_last_rva && memcmp(s_shadow, now, g_x64_watch_len)) {
        WatchHit *w = watch_slot(s_last_rva);
        if (w) {
            /* a writer not seen in the last 30 frames: logged with the frame (camlog.bin has the same numbers) */
            if (w->last_write + 30 < s_frame && s_rare_lines < 400 && g_gow3_log_file) {
                s_rare_lines++;
                fprintf(g_gow3_log_file, "[VIGIA] quadro %u: 0x%x escreveu em +0x%x%s\n", s_frame, s_last_rva, s_last_off,
                        w->last_write ? "" : " (primeira vez)");
            }
            w->writes++, note(w, s_last_off);
            w->last_write = s_frame;
        }
        memcpy(s_shadow, now, g_x64_watch_len);
    }
    WatchHit *w = watch_slot(rva);
    if (w) w->reads++, note(w, (uint16_t)(addr - g_x64_watch_lo));
    s_last_rva = rva;
    s_last_off = (uint16_t)(addr - g_x64_watch_lo);
}

static void watch_report(void) {
    if (!g_gow3_log_file || g_x64_watch_len == 0) return;
    fprintf(g_gow3_log_file, "[VIGIA] 0x%llx +%llu bytes, 300 quadros; escreveram (rva: vezes, faixa):",
            (unsigned long long)g_x64_watch_lo, (unsigned long long)g_x64_watch_len);
    for (int i = 0; i < WATCH_SLOTS; i++)
        if (s_hits[i].writes)
            fprintf(g_gow3_log_file, " 0x%x:%u[+0x%x..+0x%x]", s_hits[i].rva, s_hits[i].writes, s_hits[i].off_min,
                    s_hits[i].off_max);
    fprintf(g_gow3_log_file, "\n[VIGIA] acessos (rva: vezes, faixa):");
    for (int top = 0; top < 24; top++) {
        int best = -1;
        for (int i = 0; i < WATCH_SLOTS; i++)
            if (s_hits[i].reads && (best < 0 || s_hits[i].reads > s_hits[best].reads)) best = i;
        if (best < 0) break;
        fprintf(g_gow3_log_file, " 0x%x:%u[+0x%x..+0x%x]", s_hits[best].rva, s_hits[best].reads, s_hits[best].off_min,
                s_hits[best].off_max);
        s_hits[best].reads = 0;
    }
    fprintf(g_gow3_log_file, "%s\n", s_hits_lost ? " (tabela cheia: acessos perdidos)" : "");
    gow3_log_flush();
    for (int i = 0; i < WATCH_SLOTS; i++) s_hits[i].reads = s_hits[i].writes = 0, s_hits[i].off_min = 0xffff, s_hits[i].off_max = 0;
    s_hits_lost = 0;
}
#endif

/* "vigia cam <off> <len>" / "vigia 0x<addr> <len>" / "vigia 0" (gpu_gl.c) */
void camera_diag_watch(int on_cam, uint64_t addr_or_off, uint64_t len) {
    if (len == 0) {
        s_watch_req = 2;
        return;
    }
    s_watch_cam = on_cam;
    s_watch_off = addr_or_off;
    s_watch_addr = addr_or_off;
    s_watch_len_req = len;
    s_watch_req = 1;
}

static void watch_apply(uint64_t cam) {
    const int req = s_watch_req;
    if (!req) return;
    s_watch_req = 0;
#ifdef X64_MEM_WATCH
    g_x64_watch_len = 0;
    memset(s_hits, 0, sizeof(s_hits));
    s_last_rva = 0;
    if (req == 1) {
        const uint64_t len = s_watch_len_req > WATCH_MAX ? WATCH_MAX : s_watch_len_req;
        uint64_t base = s_watch_addr;
        if (s_watch_cam == 1) base = cam + s_watch_off;
        if (s_watch_cam == 2) base = s_kratos ? s_kratos + s_watch_off : 0;
        const uint64_t lo = base;
        if (lo >= 0x10000 && gow3_guest_data_at(lo, len)) {
            memcpy(s_shadow, (const void *)(uintptr_t)lo, len);
            g_x64_watch_lo = lo;
            g_x64_watch_len = len;
        }
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[VIGIA] %s 0x%llx +%llu\n", g_x64_watch_len ? "vigiando" : "parado",
                (unsigned long long)g_x64_watch_lo, (unsigned long long)g_x64_watch_len);
        gow3_log_flush();
    }
#else
    (void)cam;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[VIGIA] esta build nao tem o vigia (make STRICT=1 WATCH=1)\n");
        gow3_log_flush();
    }
#endif
}

static uint64_t s_ok_fov, s_ok_e[2], s_ok_n[2], s_ok_def, s_ok_q;

static void record_blend(CamRec *r, uint64_t mgr, uint64_t cam) {
    memset(&r->fov, 0, sizeof(CamRec) - offsetof(CamRec, fov));
    const uint64_t fp = *(volatile const uint64_t *)(cam + 0x138);
    if (valid(fp, 4, &s_ok_fov)) r->fov = *(volatile const float *)fp;
    if (!gow3_guest_data_at(mgr + 0x160, 0x18)) return;
    uint64_t e = *(volatile const uint64_t *)(mgr + 0x160);
    for (uint32_t i = 0; e >= 0x10000 && i < 16; i++) {
        if (!valid(e, 0x30, &s_ok_e[i ? 1 : 0])) break;
        r->nblend++;
        const uint64_t node = *(volatile const uint64_t *)(e + 0x20);
        const float w = *(volatile const float *)(e + 0x28);
        if (i < 2) {
            if (i == 0) r->node0 = node, r->w0 = w;
            else r->node1 = node, r->w1 = w;
        }
        if (i == 0 && valid(node, 0x100, &s_ok_n[0])) {
            memcpy(r->p0, (const void *)(uintptr_t)(node + 0xa0), sizeof(r->p0));
            r->nfov0 = *(volatile const float *)(node + 0xd0);
            r->nd4 = *(volatile const float *)(node + 0xd4);
            const uint64_t a = *(volatile const uint64_t *)(node + 0xf0);
            if (valid(a, 0x38, &s_ok_n[1])) {
                const uint64_t d = *(volatile const uint64_t *)(a + 0x30);
                if (valid(d, 0x94, &s_ok_def)) r->def0 = *(volatile const uint32_t *)(d + 0x90);
            }
        }
        e = *(volatile const uint64_t *)e;
    }
    const uint64_t q = *(volatile const uint64_t *)(mgr + 0x170);
    if (valid(q, 0x40, &s_ok_q)) r->q_t = *(volatile const float *)(q + 0x30), r->q_dur = *(volatile const float *)(q + 0x2c);
}

static void copy_name(char *dst, size_t n, uint64_t src) {
    memset(dst, 0, n);
    if (!gow3_guest_data_at(src, n - 1)) return;
    for (size_t i = 0; i + 1 < n; i++) {
        const char c = *(volatile const char *)(uintptr_t)(src + i);
        if (!c) break;
        dst[i] = c;
    }
}

/* the selected camera, the candidates and the script requests (f_0x3d9e0, f_0x3ced0, f_0x3ba50) */
static void record_names(CamRec *r, uintptr_t img, uint64_t mgr) {
    memset(r->sel, 0, sizeof(CamRec) - offsetof(CamRec, sel));
    if (gow3_guest_data_at(mgr + 0x218, 0x70)) {
        copy_name(r->sel, sizeof(r->sel), mgr + 0x218);
        copy_name(r->prev, sizeof(r->prev), mgr + 0x250);
    }
    uint64_t e = *(volatile const uint64_t *)(img + 0x44bf40);
    for (uint32_t i = 0; e >= 0x10000 && i < 16 && gow3_guest_data_at(e, 0x28); i++) {
        if (i < 4) {
            const uint64_t cam = *(volatile const uint64_t *)(e + 0x10);
            if (cam >= 0x10000 && gow3_guest_data_at(cam + 0x30, 8))
                copy_name(r->cand[i].name, sizeof(r->cand[i].name), *(volatile const uint64_t *)(cam + 0x30) + 0xf0);
            r->cand[i].prio = *(volatile const int32_t *)(e + 0x20);
            r->cand[i].weight = *(volatile const float *)(e + 0x24);
        }
        r->ncand++;
        e = *(volatile const uint64_t *)e;
    }
    e = *(volatile const uint64_t *)(img + 0x44bf50);
    for (uint32_t i = 0; e >= 0x10000 && i < 16 && gow3_guest_data_at(e, 0x58); i++) {
        if (i < 2) {
            copy_name(r->req[i].name, sizeof(r->req[i].name), e + 0x10);
            r->req[i].prio = *(volatile const int32_t *)(e + 0x54);
            r->req[i].weight = *(volatile const float *)(e + 0x50);
        }
        r->nreq++;
        e = *(volatile const uint64_t *)e;
    }
    if (r->node1 >= 0x10000 && gow3_guest_data_at(r->node1 + 0xa0, sizeof(r->p1)))
        memcpy(r->p1, (const void *)(uintptr_t)(r->node1 + 0xa0), sizeof(r->p1));
    hle_pad_sticks(r->stick, &r->buttons);
}

void camera_diag_frame(uintptr_t img) {
    const int cmd = s_cmd;
    if (cmd >= 0) {
        s_cmd = -1;
        if (cmd && !s_logging) {
            FILE *f = fopen(CAMLOG_PATH, "wb");
            if (f) {
                write_header(f);
                fclose(f);
            }
            s_log_from = s_seq;
        }
        if (!cmd && s_logging) flush_log();
        s_logging = cmd;
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[CAMERA] registro por quadro %s (%s)\n", cmd ? "ligado" : "desligado", CAMLOG_PATH);
            gow3_log_flush();
        }
    }
    if (!s_t0) s_t0 = armGetSystemTick();
    s_frame++;
    const uint64_t mgr = *(volatile const uint64_t *)(img + 0x44bf68);
    if (!valid(mgr, 0x18, &s_ok_mgr)) return;
    const uint64_t cam = *(volatile const uint64_t *)(mgr + 0x10);
    if (!valid(cam, 0xd0, &s_ok_cam)) return;
    watch_apply(cam);
    const int copy = *(volatile const int16_t *)(cam + 0x80) != -1;
    const float *m = (const float *)(uintptr_t)(cam + (copy ? 0x90 : 0x40));
    float pos[3] = {m[12], m[13], m[14]};
    float k[3] = {0, 0, 0};
    int have_k = 0;
    const uint64_t table = *(volatile const uint64_t *)(img + 0x44c098);
    if (valid(table, 0x20, &s_ok_table)) {
        const uint64_t actor = *(volatile const uint64_t *)(table + 0x18);
        if (valid(actor, 0xb0, &s_ok_actor)) {
            s_kratos = actor;
            const float *a = (const float *)(uintptr_t)(actor + 0xa0);
            k[0] = a[0], k[1] = a[1], k[2] = a[2];
            have_k = 1;
        }
    }

    if (cam != s_last_cam) {
        if (s_last_cam) s_win.switches++;
        s_have = 0;
    } else {
        const float d = dist3(pos, s_last_pos);
        s_win.sum += d;
        if (d > s_win.max) s_win.max = d;
        /* the frame before this one, against its two neighbours */
        if (s_have >= 2 && s_d[1] > 1e-4f && s_d[1] >= 3.0f * fmaxf(s_d[0], d)) s_win.spikes++;
        s_d[0] = s_d[1];
        s_d[1] = d;
        if (s_have < 2) s_have++;
    }
    if (have_k && s_have_k) {
        const float dk = dist3(k, s_last_k);
        s_win.ksum += dk;
        if (dk > s_win.kmax) s_win.kmax = dk;
        s_win.kratos_frames++;
    }
    s_have_k = have_k;
    memcpy(s_last_pos, pos, sizeof(pos));
    memcpy(s_last_k, k, sizeof(k));
    s_last_cam = cam;
    s_win.frames++;

    if (!s_frozen) {
        CamRec *r = &s_ring[s_seq % CAMRING];
        r->frame = s_frame;
        r->ms = (uint32_t)(armTicksToNs(armGetSystemTick() - s_t0) / 1000000);
        r->cam_obj = cam;
        memcpy(r->cam, pos, sizeof(pos));
        memcpy(r->kratos, k, sizeof(k));
        r->look[0] = m[8], r->look[1] = m[9], r->look[2] = m[10];
        r->flags = (uint32_t)copy | (uint32_t)have_k << 1;
        r->step_ticks = (uint32_t)*(volatile const uint64_t *)(img + 0x1a77f40);
        r->dt = *(volatile const float *)(img + 0x3cdca0);
        record_blend(r, mgr, cam);
        record_names(r, img, mgr);
        s_seq++;
        if (s_logging && s_seq - s_log_from >= CAMLOG_CHUNK) flush_log();
    }

    if (s_win.frames < 300) return;
#ifdef X64_MEM_WATCH
    watch_report();
#endif
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file,
                "[CAMERA] 300 quadros: andou media %.4f max %.4f por quadro, %u picos (>= 3x os vizinhos), %u trocas de "
                "camera; Kratos media %.4f max %.4f; camera 0x%llx em (%.2f, %.2f, %.2f)%s\n",
                s_win.sum / (float)s_win.frames, s_win.max, s_win.spikes, s_win.switches,
                s_win.kratos_frames ? s_win.ksum / (float)s_win.kratos_frames : 0.0f, s_win.kmax,
                (unsigned long long)cam, pos[0], pos[1], pos[2], copy ? " (copia +0x90)" : "");
        gow3_log_flush();
    }
    memset(&s_win, 0, sizeof(s_win));
}
