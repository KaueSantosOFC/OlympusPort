/* Compressed game WADs (A306): the same file name, a header, an index and LZ4 blocks of 64 KB. The game (hle_file.c) and
 * the shader precompile ([Y], tools/aot) read them like the plain files. They are made on the PC, by the generator's
 * jogo step (tools/wadz/wadz_pack.c: wadz_compress, then wadz_verify), not on the console.
 *
 * Layout (little endian): "G3WADZ01", u32 block size, u32 flags (0), u64 size of the plain file, u64 blocks,
 * u64 FNV-1a 64 of the plain bytes (by 8-byte words), 24 bytes reserved (64 in all); u32 stored size of each block;
 * the blocks one after the other. A block stored as long as its plain length is raw (it did not compress). */
#pragma once
#include <stdint.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WADZ_MAGIC "G3WADZ01"
#define WADZ_BLOCK 65536u
#define WADZ_HEADER 64u

typedef struct WadZ WadZ;

/* A compressed file open on `fp` (read from offset 0): its reader, or NULL for a plain file (or a broken header, then
 * errno is EIO); `fp` stays the caller's */
WadZ *wadz_attach(FILE *fp);
void wadz_free(WadZ *z);
uint64_t wadz_size(const WadZ *z);
/* up to n bytes at `at` (fewer at the end; a short count with errno EIO on a read or a broken block) */
size_t wadz_pread(WadZ *z, void *dst, size_t n, uint64_t at);

/* 1 and the plain size when `path` is compressed, 0 when it is a plain file, -1 when it cannot be read */
int wadz_probe(const char *path, uint64_t *size);

#ifndef __SWITCH__ /* the PC tools only (wadz_pack, wadz_test): the console and the aot build only read */
/* `src` (plain) compressed into the new file `dst` at an LZ4HC level (3 to 12). progress(user, done, total) every few
 * MB; it returns 0 to stop. 0: done; -1: an error or stopped (dst may be partial: the caller removes it) */
typedef int (*WadzProgress)(void *user, uint64_t done, uint64_t total);
int wadz_compress(const char *src, const char *dst, int level, WadzProgress progress, void *user);
/* `packed` read back whole and checked against the hash in its header and against `plain`'s size: 0 when they match */
int wadz_verify(const char *packed, const char *plain, WadzProgress progress, void *user);
#endif

#ifdef __cplusplus
}
#endif
