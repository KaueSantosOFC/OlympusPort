// gow3 (Switch): guest textures (T#) decoded on the CPU, without any graphics API: the layout of
// the mip chain and the detiling of gow3_texture.cpp, shared by the OpenGL and deko3d renderers.
#pragma once

#include <cstdint>
#include <vector>
#include "video_core/amdgpu/pixel_format.h"

namespace AmdGpu {
struct Image;
} // namespace AmdGpu

namespace Gow3 {

struct DecodedImage {
    AmdGpu::DataFormat dfmt{};
    AmdGpu::NumberFormat nfmt{};
    uint32_t width = 0, height = 0; /* of the first level loaded */
    uint32_t slices = 1;            /* array layers, or depth of a volume */
    uint32_t levels = 0;            /* loaded, from the first one */
    uint32_t elem = 0;              /* bytes per texel, or per 4x4 block */
    bool block = false, volume = false;
    float scale = 1.f;              /* loaded size / guest size: a lower mip may be loaded */
    uint64_t span = 0;              /* guest bytes of the whole mip chain */
    /* per level: the slices one after the other, rows of whole elements, tightly packed */
    std::vector<std::vector<uint8_t>> data;
};

/* `image` decoded from its guest memory; layered: every slice (else the first only); levels
 * above max_dim per side are skipped. False when unsupported or not readable. */
bool DecodeGuestImage(const AmdGpu::Image& image, bool layered, uint32_t max_dim, DecodedImage& out);

} // namespace Gow3
