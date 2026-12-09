/* Compressed game WADs (A306): see ../include/wadz.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <lz4.h>
#include "../include/wadz.h"
#ifndef __SWITCH__
#include <lz4hc.h>
#endif

struct WadZ {
    FILE *fp;
    uint32_t block;
    uint64_t size, blocks;
    uint32_t *stored;  /* the stored size of each block */
    uint64_t *offset;  /* where each block starts in the file (blocks + 1 entries) */
    uint8_t *cache;    /* the last block read in part, plain */
    uint64_t cached;   /* its index, or ~0 */
    uint8_t *zbuf;     /* the stored bytes of a run of blocks */
    size_t zcap;
};

enum { RUN_MAX = 4u << 20 }; /* the stored bytes read at once */

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24; }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)(v >> 32)); }

/* FNV-1a 64 by 8-byte words (the tail zero-padded): fast enough next to the SD card */
static uint64_t hash_words(uint64_t h, const uint8_t *p, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    if (i < n) {
        uint64_t w = 0;
        memcpy(&w, p + i, n - i);
        h = (h ^ w) * 1099511628211ull;
    }
    return h;
}
#define HASH_SEED 14695981039346656037ull

static int read_header(FILE *fp, uint8_t hdr[WADZ_HEADER]) {
    if (fseeko(fp, 0, SEEK_SET)) return -1;
    const size_t n = fread(hdr, 1, WADZ_HEADER, fp);
    if (n < 8 || memcmp(hdr, WADZ_MAGIC, 8)) return 0;
    return n == WADZ_HEADER ? 1 : -1;
}

WadZ *wadz_attach(FILE *fp) {
    uint8_t hdr[WADZ_HEADER];
    const int kind = read_header(fp, hdr);
    if (kind <= 0) {
        clearerr(fp);
        fseeko(fp, 0, SEEK_SET);
        if (kind < 0) errno = EIO;
        return NULL;
    }
    const uint32_t block = rd32(hdr + 8);
    const uint64_t size = rd64(hdr + 16), blocks = rd64(hdr + 24);
    if (block < 4096 || block > (1u << 22) || blocks != (size + block - 1) / block || blocks > (1u << 26)) {
        errno = EIO;
        return NULL;
    }
    WadZ *z = calloc(1, sizeof(*z));
    if (!z) return NULL;
    z->fp = fp, z->block = block, z->size = size, z->blocks = blocks, z->cached = ~0ull;
    z->stored = malloc(blocks * 4 + 4);
    z->offset = malloc((blocks + 1) * 8);
    z->cache = malloc(block);
    if (!z->stored || !z->offset || !z->cache || fread(z->stored, 4, blocks, fp) != blocks) {
        wadz_free(z);
        errno = EIO;
        return NULL;
    }
    uint64_t at = WADZ_HEADER + blocks * 4;
    for (uint64_t i = 0; i < blocks; i++) {
        z->stored[i] = rd32((const uint8_t *)&z->stored[i]);
        if (z->stored[i] == 0 || z->stored[i] > block) {
            wadz_free(z);
            errno = EIO;
            return NULL;
        }
        z->offset[i] = at;
        at += z->stored[i];
    }
    z->offset[blocks] = at;
    return z;
}

void wadz_free(WadZ *z) {
    if (!z) return;
    free(z->stored);
    free(z->offset);
    free(z->cache);
    free(z->zbuf);
    free(z);
}

uint64_t wadz_size(const WadZ *z) { return z->size; }

static uint32_t plain_len(const WadZ *z, uint64_t b) {
    return b + 1 < z->blocks ? z->block : (uint32_t)(z->size - b * z->block);
}

/* block b's stored bytes at src into dst (its plain length): 0 when it came out whole */
static int unpack(const WadZ *z, uint64_t b, const uint8_t *src, uint8_t *dst) {
    const uint32_t len = plain_len(z, b), stored = z->stored[b];
    if (stored == len) {
        memcpy(dst, src, len);
        return 0;
    }
    return LZ4_decompress_safe((const char *)src, (char *)dst, (int)stored, (int)len) == (int)len ? 0 : -1;
}

size_t wadz_pread(WadZ *z, void *dst_v, size_t n, uint64_t at) {
    uint8_t *dst = dst_v;
    if (at >= z->size || !n) return 0;
    if (n > z->size - at) n = (size_t)(z->size - at);
    const uint64_t first = at / z->block, last = (at + n - 1) / z->block;
    size_t out = 0;
    uint64_t b = first;
    while (b <= last) {
        const uint64_t lo_b = b * z->block;
        const uint32_t len = plain_len(z, b);
        const uint32_t lo = b == first ? (uint32_t)(at - lo_b) : 0;
        const uint32_t hi = b == last ? (uint32_t)(at + n - lo_b) : len;
        if (b == z->cached) {
            memcpy(dst + out, z->cache + lo, hi - lo);
            out += hi - lo;
            b++;
            continue;
        }
        /* a run of blocks read at once: up to the last one, the cached one or RUN_MAX stored bytes */
        uint64_t e = b;
        while (e < last && e + 1 != z->cached && z->offset[e + 2] - z->offset[b] <= RUN_MAX) e++;
        const size_t bytes = (size_t)(z->offset[e + 1] - z->offset[b]);
        if (bytes > z->zcap) {
            uint8_t *nb = realloc(z->zbuf, bytes);
            if (!nb) {
                errno = ENOMEM;
                return out;
            }
            z->zbuf = nb, z->zcap = bytes;
        }
        if (fseeko(z->fp, (off_t)z->offset[b], SEEK_SET) || fread(z->zbuf, 1, bytes, z->fp) != bytes) {
            errno = EIO;
            return out;
        }
        for (uint64_t k = b; k <= e; k++) {
            const uint32_t klen = plain_len(z, k);
            const uint32_t klo = k == first ? (uint32_t)(at - k * z->block) : 0;
            const uint32_t khi = k == last ? (uint32_t)(at + n - k * z->block) : klen;
            const uint8_t *src = z->zbuf + (z->offset[k] - z->offset[b]);
            if (klo == 0 && khi == klen) {
                if (unpack(z, k, src, dst + out)) {
                    errno = EIO;
                    return out;
                }
            } else {
                if (unpack(z, k, src, z->cache)) {
                    z->cached = ~0ull;
                    errno = EIO;
                    return out;
                }
                z->cached = k;
                memcpy(dst + out, z->cache + klo, khi - klo);
            }
            out += khi - klo;
        }
        b = e + 1;
    }
    return out;
}

