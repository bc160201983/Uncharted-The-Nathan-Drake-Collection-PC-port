// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-FileCopyrightText: Copyright 2026 Caio Magalhães (ravencaio)
// SPDX-License-Identifier: GPL-2.0-or-later

// gow3 21 Dec 2026: ported from The Last of Us Remastered's ao_center_texel_pass.cpp
// (ravencaio/tlou-remastered-pc commit 37a23ff, GPL-2.0-or-later, "The Last of Us Remastered:
// ambient occlusion centers read on a texel's center (#58)"). The original vertical-stripes fix
// was found by Guistevan (TLOU PR #232); Caio Magalhães/ravencaio integrated it as a recompiler
// pass.
//
// The Uncharted collection computes its screen-space ambient occlusion in half-size compute
// passes. Those shaders read the center depth (and normals, and in one variant an auxiliary
// integer image) of each mask pixel at u = (x + 0.5) * s, where s is the mask's texel size from
// the shader's constants. For a half-size mask that coordinate lies exactly on the boundary
// between the full-size source texels 2x and 2x + 1. With a point sampler, RTX GPUs choose one
// or the other neighbor in a repeating pattern, producing vertical stripes fixed to the screen
// (the same defect TLOU #58 fixes). s is not exact in floating point, so u lands a little before
// or after the boundary depending on x, and different GPUs round that error differently.
//
// This pass rewrites only the center reads of the recognized ambient occlusion shaders. Each
// center read is moved to the center of the texel exact arithmetic gives,
// floor((2x + 1) * width / (2 * mask width)), using the mask width the shader itself encodes
// (1 / s rounded). The sample stays an ImageSampleRaw with the same image, sampler, lod,
// conversions and return type; only its normalized coordinate is changed. The occlusion
// kernel's reads at offsets from the center are left untouched (they use a different coordinate
// expression), and sampler filters are not modified.
//
// Hash verification (U2 1.02 game files, read-only disassembly):
//   0xd0aca433: 2688-byte compute shader with two center reads at one shared center coordinate
//               (two f32 images: depth and normals). IMAGE_SAMPLE_LZ at 0x50 and 0x58 read from
//               v7, computed as texel_size * (0.5 + float(id)).
//   0xa0b87e41: 3792-byte compute shader with three center reads at one shared center coordinate
//               (one u32 image plus f32 depth and f32 normals). IMAGE_SAMPLE_LZ at 0x48, 0xc4
//               and 0xcc read from v10, computed the same way.
//   0x3f1210b1: 2692-byte and 0x12ed77bf: 1144-byte compute shaders are the v1.00 counterparts
//               listed as SSAO variants by Mevlock (commit b09c99e2 and the shader location
//               indexes). Their binaries are not part of the local v1.02 install and were not
//               disassembled here, so they are matched conservatively: the pass accepts exactly
//               two or three center reads that all share one identical center coordinate and
//               otherwise logs once and leaves the shader unchanged.
//
// Unknown hashes, malformed/partial matches, samples with offsets/gather/fetch flags,
// unnormalized coordinates and center reads that do not share one coordinate are never
// modified. GOW3_AO_CENTER_TEXEL=0: off (the game's original coordinates).

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

