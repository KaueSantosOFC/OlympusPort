// Pre-loading tool (tools/aot, session 218): one program translated on the host exactly as the console's PrepareProgram
// does (gow3_render_dk.cpp, built with GOW3_AOT_HOST): its stages' GLSL, their UAM module hashes (SourceHash) and the
// translation cache record the console would store for it. The descriptors come from snapshots (the console's variant
// path: the flattened user data of each stage and the fetch shader's V#s); without them the translator walks the
// tool's memory. The result also gives each stage's layout: where each resource's descriptor sits in the flat buffer.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "video_core/amdgpu/regs.h"
#include "shader_recompiler/frontend/fetch_shader.h"

struct Gow3AotSharp {
    uint32_t dwords = 0;          /* 4 (V#, S#) or 8 (T#) */
    uint16_t offset[8] = {};      /* flat buffer index of each dword (0xffff: unknown) */
    uint8_t load_mask = 0;        /* bit i: dword i read from the flat buffer (else an immediate) */
    bool special = false, formatted = false, is_array = false;
};
struct Gow3AotFetch {
    uint8_t semantic = 0, sgpr_base = 0, dword_offset = 0, instance = 0;
};
struct Gow3AotStage {
    std::vector<uint32_t> flat;           /* the flattened user data the translation used */
    std::vector<Gow3AotSharp> buffers, images, samplers;
    std::vector<Gow3AotFetch> fetch;      /* VS: the fetch shader's attributes */
};
struct Gow3AotResult {
    bool ok = false;
    std::string error, stage;
    uint64_t spec = 0;
    uint16_t ubo[2] = {};
    uint64_t module_hash[3] = {};
    std::string src[3]; /* VS, GS (rect lists), PS */
    std::string record; /* without its size word */
    std::string ingredients; /* as the console's dk_ingredients line (A174) */
    Gow3AotStage layout[2]; /* VS, PS */
};
Gow3AotResult Gow3AotTranslate(const AmdGpu::Regs& regs, bool rect, uint64_t vs_code, uint64_t ps_code, uint64_t ps_targets,
                               const std::vector<uint32_t>* flat_vs = nullptr, const std::vector<uint32_t>* flat_ps = nullptr,
                               const std::vector<Shader::Gcn::Gow3FetchWord>* fetch = nullptr);
uint64_t Gow3AotTCacheVersion();
void Gow3AotUamInit();
/* stage 0 VS, 1 GS, 2 PS: the UAM module (DKSH) the console would compile from `src` */
bool Gow3AotCompile(int stage, const std::string& src, std::vector<uint8_t>& out, std::string& error);
void Gow3AotSamplerModesInSpec(bool on);
/* A355: the light check of a program's VS as the game makes it (LightCullJob), and the faster VS the game would then
 * compile for it: the [Y] keeps both, so the game takes them at the program's first draw */
struct Gow3AotLight {
    bool ok = false;           /* accepted: the game keeps it in its saved checks file */
    uint64_t vs = 0, fast = 0; /* module hashes: the checked VS's, its faster VS's (0: none) */
    int8_t block = -1, lights = -1;
    int32_t flag = -1;
    std::string fast_src;
};
void Gow3AotLightInit(); /* the game's light flags from the SD card (once, before the threads) */
Gow3AotLight Gow3AotLightCheck(const std::string& vs);
std::string Gow3AotLightFile(); /* the saved checks' file of those flags; empty: the game makes no faster VS */
uint32_t Gow3AotLightVersion();
