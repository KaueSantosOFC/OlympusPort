// gow3 (Switch): the parts of the renderer that do not depend on the graphics API, shared by the
// OpenGL renderer (gow3_render.cpp) and the deko3d one (gow3_render_dk.cpp): GLSL rewrites of the
// translated stages, descriptor specialization, fast clear metadata, clear colors, draw offsets
// and guest memory checks.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "gow3_shader_internal.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/amdgpu/regs.h"

namespace Gow3Common {

/* Where messages go (the renderer's sink) */
void SetLog(void (*sink)(const char*));

/* --- GLSL of the translated stages ------------------------------------------------------------ */

/* Geometry shader expanding a rect list (three corners per rectangle) into two triangles */
std::string RectListGeometryShader(const std::vector<Gow3::VertexOutput>& outputs);
/* texelFetch / textureSize in guest pixels: coordinates scaled by gow3_tex_scale[unit], a
 * `uniform vec2 gow3_tex_scale[32]` the helpers declare (the deko3d backend moves it to a UBO) */
constexpr int MaxTextureUnits = 32;
void ScaleTexelFetches(std::string& glsl);
/* Every loop body counts into one per-invocation counter and leaves past LoopGuard iterations;
 * returns the loops guarded */
constexpr int LoopGuard = 4096;
int GuardLoops(std::string& glsl);
/* The vertex outputs repeat the flat / noperspective qualifiers of the fragment inputs */
void MatchInterpolation(std::string& vs, const std::string& ps);

/* Kinds of combined samplers a stage declares, by unit */
enum class SamplerKind : uint8_t { Tex2D, Tex2DArray, Tex2DMS, Shadow, Tex3D, Cube, Tex1D };
void FindSamplerUnits(const std::string& glsl, std::vector<std::pair<int, SamplerKind>>& out);

/* What the translation took from the draw's descriptors besides the code (shadPS4's
 * StageSpecialization); points the stages' info at the draw's user data */
uint64_t Specialization(Gow3::TranslatedStage& vs, Gow3::TranslatedStage& ps,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch, const AmdGpu::Regs& regs, bool refresh = true);
/* Base vertex and instance of the draw (shadPS4's GetDrawOffsets) */
std::pair<uint32_t, uint32_t> DrawOffsets(const Gow3::TranslatedStage& vs,
                                          const std::optional<Shader::Gcn::FetchShaderData>& fetch,
                                          const AmdGpu::Regs& regs);

/* --- Fast clears (CMASK / HTILE marked cleared by fills or compute) -------------------------- */

void MarkMetaCleared(uint64_t address, uint64_t bytes, int source); /* source 0: fill, 1: dispatch */
bool TakeMetaClear(uint64_t address, bool depth);                   /* registers it on first sight */
void CountMetaClearApplied();
/* "fast clears: N metadados, ..." for the periodic log line */
std::string MetaSummary();
/* The clear color of a color buffer (CB_COLOR_CLEAR_WORD0/1) */
std::array<float, 4> ClearColor(const AmdGpu::ColorBuffer& col);
/* Metadata clears found in the user data of a compute dispatch (they are not run) */
void ScanDispatchForMetaClears(const AmdGpu::Regs& regs);

/* --- Guest memory ----------------------------------------------------------------------------- */

/* [address, address + size) mapped and readable (asks the kernel, cached) */
bool GuestReadable(uint64_t address, uint64_t size = 1);
/* Sum of the first 256 bytes and 64 words spread over the rest: detects rewrites of a range */
uint64_t SampleSum(const uint8_t* data, uint32_t bytes);
/* Denser than SampleSum, for guest textures checked once a frame: 8 bytes every 64 (at most 16K
 * samples). A font atlas rewritten in place (another language's WAD, log 107) mostly keeps
 * the blank areas SampleSum reads. */
uint64_t DenseSum(const uint8_t* data, uint32_t bytes);

} // namespace Gow3Common
