/* wadz_pack [-j threads] [-n level] <list> (A306): the game's WADs compressed for the SD card, in the format of
 * switch/source/wadz.c (read by the game and by [Y] on the console). <list>: one "plain WAD<TAB>output" per line.
 * Each output is written as OUTPUT.tmp, read back and checked against the hash of the plain bytes, then renamed:
 * an output that exists is whole. Run by scripts/pacote.py (step jogo) in the generator's container.
 * Build: gcc -O2 -Ithird_party/lz4 tools/wadz/wadz_pack.c switch/source/wadz.c third_party/lz4/lz4.c
 *        third_party/lz4/lz4hc.c -lpthread */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../../switch/include/wadz.h"

typedef struct {
    char *src, *dst;
    uint64_t size;
} Job;
typedef struct {
    pthread_t thread;
    uint64_t last;
} Worker;

static Job *s_jobs;
static int s_count, s_level = 6;
static int s_next, s_failed, s_done, s_exited;
static uint64_t s_work, s_before, s_after; /* s_work: plain bytes through compress + check (2 x size each) */

static int progress(void *user, uint64_t done, uint64_t total) {
    (void)total;
    Worker *w = user;
    if (done > w->last) __atomic_add_fetch(&s_work, done - w->last, __ATOMIC_RELAXED), w->last = done;
    return 1;
}

static void finish_phase(Worker *w, uint64_t size) {
    __atomic_add_fetch(&s_work, size - (w->last < size ? w->last : size), __ATOMIC_RELAXED);
    w->last = 0;
}

static void *worker(void *arg) {
    Worker *w = arg;
    for (;;) {
        const int i = __atomic_fetch_add(&s_next, 1, __ATOMIC_RELAXED);
        if (i >= s_count) break;
        const Job *j = &s_jobs[i];
        char *tmp = malloc(strlen(j->dst) + 5);
        sprintf(tmp, "%s.tmp", j->dst);
        w->last = 0;
        int ok = wadz_compress(j->src, tmp, s_level, progress, w) == 0;
        finish_phase(w, j->size);
        ok = ok && wadz_verify(tmp, j->src, progress, w) == 0;
        finish_phase(w, j->size);
        struct stat st;
        ok = ok && stat(tmp, &st) == 0 && rename(tmp, j->dst) == 0;
        if (ok) {
            __atomic_add_fetch(&s_before, j->size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s_after, (uint64_t)st.st_size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s_done, 1, __ATOMIC_RELAXED);
        } else {
            remove(tmp);
            __atomic_add_fetch(&s_failed, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "wadz: ERRO em %s\n", j->src);
        }
        free(tmp);
    }
    __atomic_add_fetch(&s_exited, 1, __ATOMIC_RELEASE);
    return NULL;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    int threads = (int)sysconf(_SC_NPROCESSORS_ONLN), opt;
    while ((opt = getopt(argc, argv, "j:n:")) != -1) {
        if (opt == 'j') threads = atoi(optarg);
        else if (opt == 'n') s_level = atoi(optarg);
        else return 2;
    }
    if (optind >= argc) return fprintf(stderr, "uso: wadz_pack [-j threads] [-n nivel] <lista: wad<TAB>saida por linha>\n"), 2;
    FILE *lf = fopen(argv[optind], "r");
    if (!lf) return perror(argv[optind]), 2;
    char line[8192];
    int cap = 0;
    uint64_t total = 0;
    while (fgets(line, sizeof(line), lf)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        struct stat st;
        if (stat(line, &st)) return perror(line), 1;
        if (s_count == cap) s_jobs = realloc(s_jobs, (size_t)(cap = cap ? cap * 2 : 256) * sizeof(Job));
        s_jobs[s_count++] = (Job){strdup(line), strdup(tab + 1), (uint64_t)st.st_size};
        total += (uint64_t)st.st_size;
    }
    fclose(lf);
    if (threads < 1) threads = 1;
    if (threads > s_count) threads = s_count;
    printf("wadz: %d WADs, %.2f GB, %d threads, nivel %d\n", s_count, total / 1e9, threads, s_level);
    fflush(stdout);
    Worker *w = calloc((size_t)(threads ? threads : 1), sizeof(Worker));
    const double t0 = now();
    for (int i = 0; i < threads; i++) pthread_create(&w[i].thread, NULL, worker, &w[i]);
    double shown = t0;
    while (__atomic_load_n(&s_exited, __ATOMIC_ACQUIRE) < threads) {
        usleep(200000);
        if (now() - shown >= 5.0) {
            shown = now();
            const double work = (double)__atomic_load_n(&s_work, __ATOMIC_RELAXED), all = 2.0 * (double)total;
            const double left = work > 0 ? (shown - t0) * (all - work) / work / 60.0 : 0;
            printf("    wadz: %d de %d WADs, %.1f de %.1f GB, faltam ~%.0f min\n", s_done + s_failed, s_count, work / 2e9,
                   total / 1e9, left);
            fflush(stdout);
        }
    }
    for (int i = 0; i < threads; i++) pthread_join(w[i].thread, NULL);
    printf("wadz: %d WADs, %.2f GB -> %.2f GB (%.1f%%), %d com erro, %.1f min\n", s_done, s_before / 1e9, s_after / 1e9,
           s_before ? 100.0 * (double)s_after / (double)s_before : 0, s_failed, (now() - t0) / 60);
    return s_failed != 0;
}
