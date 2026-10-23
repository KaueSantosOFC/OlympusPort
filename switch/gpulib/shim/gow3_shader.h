/* C interface of the shader library (switch/gpulib): GCN stage of the current registers -> GLSL */
#ifndef GOW3_SHADER_H
#define GOW3_SHADER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GOW3_STAGE_VERTEX = 0, GOW3_STAGE_FRAGMENT = 1, GOW3_STAGE_COMPUTE = 2 };

typedef struct {
    char *glsl;           /* GLSL 4.30 source (free with gow3_shader_free) */
    uint64_t hash;        /* the program's hash from its binary info */
    uint32_t spirv_words; /* size of the intermediate SPIR-V */
    char error[256];      /* why translation failed */
} Gow3ShaderResult;

/* regs: the full register file (0xD000 dwords, AmdGpu::Regs layout). Returns 1 on success. */
int gow3_shader_translate(const uint32_t *regs, int stage, Gow3ShaderResult *out);
void gow3_shader_free(Gow3ShaderResult *result);
/* Error messages of the recompiler go to this callback */
void gow3_shader_set_log(void (*sink)(const char *message));

#ifdef __cplusplus
}
#endif

#endif
