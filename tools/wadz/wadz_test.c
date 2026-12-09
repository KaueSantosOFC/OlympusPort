/* PC test of switch/source/wadz.c (A306): wadz_test <level> <plain WAD> <output>: compresses, checks, then compares
 * random reads (and the game's 512 KB sequential reads) with the plain file; prints the ratio and the speeds */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../switch/include/wadz.h"

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv) {
    if (argc < 4) return fprintf(stderr, "uso: wadz_test <nivel> <wad> <saida>\n"), 2;
    const int level = atoi(argv[1]);
    double t = now();
    if (wadz_compress(argv[2], argv[3], level, NULL, NULL)) return puts("compactar: ERRO"), 1;
    const double tc = now() - t;
    t = now();
    if (wadz_verify(argv[3], argv[2], NULL, NULL)) return puts("conferir: ERRO"), 1;
    const double tv = now() - t;
    FILE *a = fopen(argv[2], "rb"), *b = fopen(argv[3], "rb");
    WadZ *z = wadz_attach(b);
    if (!a || !z) return puts("abrir: ERRO"), 1;
    const uint64_t size = wadz_size(z);
    fseeko(b, 0, SEEK_END);
    const uint64_t packed = (uint64_t)ftello(b);
    uint8_t *x = malloc(1 << 20), *y = malloc(1 << 20);
    srand(1234);
    int bad = 0;
    for (int i = 0; i < 4000 && size; i++) {
        const uint64_t at = ((uint64_t)rand() << 20 ^ (uint64_t)rand()) % size;
        size_t n = (size_t)(rand() % 3 == 0 ? rand() % 64 + 1 : rand() % (1 << 20)) + 1;
        if (i % 7 == 0) n = 1 << 20;
        fseeko(a, (off_t)at, SEEK_SET);
        const size_t na = fread(x, 1, n, a), nb = wadz_pread(z, y, n, at);
        if (na != nb || memcmp(x, y, na)) bad++;
    }
    /* the game's pattern: 512 KB pieces in order, and the whole file */
    for (uint64_t at = 0; at < size; at += 512 << 10) {
        fseeko(a, (off_t)at, SEEK_SET);
        const size_t na = fread(x, 1, 512 << 10, a), nb = wadz_pread(z, y, 512 << 10, at);
        if (na != nb || memcmp(x, y, na)) bad++;
    }
    t = now();
    for (uint64_t at = 0; at < size; at += 1 << 20) wadz_pread(z, y, 1 << 20, at);
    const double td = now() - t;
    printf("nivel %d: %.1f MB -> %.1f MB (%.1f%%), compacta %.1f MB/s, confere %.0f MB/s, descompacta %.0f MB/s, leituras erradas %d\n",
           level, size / 1048576.0, packed / 1048576.0, 100.0 * packed / (size ? size : 1), size / 1048576.0 / tc,
           size / 1048576.0 / tv, size / 1048576.0 / td, bad);
    return bad != 0;
}