namespace {

// The four Uncharted collection SSAO compute variants Mevlock listed (b09c99e2):
//   1.00: 0x3f1210b1, 0x12ed77bf
//   1.02: 0xd0aca433, 0xa0b87e41
constexpr std::array<u64, 4> AmbientOcclusionShaders = {
    0x3f1210b1ULL, 0x12ed77bfULL, 0xd0aca433ULL, 0xa0b87e41ULL,
};

enum class CenterLayout {
    Two,       // verified for 0xd0aca433: depth + normals
    Three,     // verified for 0xa0b87e41: auxiliary u32 image + depth + normals
    TwoOrThree // v1.00 hashes: exactly one of the two layouts above, sharing one coordinate
};

std::size_t HashIndex(u64 pgm_hash) {
    for (std::size_t i = 0; i < AmbientOcclusionShaders.size(); ++i) {
        if (AmbientOcclusionShaders[i] == pgm_hash) {
            return i;
        }
    }
    return AmbientOcclusionShaders.size();
}

CenterLayout ExpectedLayout(u64 pgm_hash) {
    if (pgm_hash == 0xd0aca433ULL) {
        return CenterLayout::Two;
    }
    if (pgm_hash == 0xa0b87e41ULL) {
        return CenterLayout::Three;
    }
    return CenterLayout::TwoOrThree;
}

bool AoCenterTexelOn() {
    const char* env = std::getenv("GOW3_AO_CENTER_TEXEL");
    return !(env && std::strcmp(env, "0") == 0);
}

void ReportOnce(u64 pgm_hash, bool changed, const char* what) {
    const std::size_t index = HashIndex(pgm_hash);
    if (index >= AmbientOcclusionShaders.size()) {
        return;
    }
    static std::atomic<u32> reported_changed{0};
    static std::atomic<u32> reported_unchanged{0};
    const u32 bit = 1u << index;
    std::atomic<u32>& reported = changed ? reported_changed : reported_unchanged;
    if ((reported.fetch_or(bit) & bit) != 0) {
        return;
    }
    std::printf("Shader: cs %#llx (ambient occlusion centers): %s\n",
                static_cast<unsigned long long>(pgm_hash), what);
    std::fflush(stdout);
}

bool IsImmediate(const IR::Value& value, float f) {
    return value.IsImmediate() && value.Type() == IR::Type::F32 && value.F32() == f;
}

/// A coordinate of the form s * (0.5 + float(id)), in either order.
struct CenterCoord {
    IR::Value texel_size;
    IR::Value thread;
};

bool MatchCenterCoord(const IR::Value& coord, CenterCoord& out) {
    IR::Inst* const mul = coord.TryInst();
    if (!mul || mul->GetOpcode() != IR::Opcode::FPMul32) {
        return false;
    }
    for (u32 side = 0; side < 2; ++side) {
        IR::Inst* const add = mul->Arg(side).TryInst();
        if (!add || add->GetOpcode() != IR::Opcode::FPAdd32) {
            continue;
        }
        for (u32 term = 0; term < 2; ++term) {
            IR::Inst* const convert = add->Arg(term).TryInst();
            if (IsImmediate(add->Arg(1 - term), 0.5f) && convert &&
                convert->GetOpcode() == IR::Opcode::ConvertF32U32) {
                out.texel_size = mul->Arg(1 - side);
                out.thread = convert->Arg(0);
                return true;
            }
        }
    }
    return false;
}

bool SameCenterCoordinate(const std::array<CenterCoord, 2>& a,
                          const std::array<CenterCoord, 2>& b) {
    for (u32 axis = 0; axis < 2; ++axis) {
        if (a[axis].texel_size != b[axis].texel_size || a[axis].thread != b[axis].thread) {
            return false;
        }
    }
    return true;
}

} // namespace

bool AoCenterTexel(u64 pgm_hash) {
    return HashIndex(pgm_hash) < AmbientOcclusionShaders.size() && AoCenterTexelOn();
}

