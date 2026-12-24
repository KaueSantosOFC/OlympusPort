// gow3 (Switch): GCN shader -> GLSL 4.30 for the OpenGL renderer (switch/source/gpu_gl.c).
// The stage's registers come from the command processor's register file (AmdGpu::Regs layout);
// the runtime info mirrors shadPS4's PipelineCache::BuildRuntimeInfo for the vertex, pixel and
// compute stages, then shadPS4's recompiler emits SPIR-V and SPIRV-Cross turns it into GLSL.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <unordered_set>
#include "gow3_shader.h"
#include "gow3_shader_internal.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "spirv_glsl.hpp"
#include "video_core/amdgpu/regs.h"

const char* gow3_shader_last_message();

/* bumped whenever a stage Info is made: ProgramSpec's memo (gow3_render_dk.cpp) is keyed by Info
 * addresses, which a new Info can reuse (log 216) */
std::atomic<uint64_t> g_gow3_info_epoch{0};

namespace {

using Shader::HwStage;
using Shader::SwStage;
using Output = Shader::Output;

/* shadPS4's MapOutputs (vk_pipeline_cache.cpp) */
u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;
    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag ? Output::EdgeFlag
                                            : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] = ctl.use_vtx_kill_flag
                          ? Output::KillFlag
                          : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }
    static constexpr Output clip[8] = {Output::ClipDist0, Output::ClipDist1, Output::ClipDist2, Output::ClipDist3,
                                       Output::ClipDist4, Output::ClipDist5, Output::ClipDist6, Output::ClipDist7};
    static constexpr Output cull[8] = {Output::CullDist0, Output::CullDist1, Output::CullDist2, Output::CullDist3,
                                       Output::CullDist4, Output::CullDist5, Output::CullDist6, Output::CullDist7};
    for (u32 half = 0; half < 2; half++) {
        if (!(half ? ctl.vs_out_ccdist1_enable : ctl.vs_out_ccdist0_enable)) continue;
        auto& vec = outputs[num_outputs++];
        for (u32 i = 0; i < 4; i++) {
            const u32 d = half * 4 + i;
            vec[i] = ctl.IsClipDistEnabled(d) ? clip[d] : (ctl.IsCullDistEnabled(d) ? cull[d] : Output::None);
        }
    }
    return num_outputs;
}

/* What Mesa's nouveau (GL 4.3 core on the Tegra X1) offers to the recompiler */
const Shader::Profile& GlProfile() {
    static const Shader::Profile profile = [] {
        Shader::Profile p{};
        p.max_viewport_width = 16384;
        p.max_viewport_height = 16384;
        p.max_shared_memory_size = 48 * 1024;
        p.supported_spirv = 0x00010300;
        p.subgroup_size = 32;
        p.support_float64 = true;
        p.needs_clip_distance_emulation = false;
        /* integers passed as smooth float varyings and truncated in the PS (an instance index): Maxwell, like other
         * NVIDIA GPUs, does not interpolate three equal values exactly, 0.99999994 truncates to 0 on part of the
         * triangle and the object flickers with noise (SpartanPort's pass, GPL-2.0+; enabled A190, with the
         * pre-loading cache rebuilt for the new translator) */
        p.needs_integer_interpolation_fix = true;
        return p;
    }();
    return profile;
}

template <typename P>
void BuildCommon(Shader::RuntimeInfo& info, const P& program) {
    info.props.num_user_data = program.settings.num_user_regs;
    info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
    info.props.num_allocated_vgprs = program.NumVgprs();
    info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = program.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
}

