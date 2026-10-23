// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {

Id SubgroupScope(EmitContext& ctx) {
    return ctx.ConstU32(static_cast<u32>(spv::Scope::Subgroup));
}

Id EmitWarpId(EmitContext& ctx) {
    UNREACHABLE();
}

/* GOW3 (OpenGL): GLSL without Vulkan semantics has no subgroup operations, so a pixel shader
 * reads its 2x2 quad through fine derivatives instead. The lane in the quad comes from the pixel
 * position, and the 32-bit value travels as two 16-bit halves so the float math stays exact. */
static bool QuadEmulated(const EmitContext& ctx) {
    return ctx.sw_stage == SwStage::Fragment;
}

static std::pair<Id, Id> QuadPosition(EmitContext& ctx) {
    const Id coord{ctx.OpLoad(ctx.F32[4], ctx.frag_coord)};
    const Id one{ctx.ConstU32(1u)};
    const Id x{ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpConvertFToU(ctx.U32[1], ctx.OpCompositeExtract(ctx.F32[1], coord, 0)), one)};
    const Id y{ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpConvertFToU(ctx.U32[1], ctx.OpCompositeExtract(ctx.F32[1], coord, 1)), one)};
    return {x, y};
}

static Id QuadLane(EmitContext& ctx) {
    const auto [x, y] = QuadPosition(ctx);
    return ctx.OpBitwiseOr(ctx.U32[1], x, ctx.OpShiftLeftLogical(ctx.U32[1], y, ctx.ConstU32(1u)));
}

/* value of the quad lane `target` (0..3: x | y << 1) */
static Id QuadRead(EmitContext& ctx, Id value, Id target) {
    const auto [x, y] = QuadPosition(ctx);
    const Id one{ctx.ConstU32(1u)};
    const Id dx{ctx.OpFSub(ctx.F32[1], ctx.OpConvertUToF(ctx.F32[1], ctx.OpBitwiseAnd(ctx.U32[1], target, one)),
                           ctx.OpConvertUToF(ctx.F32[1], x))};
    const Id dy{ctx.OpFSub(ctx.F32[1],
                           ctx.OpConvertUToF(ctx.F32[1], ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpShiftRightLogical(ctx.U32[1], target, one), one)),
                           ctx.OpConvertUToF(ctx.F32[1], y))};
    const auto half = [&](Id bits) {
        const Id h{ctx.OpConvertUToF(ctx.F32[1], bits)};
        const Id row{ctx.OpFAdd(ctx.F32[1], h, ctx.OpFMul(ctx.F32[1], dx, ctx.OpDPdxFine(ctx.F32[1], h)))};
        const Id at{ctx.OpFAdd(ctx.F32[1], row, ctx.OpFMul(ctx.F32[1], dy, ctx.OpDPdyFine(ctx.F32[1], row)))};
        return ctx.OpConvertFToU(ctx.U32[1], ctx.OpFAdd(ctx.F32[1], at, ctx.ConstF32(0.5f)));
    };
    const Id lo{half(ctx.OpBitwiseAnd(ctx.U32[1], value, ctx.ConstU32(0xffffu)))};
    const Id hi{half(ctx.OpShiftRightLogical(ctx.U32[1], value, ctx.ConstU32(16u)))};
    return ctx.OpBitwiseOr(ctx.U32[1], lo, ctx.OpShiftLeftLogical(ctx.U32[1], hi, ctx.ConstU32(16u)));
}

Id EmitLaneId(EmitContext& ctx) {
    if (QuadEmulated(ctx)) {
        return QuadLane(ctx);
    }
    return ctx.OpLoad(ctx.U32[1], ctx.subgroup_local_invocation_id);
}

Id EmitQuadBroadcast(EmitContext& ctx, Id value, Id index) {
    if (QuadEmulated(ctx)) {
        return QuadRead(ctx, value, index);
    }
    return ctx.OpGroupNonUniformQuadBroadcast(ctx.U32[1], SubgroupScope(ctx), value, index);
}

Id EmitReadFirstLane(EmitContext& ctx, Id value) {
    return ctx.OpGroupNonUniformBroadcastFirst(ctx.U32[1], SubgroupScope(ctx), value);
}

Id EmitShuffle(EmitContext& ctx, Id value, Id index) {
    if (QuadEmulated(ctx)) { /* pixel shaders shuffle within their quad */
        return QuadRead(ctx, value, ctx.OpBitwiseAnd(ctx.U32[1], index, ctx.ConstU32(3u)));
    }
    return ctx.OpGroupNonUniformShuffle(ctx.U32[1], SubgroupScope(ctx), value, index);
}

Id EmitShuffleXor(EmitContext& ctx, Id value, Id mask) {
    if (QuadEmulated(ctx)) {
        return QuadRead(ctx, value,
                        ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpBitwiseXor(ctx.U32[1], QuadLane(ctx), mask), ctx.ConstU32(3u)));
    }
    return ctx.OpGroupNonUniformShuffleXor(ctx.U32[1], SubgroupScope(ctx), value, mask);
}

Id EmitReadLane(EmitContext& ctx, Id value, Id lane) {
    return ctx.OpGroupNonUniformBroadcast(ctx.U32[1], SubgroupScope(ctx), value, lane);
}

Id EmitWriteLane(EmitContext& ctx, Id value, Id write_value, u32 lane) {
    return ctx.u32_zero_value;
}

Id EmitBallot(EmitContext& ctx, Id bit) {
    const Id ballot{ctx.OpGroupNonUniformBallot(ctx.U32[4], SubgroupScope(ctx), bit)};
    return ctx.OpBitcast(ctx.U64, ctx.OpVectorShuffle(ctx.U32[2], ballot, ballot, 0, 1));
}

Id EmitBallotFindLsb(EmitContext& ctx, Id mask) {
    const Id value{ctx.OpCompositeConstruct(ctx.U32[4], ctx.OpBitcast(ctx.U32[2], mask),
                                            ctx.u32_zero_value, ctx.u32_zero_value)};
    return ctx.OpGroupNonUniformBallotFindLSB(ctx.U32[1], SubgroupScope(ctx), value);
}

Id EmitInverseBallot(EmitContext& ctx, Id mask) {
    const Id value{ctx.OpCompositeConstruct(ctx.U32[4], ctx.OpBitcast(ctx.U32[2], mask),
                                            ctx.u32_zero_value, ctx.u32_zero_value)};
    return ctx.OpGroupNonUniformInverseBallot(ctx.U1[1], SubgroupScope(ctx), value);
}

Id EmitGroupAny(EmitContext& ctx, Id bit) {
    return ctx.OpGroupNonUniformAny(ctx.U1[1], SubgroupScope(ctx), bit);
}

} // namespace Shader::Backend::SPIRV
