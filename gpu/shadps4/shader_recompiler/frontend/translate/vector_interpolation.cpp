// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/profile.h"

#include <atomic>
#include <cstdio>

namespace Shader::Gcn {

using Interpolation = Info::Interpolation;

static Interpolation GetInterpolation(IR::Attribute attribute) {
    switch (attribute) {
    case IR::Attribute::BaryCoordNoPersp:
        return {Qualifier::NoPerspective, Qualifier::None};
    case IR::Attribute::BaryCoordNoPerspCentroid:
        return {Qualifier::NoPerspective, Qualifier::Centroid};
    case IR::Attribute::BaryCoordNoPerspSample:
        return {Qualifier::NoPerspective, Qualifier::Sample};
    case IR::Attribute::BaryCoordSmooth:
        return {Qualifier::Smooth, Qualifier::None};
    case IR::Attribute::BaryCoordSmoothCentroid:
        return {Qualifier::Smooth, Qualifier::Centroid};
    case IR::Attribute::BaryCoordSmoothSample:
        return {Qualifier::Smooth, Qualifier::Sample};
    case IR::Attribute::BaryCoordPullModel:
        return {Qualifier::Smooth, Qualifier::None};
    default:
        UNREACHABLE_MSG("Unhandled barycentric attribute {}", NameOf(attribute));
    }
}

static constexpr std::array DefaultValTable = {
    std::array{0.0f, 0.0f, 0.0f, 0.0f},
    std::array{0.0f, 0.0f, 0.0f, 1.0f},
    std::array{1.0f, 1.0f, 1.0f, 0.0f},
    std::array{1.0f, 1.0f, 1.0f, 1.0f},
};

void Translator::EmitVectorInterpolation(const GcnInst& inst) {
    switch (inst.opcode) {
        // VINTRP
    case Opcode::V_INTERP_P1_F32:
        return V_INTERP_P1_F32(inst);
    case Opcode::V_INTERP_P2_F32:
        return V_INTERP_P2_F32(inst);
    case Opcode::V_INTERP_MOV_F32:
        return V_INTERP_MOV_F32(inst);
    default:
        LogMissingOpcode(inst);
    }
}

// VINTRP

void Translator::V_INTERP_P1_F32(const GcnInst& inst) {
    if (!profile.needs_manual_interpolation) {
        return;
    }
    const u32 attr_index = inst.control.vintrp.attr;
    const auto& attr = runtime_info.hw.fs.inputs[attr_index];
    if (attr.IsDefault()) {
        return;
    }
    // VDST = P10 * VSRC + P0
    const IR::Attribute attrib = IR::Attribute::Param0 + attr_index;
    const IR::F32 p0 = ir.GetAttribute(attrib, inst.control.vintrp.chan, 0);
    const IR::F32 p1 = ir.GetAttribute(attrib, inst.control.vintrp.chan, 1);
    const IR::F32 i = GetSrc<IR::F32>(inst.src[0]);
    const IR::F32 result = ir.FPFma(ir.FPSub(p1, p0), i, p0);
    SetDst(inst.dst[0], result);
}

void Translator::V_INTERP_P2_F32(const GcnInst& inst) {
    const u32 attr_index = inst.control.vintrp.attr;
    const IR::Attribute attrib = IR::Attribute::Param0 + attr_index;
    const auto& attr = runtime_info.hw.fs.inputs[attr_index];
    auto& interp = info.fs_interpolation[attr_index];
    if (attr.IsDefault()) {
        SetDst(inst.dst[0],
               ir.Imm32(DefaultValTable[attr.default_value][inst.control.vintrp.chan]));
        return;
    }
    ASSERT(!attr.is_flat);
    if (!profile.needs_manual_interpolation) {
        interp = GetInterpolation(vgpr_to_interp[inst.src[0].code]);
        SetDst(inst.dst[0], ir.GetAttribute(attrib, inst.control.vintrp.chan));
        return;
    }
    // VDST = P20 * VSRC + VDST
    const IR::F32 p0 = ir.GetAttribute(attrib, inst.control.vintrp.chan, 0);
    const IR::F32 p2 = ir.GetAttribute(attrib, inst.control.vintrp.chan, 2);
    const IR::F32 j = GetSrc<IR::F32>(inst.src[0]);
    const IR::F32 result = ir.FPFma(ir.FPSub(p2, p0), j, GetSrc<IR::F32>(inst.dst[0]));
    interp.primary = Qualifier::PerVertex;
    SetDst(inst.dst[0], result);
}

void Translator::V_INTERP_MOV_F32(const GcnInst& inst) {
    const u32 attr_index = inst.control.vintrp.attr;
    const IR::Attribute attrib = IR::Attribute::Param0 + attr_index;
    const auto& attr = runtime_info.hw.fs.inputs[attr_index];
    auto& interp = info.fs_interpolation[attr_index];
    const u32 src_select = inst.src[0].code;
    ASSERT_MSG(src_select < 3, "Invalid V_INTERP_MOV_F32 selector {}", src_select);
    if (attr.IsDefault()) {
        SetDst(inst.dst[0], src_select == 2 ? ir.Imm32(DefaultValTable[attr.default_value]
                                                                      [inst.control.vintrp.chan])
                                            : ir.Imm32(0.0f));
        return;
    }
    if (!profile.supports_amd_shader_explicit_vertex_parameter &&
        !profile.supports_fragment_shader_barycentric) {
        // bbport: no per-vertex attribute access (NVIDIA Pascal, GTX 10xx: issues #7, #9).
        // P10/P20 are the attribute's differences across the triangle; a shader reading them
        // rebuilds the attribute by hand (P0 + P10 * I + P20 * J). Hand it the hardware-
        // interpolated value as P0 and zero differences: the result is the same interpolated
        // value, where the assert used to stop the game.
        const u64 bit = u64(1) << attr_index;
        if (src_select != 2) {
            static std::atomic<u32> reported{0};
            if (!(interp_delta_fallback_attrs & bit) &&
                reported.fetch_add(1, std::memory_order_relaxed) < 16) {
                std::printf("Shader: ps %016llx reads attribute %u differences (V_INTERP_MOV_F32 "
                            "P%u0) without per-vertex attributes: approximated\n",
                            static_cast<unsigned long long>(info.pgm_hash), attr_index,
                            src_select + 1);
            }
            interp_delta_fallback_attrs |= bit;
            if (!attr.is_flat &&
                (interp.primary == Qualifier::None || interp.primary == Qualifier::Flat)) {
                interp.primary = Qualifier::Smooth;
            }
            SetDst(inst.dst[0], ir.Imm32(0.0f));
            return;
        }
        if (!(interp_delta_fallback_attrs & bit) && interp.primary == Qualifier::None) {
            interp.primary = Qualifier::Flat;
        }
        SetDst(inst.dst[0], ir.GetAttribute(attrib, inst.control.vintrp.chan));
        return;
    }
    // VSRC 0=P10, 1=P20, 2=P0
    interp.primary = Qualifier::PerVertex;
    IR::F32 result = ir.GetAttribute(attrib, inst.control.vintrp.chan, (src_select + 1) % 3);
    if (src_select != 2 && !attr.IsPassthrough()) {
        const IR::F32 p0 = ir.GetAttribute(attrib, inst.control.vintrp.chan, 0);
        result = ir.FPSub(result, p0);
    }
    SetDst(inst.dst[0], result);
}

} // namespace Shader::Gcn