void BuildRuntimeInfo(Shader::RuntimeInfo& info, const AmdGpu::Regs& regs, HwStage stage) {
    const SwStage sw = stage == HwStage::Vertex ? SwStage::Vertex
                       : stage == HwStage::Fragment ? SwStage::Fragment
                                                    : SwStage::Compute;
    info.Initialize(stage, sw);
    switch (stage) {
    case HwStage::Vertex:
        BuildCommon(info, regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one = false;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        break;
    case HwStage::Fragment: {
        BuildCommon(info, regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples = 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        const u8 stencil = regs.depth_shader_control.stencil_op_val_export_enable |
                           regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable | (stencil << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        for (u32 i = 0; i < regs.num_interp; i++) {
            const auto& in = regs.ps_inputs[i];
            info.hw.fs.inputs[i] = {
                .param_index = u8(in.input_offset),
                .is_default = bool(in.use_default),
                .is_flat = bool(in.flat_shade),
                .default_value = u8(in.default_value),
            };
        }
        for (u32 cb = 0; cb < Shader::MaxColorBuffers; cb++) {
            const auto& col = regs.color_buffers[cb];
            if (!col || !regs.color_target_mask.GetMask(cb)) continue;
            auto& out = info.hw.fs.color_buffers[cb];
            out.data_format = col.GetDataFmt();
            out.num_format = col.GetNumberFmt();
            out.num_conversion = col.GetNumberConversion();
            out.export_format = regs.color_export_format.GetFormat(cb);
            out.swizzle = col.Swizzle();
        }
        break;
    }
    case HwStage::Compute: {
        const auto& cs = regs.cs_program;
        info.props.num_user_data = cs.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs.settings.fp_round_mode64;
        info.hw.cs.workgroup_size = {cs.num_thread_x.full, cs.num_thread_y.full, cs.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(1), cs.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs.SharedMemSize();
        break;
    }
    default:
        break;
    }
}

/* shadPS4 declares 8/16/64-bit integer types in every module, so SPIRV-Cross requires their GL
 * extensions even when no code uses them; drivers without them reject the shader. A requirement
 * block goes when the GLSL body never names a type of that size. */
std::string DropUnusedTypeExtensions(std::string src) {
    static const struct {
        const char* block;
        const char* types[3];
    } kinds[] = {
        {"#if defined(GL_EXT_shader_explicit_arithmetic_types_int8)", {"int8_t", "i8vec", "u8vec"}},
        {"#if defined(GL_EXT_shader_explicit_arithmetic_types_int16)", {"int16_t", "i16vec", "u16vec"}},
        {"#if defined(GL_ARB_gpu_shader_int64)", {"int64_t", "i64vec", "u64vec"}},
    };
    for (const auto& k : kinds) {
        const size_t start = src.find(k.block);
        if (start == std::string::npos) continue;
        const size_t end = src.find("#endif\n", start);
        if (end == std::string::npos) continue;
        const std::string body = src.substr(0, start) + src.substr(end + 7);
        bool used = false;
        for (const char* t : k.types) used |= body.find(t) != std::string::npos;
        if (!used) src = body;
    }
    return src;
}

/* Render targets are single-sampled here (no MSAA), and nouveau has no
 * ARB_texture_query_samples: textureSamples() is 1 */
std::string WithoutSampleQueries(std::string src) {
    const std::string ext = "#extension GL_ARB_texture_query_samples : require\n";
    if (const size_t at = src.find(ext); at != std::string::npos) src.erase(at, ext.size());
    for (size_t at; (at = src.find("textureSamples(")) != std::string::npos;) {
        size_t end = at + 15;
        for (int depth = 1; end < src.size() && depth; end++) depth += src[end] == '(' ? 1 : src[end] == ')' ? -1 : 0;
        src.replace(at, end - at, "1");
    }
    return src;
}

/* SPIR-V (Vulkan bindings: one "unified" number per resource, pipeline wide) -> GLSL 4.30:
 * storage buffers take their pipeline buffer index as GL binding, image+sampler pairs become
 * combined samplers on consecutive texture units, push constants a uniform block at binding 0.
 * Names get the stage prefix: GL links stages by name. */
std::string ToGlsl(std::vector<u32>&& spirv, Gow3::TranslatedStage& st, const char* prefix,
                   int& texture_unit, int& image_unit) {
    const auto& info = *st.info;
    const u32 u0 = st.start.unified, b0 = st.start.buffer;
    const u32 nbuf = u32(info.buffers.size()), nimg = u32(info.images.size());
    spirv_cross::CompilerGLSL glsl(std::move(spirv));
    spirv_cross::CompilerGLSL::Options opt;
    opt.version = 430;
    opt.es = false;
    opt.vulkan_semantics = false;
    opt.enable_420pack_extension = true;
    opt.emit_push_constant_as_uniform_buffer = true;
    opt.separate_shader_objects = true;
    glsl.set_common_options(opt);
    /* only what the code uses: shadPS4 declares 8/16-bit views of every formatted buffer */
    glsl.set_enabled_interface_variables(glsl.get_active_interface_variables());
    /* GL has no separate samplers: one combined sampler per (image, sampler) pair */
    glsl.build_dummy_sampler_for_combined_images();
    glsl.build_combined_image_samplers();
    const std::string pre = prefix;
    for (const auto& c : glsl.get_combined_image_samplers()) {
        const u32 ib = glsl.get_decoration(c.image_id, spv::DecorationBinding);
        const bool has_sampler = glsl.has_decoration(c.sampler_id, spv::DecorationBinding);
        const u32 sb = has_sampler ? glsl.get_decoration(c.sampler_id, spv::DecorationBinding) : 0;
        Gow3::TextureSlot slot{texture_unit++, int(ib - u0 - nbuf), has_sampler ? int(sb - u0 - nbuf - nimg) : -1};
        st.textures.push_back(slot);
        glsl.set_name(c.combined_id, pre + "tex" + std::to_string(slot.unit));
        glsl.set_decoration(c.combined_id, spv::DecorationBinding, slot.unit);
    }
    auto res = glsl.get_shader_resources();
    std::unordered_set<u32> renamed_types;
    for (const auto& r : res.storage_buffers) {
        const u32 ub = glsl.get_decoration(r.id, spv::DecorationBinding);
        glsl.unset_decoration(r.id, spv::DecorationDescriptorSet);
        glsl.set_decoration(r.id, spv::DecorationBinding, b0 + (ub - u0));
        /* several views of one buffer can share a block type: prefix each type once */
        if (renamed_types.insert(r.base_type_id).second) {
            const std::string type_name = glsl.get_name(r.base_type_id);
            glsl.set_name(r.base_type_id, pre + (type_name.empty() ? "blk" + std::to_string(r.base_type_id) : type_name));
        }
        glsl.set_name(r.id, pre + "buf" + std::to_string(r.id));
    }
    for (const auto& r : res.storage_images) {
        const u32 ub = glsl.get_decoration(r.id, spv::DecorationBinding);
        Gow3::ImageSlot slot{image_unit++, int(ub - u0 - nbuf)};
        st.images.push_back(slot);
        glsl.unset_decoration(r.id, spv::DecorationDescriptorSet);
        glsl.set_decoration(r.id, spv::DecorationBinding, slot.unit);
        glsl.set_name(r.id, pre + "img" + std::to_string(slot.unit));
    }
    for (const auto& r : res.push_constant_buffers) glsl.set_decoration(r.id, spv::DecorationBinding, 0);
    for (const auto& r : res.uniform_buffers) glsl.unset_decoration(r.id, spv::DecorationDescriptorSet);
    for (const auto& r : res.stage_outputs)
        if (glsl.has_decoration(r.id, spv::DecorationLocation))
            st.outputs.push_back({int(glsl.get_decoration(r.id, spv::DecorationLocation))});
    std::string out = WithoutSampleQueries(DropUnusedTypeExtensions(glsl.compile()));
    st.uses_base_instance = out.find("uniform int SPIRV_Cross_BaseInstance") != std::string::npos;
    /* A366: compiled with UAM's mul_zero_wins (third_party/uam compiler_iface.cpp looks for this line): every
     * multiply in FMZ mode, 0 * anything = 0, the GCN legacy multiplies (shadPS4's V_MUL_LEGACY_F32) */
    {
        size_t insert = out.find('\n');
        insert = insert == std::string::npos ? 0 : insert + 1;
        while (out.compare(insert, 10, "#extension") == 0) insert = out.find('\n', insert) + 1;
        out.insert(insert, "#define GOW3_FMZ 1\n");
    }
    return out;
}

} // namespace

namespace Gow3 {

/* GOW3_HASH_IGNORE_BEGIN */
bool GlslCacheGet(const std::vector<u32>& spirv, TranslatedStage& st, const char* prefix, int& texture_unit, int& image_unit);
void GlslCachePut(const TranslatedStage& st, int texture_unit, int image_unit);
/* GOW3_HASH_IGNORE_END */
void RuntimeInfoFor(Shader::RuntimeInfo& info, const AmdGpu::Regs& regs, HwStage stage) {
    BuildRuntimeInfo(info, regs, stage);
}

TranslatedStage TranslateStage(const AmdGpu::Regs& regs, HwStage hw, Shader::Backend::Bindings& bindings,
                               int& texture_unit, int& image_unit, const char* prefix) {
    const Shader::ShaderParams params = hw == HwStage::Vertex     ? AmdGpu::GetParams(regs.vs_program)
                                        : hw == HwStage::Fragment ? AmdGpu::GetParams(regs.ps_program)
                                                                  : AmdGpu::GetParams(regs.cs_program);
    TranslatedStage st;
    BuildRuntimeInfo(st.runtime, regs, hw);
    st.info = std::make_unique<Shader::Info>(hw, st.runtime.sw_stage, params);
    g_gow3_info_epoch++; /* ProgramSpec's memo is keyed by Info addresses (log 216) */
    st.start = bindings;
    Shader::Pools pools;
    const auto& profile = GlProfile();
    auto program = Shader::TranslateProgram(params.code, pools, *st.info, st.runtime, profile);
    auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, st.runtime, program, bindings);
/* GOW3_HASH_IGNORE_BEGIN */
    if (GlslCacheGet(spirv, st, prefix, texture_unit, image_unit)) return st; /* A206, gow3_glsl_cache.cpp */
/* GOW3_HASH_IGNORE_END */
    st.glsl = ToGlsl(std::move(spirv), st, prefix, texture_unit, image_unit);
/* GOW3_HASH_IGNORE_BEGIN */
    GlslCachePut(st, texture_unit, image_unit);
/* GOW3_HASH_IGNORE_END */
    return st;
}

} // namespace Gow3

extern "C" int gow3_shader_translate(const uint32_t* regs_raw, int stage, Gow3ShaderResult* out) {
    std::memset(out, 0, sizeof(*out));
    const auto& regs = *reinterpret_cast<const AmdGpu::Regs*>(regs_raw);
    try {
        const HwStage hw = stage == GOW3_STAGE_VERTEX     ? HwStage::Vertex
                           : stage == GOW3_STAGE_FRAGMENT ? HwStage::Fragment
                                                          : HwStage::Compute;
        Shader::Backend::Bindings bindings{};
        int units = 0, images = 0;
        auto st = Gow3::TranslateStage(regs, hw, bindings, units, images, "s_");
        out->hash = st.info->pgm_hash;
        out->glsl = strdup(st.glsl.c_str());
        return out->glsl != nullptr;
    } catch (const std::exception& e) {
        std::snprintf(out->error, sizeof(out->error), "%s", e.what());
    } catch (...) {
        std::snprintf(out->error, sizeof(out->error), "%s", gow3_shader_last_message());
    }
    return 0;
}

extern "C" void gow3_shader_free(Gow3ShaderResult* result) {
    std::free(result->glsl);
    result->glsl = nullptr;
}
