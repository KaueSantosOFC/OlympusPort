// GOW3rehooked's recipes file (G3RP 1, GPL-2.0+, used for development) as two tables for the pre-loading tool:
//   out/shader_scan/recipes.tsv    id type code fetch stage rect rsrc1 rsrc2 ena addr col_format cntl[32] mrt_class mrt_map spec... | fetch...
//   out/shader_scan/pipelines.tsv  vs_id ps_id gs_mask color_count samples topology flags color_formats[8] depth stencil scene_log2
// Recipe::Id = XXH3_64bits_withSeed(spec, XXH3_64bits(head with reserved bit 16 cleared)) (shader_recipes.cpp).
// Build: g++ -O2 -I<dir of xxhash.h> tools/recipes/recipe_dump.cpp -o out/shader_scan/recipe_dump
#define XXH_INLINE_ALL
#include "xxhash.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
struct Head {
    uint64_t code, fetch;
    uint32_t rsrc1, rsrc2, ena, addr, col_format, threads[3], cntl[32];
    uint8_t mrt_class[8], mrt_map[8];
    uint16_t nspec;
    uint8_t stage, rect;
    uint32_t reserved;
};
static_assert(sizeof(Head) == 200);
int main(int argc, char** argv) {
    if (argc < 4) return std::fprintf(stderr, "uso: recipe_dump <recipes.bin> <recipes.tsv> <pipelines.tsv>\n"), 1;
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) return 1;
    std::vector<uint8_t> d;
    std::fseek(f, 0, SEEK_END);
    d.resize(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(d.data(), 1, d.size(), f) != d.size()) return 1;
    std::fclose(f);
    FILE* r = std::fopen(argv[2], "w");
    FILE* p = std::fopen(argv[3], "w");
    int nr = 0, np = 0;
    for (size_t at = 8; at + 8 <= d.size();) {
        uint32_t type, size;
        std::memcpy(&type, &d[at], 4), std::memcpy(&size, &d[at + 4], 4);
        const uint8_t* b = &d[at + 8];
        at += 8 + size;
        if ((type == 1 || type == 3) && size >= sizeof(Head)) {
            Head h;
            std::memcpy(&h, b, sizeof(h));
            const size_t spec_end = sizeof(Head) + h.nspec * 8ull;
            if (size < spec_end) continue;
            Head k = h;
            k.reserved &= ~(1u << 16);
            const uint64_t id = XXH3_64bits_withSeed(b + sizeof(Head), h.nspec * 8ull, XXH3_64bits(&k, sizeof(k)));
            std::fprintf(r, "%016llx\t%u\t%016llx\t%016llx\t%u\t%u\t%x\t%x\t%x\t%x\t%x\t", (unsigned long long)id, type, (unsigned long long)h.code,
                         (unsigned long long)h.fetch, h.stage, h.rect, h.rsrc1, h.rsrc2, h.ena, h.addr, h.col_format);
            for (int i = 0; i < 32; i++) std::fprintf(r, "%x%s", h.cntl[i], i < 31 ? " " : "\t");
            for (int i = 0; i < 8; i++) std::fprintf(r, "%x%s", h.mrt_class[i], i < 7 ? " " : "\t");
            for (int i = 0; i < 8; i++) std::fprintf(r, "%x%s", h.mrt_map[i], i < 7 ? " " : "\t");
            for (int i = 0; i < h.nspec; i++) {
                uint64_t w;
                std::memcpy(&w, b + sizeof(Head) + i * 8, 8);
                std::fprintf(r, "%llx ", (unsigned long long)w);
            }
            std::fprintf(r, "\t");
            for (size_t o = spec_end; o + 4 <= size; o += 4) {
                uint32_t w;
                std::memcpy(&w, b + o, 4);
                std::fprintf(r, "%x ", w);
            }
            std::fprintf(r, "\t%x\n", h.reserved);
            nr++;
        } else if (type == 4 && size >= 144) {
            uint64_t vs, ps, gs;
            std::memcpy(&vs, b, 8), std::memcpy(&ps, b + 8, 8), std::memcpy(&gs, b + 16, 8);
            const uint8_t* st = b + 24; /* FixedPipelineState, 112 bytes */
            uint32_t colors[8], depth, stencil;
            std::memcpy(colors, st, 32), std::memcpy(&depth, st + 32, 4), std::memcpy(&stencil, st + 36, 4);
            std::fprintf(p, "%016llx\t%016llx\t%llx\t%u\t%u\t%u\t%x\t", (unsigned long long)vs, (unsigned long long)ps, (unsigned long long)gs, st[40], st[41],
                         st[42], st[43]);
            for (int i = 0; i < 8; i++) std::fprintf(p, "%u%s", colors[i], i < 7 ? " " : "\t");
            std::fprintf(p, "%u\t%u\t%u\n", depth, stencil, b[136]);
            np++;
        }
    }
    std::printf("%d receitas, %d pipelines\n", nr, np);
}