int wadz_probe(const char *path, uint64_t *size) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t hdr[WADZ_HEADER];
    const int kind = read_header(fp, hdr);
    fclose(fp);
    if (kind < 0) return -1;
    if (kind == 1 && size) *size = rd64(hdr + 16);
    return kind;
}

#ifndef __SWITCH__ /* the writer: PC tools only (wadz.h) */
int wadz_compress(const char *src, const char *dst, int level, WadzProgress progress, void *user) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    setvbuf(in, NULL, _IOFBF, 1 << 20);
    setvbuf(out, NULL, _IOFBF, 1 << 20);
    int rc = -1;
    uint8_t *plain = NULL, *packed = NULL;
    uint32_t *stored = NULL;
    void *state = NULL;
    if (fseeko(in, 0, SEEK_END)) goto done;
    const uint64_t size = (uint64_t)ftello(in);
    fseeko(in, 0, SEEK_SET);
    const uint64_t blocks = (size + WADZ_BLOCK - 1) / WADZ_BLOCK;
    const int bound = LZ4_compressBound(WADZ_BLOCK);
    plain = malloc(WADZ_BLOCK);
    packed = malloc((size_t)bound);
    stored = calloc(blocks + 1, 4);
    state = malloc((size_t)LZ4_sizeofStateHC());
    if (!plain || !packed || !stored || !state) goto done;
    /* the header and the table at the end, once the sizes are known: room for them first */
    uint8_t hdr[WADZ_HEADER] = {0};
    if (fwrite(hdr, 1, WADZ_HEADER, out) != WADZ_HEADER || fwrite(stored, 4, blocks, out) != blocks) goto done;
    uint64_t hash = HASH_SEED, done_bytes = 0, next_report = 0;
    for (uint64_t b = 0; b < blocks; b++) {
        const uint32_t len = b + 1 < blocks ? WADZ_BLOCK : (uint32_t)(size - b * WADZ_BLOCK);
        if (fread(plain, 1, len, in) != len) goto done;
        hash = hash_words(hash, plain, len);
        const int n = LZ4_compress_HC_extStateHC(state, (const char *)plain, (char *)packed, (int)len, bound, level);
        const uint8_t *put = packed;
        uint32_t put_len = (uint32_t)n;
        if (n <= 0 || (uint32_t)n >= len) put = plain, put_len = len; /* raw */
        if (fwrite(put, 1, put_len, out) != put_len) goto done;
        wr32((uint8_t *)&stored[b], put_len);
        done_bytes += len;
        if (progress && done_bytes >= next_report) {
            next_report = done_bytes + (8u << 20);
            if (!progress(user, done_bytes, size)) goto done;
        }
    }
    memcpy(hdr, WADZ_MAGIC, 8);
    wr32(hdr + 8, WADZ_BLOCK);
    wr64(hdr + 16, size);
    wr64(hdr + 24, blocks);
    wr64(hdr + 32, hash);
    if (fseeko(out, 0, SEEK_SET) || fwrite(hdr, 1, WADZ_HEADER, out) != WADZ_HEADER || fwrite(stored, 4, blocks, out) != blocks)
        goto done;
    rc = 0;
done:
    fclose(in);
    if (fclose(out)) rc = -1;
    free(plain);
    free(packed);
    free(stored);
    free(state);
    return rc;
}

int wadz_verify(const char *packed, const char *plain, WadzProgress progress, void *user) {
    FILE *fp = fopen(packed, "rb");
    if (!fp) return -1;
    setvbuf(fp, NULL, _IOFBF, 1 << 20);
    int rc = -1;
    uint8_t hdr[WADZ_HEADER];
    WadZ *z = NULL;
    uint8_t *buf = NULL;
    if (read_header(fp, hdr) != 1) goto done;
    z = wadz_attach(fp);
    if (!z) goto done;
    if (plain) {
        FILE *pf = fopen(plain, "rb");
        if (!pf) goto done;
        fseeko(pf, 0, SEEK_END);
        const uint64_t plain_size = (uint64_t)ftello(pf);
        fclose(pf);
        if (plain_size != z->size) goto done;
    }
    enum { STEP = 2u << 20 };
    buf = malloc(STEP);
    if (!buf) goto done;
    uint64_t hash = HASH_SEED;
    for (uint64_t at = 0; at < z->size; at += STEP) {
        const size_t want = z->size - at < STEP ? (size_t)(z->size - at) : STEP;
        if (wadz_pread(z, buf, want, at) != want) goto done;
        hash = hash_words(hash, buf, want);
        if (progress && !progress(user, at + want, z->size)) goto done;
    }
    rc = hash == rd64(hdr + 32) ? 0 : -1;
done:
    wadz_free(z);
    free(buf);
    fclose(fp);
    return rc;
}
#endif