void AoCenterTexelPass(IR::Program& program) {
    if (!AoCenterTexel(program.info.pgm_hash)) {
        return;
    }
    const u64 pgm_hash = program.info.pgm_hash;

    // Every sample that reads its coordinate at the mask pixel's boundary: the center reads.
    // The occlusion kernel's reads at offsets from the center do not match this shape.
    struct Center {
        IR::Inst* sample;
        IR::Inst* address;
        std::array<CenterCoord, 2> coords;
    };
    std::vector<Center> centers;
    bool unsupported_center_shape = false;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::ImageSampleRaw) {
                continue;
            }
            const auto flags = inst.Flags<IR::TextureInstInfo>();
            IR::Inst* const address = inst.Arg(2).TryInst();
            Center center{&inst, address, {}};
            if (!address || address->GetOpcode() != IR::Opcode::CompositeConstructF32x4 ||
                !MatchCenterCoord(address->Arg(0), center.coords[0]) ||
                !MatchCenterCoord(address->Arg(1), center.coords[1])) {
                continue;
            }
            if (!flags.is_unnormalized && !flags.has_offset && !flags.is_gather) {
                centers.push_back(center);
            } else {
                // A center-shaped sample with an unsupported texture instruction means this is not
                // the expected shader code: do not touch a partial match.
                unsupported_center_shape = true;
            }
        }
    }

    const CenterLayout layout = ExpectedLayout(pgm_hash);
    bool recognized = false;
    switch (layout) {
    case CenterLayout::Two:
        recognized = centers.size() == 2;
        break;
    case CenterLayout::Three:
        recognized = centers.size() == 3;
        break;
    case CenterLayout::TwoOrThree:
        recognized = centers.size() == 2 || centers.size() == 3;
        break;
    }
    recognized = recognized && !unsupported_center_shape;
    if (recognized) {
        // All center reads are the depth/normals (and auxiliary image) of the same mask pixel:
        // they must share one identical center coordinate.
        for (const Center& center : centers) {
            if (!SameCenterCoordinate(centers.front().coords, center.coords)) {
                recognized = false;
                break;
            }
        }
    }
    if (!recognized) {
        ReportOnce(pgm_hash, false, "not the expected code, left as it is");
        return;
    }

    for (const Center& center : centers) {
        IR::Inst* const sample = center.sample;
        IR::IREmitter ir{*sample->GetParent(), IR::Block::InstructionList::s_iterator_to(*sample)};
        IR::TextureInstInfo query_flags{};
        const auto flags = sample->Flags<IR::TextureInstInfo>();
        query_flags.is_array.Assign(flags.is_array.Value());
        query_flags.is_r128.Assign(flags.is_r128.Value());
        const IR::Value size =
            ir.ImageQueryDimension(sample->Arg(0), ir.Imm32(0u), ir.Imm1(false), query_flags);
        // A copy of the address (other reads may share it), with the two centers replaced.
        IR::Value coords[4];
        for (u32 i = 0; i < 4; ++i) {
            coords[i] = center.address->Arg(i);
        }
        for (u32 axis = 0; axis < 2; ++axis) {
            const CenterCoord& coord = center.coords[axis];
            const IR::U32 source{ir.CompositeExtract(size, axis)};
            const IR::F32 texel_size{coord.texel_size};
            const IR::U32 target = ir.UMax(
                IR::U32{ir.ConvertFToU(32, ir.FPRoundEven(ir.FPRecip(texel_size)))},
                ir.Imm32(1u));
            const IR::U32 twice_plus_one{ir.IAdd(
                IR::U32{ir.ShiftLeftLogical(IR::U32{coord.thread}, ir.Imm32(1u))}, ir.Imm32(1u))};
            const IR::U32 numerator{ir.IMul(twice_plus_one, source)};
            const IR::U32 denominator{ir.ShiftLeftLogical(target, ir.Imm32(1u))};
            const IR::U32 texel = ir.UMin(ir.IDiv(numerator, denominator),
                                          IR::U32{ir.ISub(source, ir.Imm32(1u))});
            const IR::F32 center{
                ir.FPAdd(IR::F32{ir.ConvertUToF(32, 32, texel)}, ir.Imm32(0.5f))};
            coords[axis] = ir.FPDiv(center, IR::F32{ir.ConvertUToF(32, 32, source)});
        }
        sample->SetArg(2, ir.CompositeConstruct(coords[0], coords[1], coords[2], coords[3]));
    }
    ReportOnce(pgm_hash, true,
               "the center reads at the center of the texel each mask pixel covers (TLOU #58)");
}

} // namespace Shader::Optimization
