// gow3 (Switch): the GLSL of a translated stage remembered by its SPIR-V (A206).
//
// Programs next to each other share stages: a pair's variants, the same vertex shader with other pixel shaders. The
// console's pre-loading made 510 distinct modules out of 1966 programs (~75% of the translations repeat a GLSL
// already made), and SPIRV-Cross was 37% of its time (gdb samples of the PC tool). ToGlsl is a function of its SPIR-V,
// prefix, the units counted before and the stage's bindings and resource counts: the same inputs give the same GLSL,
// slots and outputs, so they are kept for the last 128 inputs. Only the work is saved: this file is outside the
// translator's hash (translator_hash.cmake), and the calls in gow3_shader.cpp sit between GOW3_HASH_IGNORE markers.
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>
#include "gow3_shader_internal.h"

namespace Gow3 {
namespace {
struct Entry {
    uint64_t key = 0;
    uint64_t used = 0;
    std::string glsl;
    std::vector<TextureSlot> textures;
    std::vector<ImageSlot> images;
    std::vector<VertexOutput> outputs;
    bool base_instance = false;
    int texture_unit = 0, image_unit = 0;
};
constexpr size_t Slots = 128;
std::mutex g_lock;
Entry g_entries[Slots];
uint64_t g_clock = 0, g_hits = 0, g_misses = 0;
thread_local uint64_t t_pending = 0; /* the key of the miss being translated on this thread */

uint64_t Mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001B3ull; }
} // namespace

uint64_t GlslCacheKey(const std::vector<uint32_t>& spirv, const TranslatedStage& st, const char* prefix, int texture_unit, int image_unit) {
    uint64_t h = 1469598103934665603ull ^ spirv.size();
    for (uint32_t w : spirv) h = Mix(h, w);
    for (const char* p = prefix; *p; p++) h = Mix(h, uint8_t(*p));
    h = Mix(h, uint32_t(texture_unit)), h = Mix(h, uint32_t(image_unit));
    h = Mix(h, st.start.unified), h = Mix(h, st.start.buffer);
    h = Mix(h, st.info->buffers.size()), h = Mix(h, st.info->images.size());
    return h | 1;
}

/* true: the stage's GLSL, slots and outputs set from an earlier translation of the same inputs */
bool GlslCacheGet(const std::vector<uint32_t>& spirv, TranslatedStage& st, const char* prefix, int& texture_unit, int& image_unit) {
    static const bool off = std::getenv("GOW3_SEM_CACHE_GLSL") != nullptr; /* the PC tool, to compare */
    if (off) return t_pending = 0, false;
    const uint64_t key = GlslCacheKey(spirv, st, prefix, texture_unit, image_unit);
    std::lock_guard<std::mutex> guard(g_lock);
    for (Entry& e : g_entries)
        if (e.key == key) {
            st.glsl = e.glsl;
            st.textures = e.textures;
            st.images = e.images;
            st.outputs = e.outputs;
            st.uses_base_instance = e.base_instance;
            texture_unit = e.texture_unit;
            image_unit = e.image_unit;
            e.used = ++g_clock;
            g_hits++;
            t_pending = 0;
            return true;
        }
    g_misses++;
    t_pending = key;
    return false;
}

void GlslCachePut(const TranslatedStage& st, int texture_unit, int image_unit) {
    if (!t_pending) return;
    std::lock_guard<std::mutex> guard(g_lock);
    Entry* victim = &g_entries[0];
    for (Entry& e : g_entries)
        if (e.used < victim->used) victim = &e;
    victim->key = t_pending;
    victim->used = ++g_clock;
    victim->glsl = st.glsl;
    victim->textures = st.textures;
    victim->images = st.images;
    victim->outputs = st.outputs;
    victim->base_instance = st.uses_base_instance;
    victim->texture_unit = texture_unit;
    victim->image_unit = image_unit;
    t_pending = 0;
}

void GlslCacheStats(uint64_t& hits, uint64_t& misses) {
    std::lock_guard<std::mutex> guard(g_lock);
    hits = g_hits, misses = g_misses;
}

} // namespace Gow3
