// gow3 (Switch): guest textures and samplers for the OpenGL renderer (gow3_texture.cpp)
#pragma once

#include <glad/glad.h>
#include <cstdint>

namespace AmdGpu {
struct Image;
struct Sampler;
} // namespace AmdGpu

namespace Gow3 {

struct TextureStats {
    uint64_t loaded, evicted, unsupported, too_large, bytes, reloaded, out_of_memory;
    uint32_t textures;
    uint32_t last_unsupported; /* data format | number format << 8 | tiling << 16 | type << 24 */
};

/* Largest side loaded (a lower mip is chosen above it) and the memory kept for textures */
void TextureConfigure(uint32_t max_dim, uint64_t budget_bytes);
/* Where the texture cache logs (the renderer's sink) */
void TextureSetLog(void (*sink)(const char* message));
/* Lowered when the host heap runs short; textures above it are evicted as they go unused */
void TextureSetBudget(uint64_t budget_bytes);
void TextureNewFrame();
TextureStats TextureGetStats();
struct GuestTexture {
    GLuint texture = 0; /* 0: unsupported or not loaded yet (the caller binds a placeholder) */
    bool integer = false;
    float scale = 1.f; /* loaded size / guest size: a lower mip may be loaded */
};
/* GL texture of a guest T# for `target` (GL_TEXTURE_2D, _2D_ARRAY or _3D) */
GuestTexture GetGuestTexture(const AmdGpu::Image& image, GLenum target, bool is_depth);
/* Integer textures get nearest filtering (linear makes them incomplete) */
GLuint GetSampler(const AmdGpu::Sampler& sampler, bool shadow, bool integer);

} // namespace Gow3
