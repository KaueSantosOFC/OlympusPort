// gow3 (Switch): shader translation shared by the C API (gow3_shader.cpp) and the OpenGL
// renderer (gow3_render.cpp).
#pragma once

#include <memory>
#include <string>
#include <vector>
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/regs.h"

namespace Gow3 {

/* A texture unit of the GL program: the combined (image, sampler) pair SPIRV-Cross made */
struct TextureSlot {
    int unit;
    int image;   /* index into Info::images */
    int sampler; /* index into Info::samplers, -1 for texel fetches without one */
};

/* A storage image (image load/store) of the GL program */
struct ImageSlot {
    int unit;
    int image;
};

struct VertexOutput {
    int location;
};

struct TranslatedStage {
    std::unique_ptr<Shader::Info> info;
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings start{}; /* pipeline bindings before this stage */
    std::string glsl;
    std::vector<TextureSlot> textures;
    std::vector<ImageSlot> images;
    std::vector<VertexOutput> outputs; /* vertex stage: varyings, for the rect list GS */
    bool uses_base_instance = false;
};

/* The runtime info TranslateStage builds from the registers (the translation cache checks a
 * cached program against the draw with it) */
void RuntimeInfoFor(Shader::RuntimeInfo& info, const AmdGpu::Regs& regs, Shader::HwStage stage);

/* Translates the stage the registers select. `bindings` (pipeline-wide counters) and
 * `texture_unit` / `image_unit` advance past this stage's resources. Throws on failure. */
TranslatedStage TranslateStage(const AmdGpu::Regs& regs, Shader::HwStage stage,
                               Shader::Backend::Bindings& bindings, int& texture_unit,
                               int& image_unit, const char* prefix);

} // namespace Gow3
