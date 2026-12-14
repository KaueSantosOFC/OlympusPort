/* Fixes in a few of the game's own shaders (2026-12-14), ported from GOW3rehooked (cuesta4/GOW3rehooked,
 * GPL-2.0-or-later): the translator changes these programs at given instructions (shadPS4's Translator::Gow3FxAfter).
 *
 * A program is known by the renderer's code hash (gow3_render_dk.cpp ShaderCode: FNV-1a 64 over the GCN dwords up to
 * the first s_endpgm); GOW3rehooked's own (AES PieceHash) is in each comment, matched by tools/recipes/hashmap.
 *
 * The translator's hash (translator_hash.cmake) leaves this code out (GOW3_HASH_IGNORE): the translation cache of every
 * other program stays valid. A fixed program's cache key (CacheCode) takes a salt instead, so its translations cached
 * before the fix are not found and it is translated again, once. Change a fix: change its salt. */
#pragma once
#include <cstddef>
#include <cstdint>

namespace Gow3Fx {

/* R_FX.WAD's WBCascade.fx DropShadow: a contact shadow projected into DynamicShadow0's alpha (GOW3rehooked
 * 0x0d99a7d8cc6dd445, its a44bf95) */
constexpr uint64_t kDropShadow = 0x0af8e41d308ba65eull;
/* R_FX.WAD's particle pixel shaders (GOW3rehooked 0xbc027c52a0f99b41, 0x2be83e9b3760e0d3, 0x1aa9f792f32d6f3f) */
constexpr uint64_t kParticleDistortion = 0xb2b3718ab6fb2b7full;
constexpr uint64_t kParticleSoft1 = 0xc48c8233ce692ecbull;
constexpr uint64_t kParticleDiffuse1 = 0x34480807b5cc6736ull;

/* the code hash a program's translation is cached under (TKey, the pre-loading tool's index) */
inline uint64_t CacheCode(uint64_t code) {
    if (code == kDropShadow) return code ^ 0x64726f7073680001ull; /* "dropsh", fix 1 */
    return code;
}

/* ShaderCode's hash of `words` dwords of code (the translator's copy, without the guest memory checks) */
inline uint64_t CodeHash(const uint32_t* code, size_t words) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < words && i < 16384; i++) {
        h = (h ^ code[i]) * 1099511628211ull;
        if (code[i] == 0xbf810000u) break;
    }
    return h;
}

} // namespace Gow3Fx
