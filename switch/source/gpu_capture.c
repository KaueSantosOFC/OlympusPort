/* Shader capture for the graphics work: every distinct GCN shader the game hands to
 * sceGnmSet{Vs,Ps,Cs}Shader is written once to sdmc:/switch/gow3/shaders/ together with the
 * registers it was set with, so the GCN -> SPIR-V -> GLSL path can be tested on a PC.
 * Enabled by the file sdmc:/switch/gow3/dump_shaders.
 *
 * File layout (little endian): "G3SH", u32 stage ('V','P','C'), u32 register count,
 * u32 registers[count], u32 code size, code[code size] (the binary info footer included).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include "../include/x64ctx.h"

#define SHADER_DIR "sdmc:/switch/gow3/shaders"
#define MAX_SEEN 8192

static int s_enabled = -1;
static uint64_t s_seen[MAX_SEEN];
static int s_seen_count;
static Mutex s_lock; /* the shader setters run without the HLE lock */

/* OrbShdr footer (shadPS4's AmdGpu::BinaryInfo) */
typedef struct __attribute__((packed)) {
    uint8_t signature[7];
    uint8_t version;
    uint32_t bits;            /* pssl_or_cg:1 cached:1 type:4 source_type:2 length:24 */
    uint8_t chunk_usage_base_offset_in_dw, num_input_usage_slots, flags, reserved3;
    uint64_t shader_hash;
    uint32_t crc32;
} BinaryInfo;

static const BinaryInfo *find_info(const uint32_t *code) {
    static const uint8_t sig[7] = {'O', 'r', 'b', 'S', 'h', 'd', 'r'};
    if (code[0] == 0xBEEB03FFu) {
        const BinaryInfo *info = (const BinaryInfo *)(code + (code[1] + 1) * 2);
        if (!memcmp(info->signature, sig, 7)) return info;
    }
    for (uint32_t i = 0; i < 0x40000; i++) /* 1 MB of code at most */
        if (!memcmp(code + i, sig, 7)) return (const BinaryInfo *)(code + i);
    return NULL;
}

static void capture(char stage, const uint32_t *regs, uint32_t nregs);

void gpu_capture_shader(char stage, const uint32_t *regs, uint32_t nregs) {
    if (s_enabled < 0) {
        struct stat st;
        s_enabled = !stat("sdmc:/switch/gow3/dump_shaders", &st);
        if (s_enabled) mkdir(SHADER_DIR, 0777);
    }
    if (!s_enabled || !regs || !regs[0]) return;
    mutexLock(&s_lock);
    capture(stage, regs, nregs);
    mutexUnlock(&s_lock);
}

static void capture(char stage, const uint32_t *regs, uint32_t nregs) {
    if (s_seen_count >= MAX_SEEN) return;
    const uint32_t *code = (const uint32_t *)(uintptr_t)((uint64_t)regs[0] << 8);
    const BinaryInfo *info = find_info(code);
    if (!info) return;
    uint64_t key = info->shader_hash ^ ((uint64_t)info->crc32 << 32) ^ (uint64_t)stage;
    for (int i = 0; i < s_seen_count; i++)
        if (s_seen[i] == key) return;
    s_seen[s_seen_count++] = key;
    uint32_t size = (uint32_t)((const uint8_t *)info - (const uint8_t *)code) + sizeof(BinaryInfo);
    char path[128];
    snprintf(path, sizeof(path), SHADER_DIR "/%c_%016llx.bin", stage, (unsigned long long)key);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t st = (uint32_t)stage;
    fwrite("G3SH", 1, 4, f);
    fwrite(&st, 4, 1, f);
    fwrite(&nregs, 4, 1, f);
    fwrite(regs, 4, nregs, f);
    fwrite(&size, 4, 1, f);
    fwrite(code, 1, size, f);
    fclose(f);
    if (g_gow3_log_file && (s_seen_count <= 8 || !(s_seen_count & 63))) {
        fprintf(g_gow3_log_file, "[SHADER] %d shaders capturados (ultimo %c, %u bytes)\n", s_seen_count, stage, size);
        fflush(g_gow3_log_file);
    }
}
