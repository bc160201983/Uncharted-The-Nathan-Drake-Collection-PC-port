// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <span>
#include "common/types.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/amdgpu/regs_vertex.h"

namespace Shader {

enum class HwStage : u32 {
    Fragment,
    Vertex,
    Geometry,
    Export,
    Hull,
    Local,
    Compute,
};

// Vertex intentionally comes after TCS/TES due to order of compilation
enum class SwStage : u32 {
    Fragment,
    TessellationControl,
    TessellationEval,
    Vertex,
    Geometry,
    Compute,
    NumLogicalStages
};

constexpr u32 MaxStageTypes = static_cast<u32>(SwStage::NumLogicalStages);
constexpr auto MaxEmulatedClipDistances = 4u;

constexpr HwStage StageFromIndex(size_t index) noexcept {
    return static_cast<HwStage>(index);
}

enum class Output : u8 {
    None,
    PointSize,
    EdgeFlag,
    KillFlag,
    GsCutFlag,
    RenderTargetIndex,
    ViewportIndex,
    CullDist0,
    CullDist1,
    CullDist2,
    CullDist3,
    CullDist4,
    CullDist5,
    CullDist6,
    CullDist7,
    ClipDist0,
    ClipDist1,
    ClipDist2,
    ClipDist3,
    ClipDist4,
    ClipDist5,
    ClipDist6,
    ClipDist7,
};
using OutputMap = std::array<Output, 4>;

struct SwVertexRuntimeInfo {
    u32 step_rate_0;
    u32 step_rate_1;
    u16 vertex_sgpr_offset{};
    u16 instance_sgpr_offset{};
    bool tess_emulated_primitive{};

    bool operator==(const SwVertexRuntimeInfo& other) const noexcept = default;
};

/// gow3: object motion vectors for temporal upscaling. G-buffer vertex shaders store their
/// clip-space positions per referenced vertex and read the previous frame's; the
/// fragment shader writes the screen-space difference to an extra color attachment.
struct MotionVectors {
    static constexpr u32 CurrentLocation = 30;  ///< varying: current clip position
    static constexpr u32 PreviousLocation = 31; ///< varying: previous clip position, z = valid
    static constexpr u32 Output = 7;            ///< color attachment index
    /// Per-draw parameters (u32x4: store base, load base, vertices per instance, flags) and
    /// the position array (vec4 per vertex; element 0 is scratch), fixed for the session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
    static constexpr u32 FlagStore = 1;
    static constexpr u32 FlagLoad = 2;
    /// gow3: Uncharted (the velocity pass camera): object motion for its G-buffer passes (one
    /// target, the scene depth, stencil writes), for the draws whose vertices the GPU wrote
    /// (skinned characters), instead of the 5-target G-buffer and bone palettes of the first
    /// games.
    static inline bool stencil_gate = false;
};

struct HwLocalRuntimeInfo {
    u32 ls_stride;

    bool operator==(const HwLocalRuntimeInfo& other) const noexcept = default;
};

struct HwExportRuntimeInfo {
    u32 vertex_data_size;

    bool operator==(const HwExportRuntimeInfo& other) const noexcept = default;
};

struct HwVertexRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    bool emulate_depth_negative_one_to_one{};
    bool clip_disable{};
    u32 user_clip_plane_mask{};
    /// gow3: object motion vectors (G-buffer draws), see MotionVectors below.
    bool motion_vectors{};

    bool operator==(const HwVertexRuntimeInfo& other) const noexcept = default;
};

struct SwTessControlRuntimeInfo {
    u32 hs_output_cp_stride;
    u32 num_input_control_points;
    u32 num_threads;
    AmdGpu::TessellationType tess_type;
    bool offchip_lds_enable;
    u32 ls_stride;
    u32 hs_output_base;

    bool operator==(const SwTessControlRuntimeInfo&) const = default;

    // It might be possible for a non-passthrough TCS to have these conditions, in some dumb
    // situation. In that case, it should be fine to assume passthrough and declare some extra
    // output control points and attributes that shouldnt be read by the TES anyways
    bool IsPassthrough() const {
        return hs_output_base == 0 && ls_stride == hs_output_cp_stride && num_threads == 1;
    };

    // regs.ls_hs_config.hs_output_control_points contains the number of threads, which
    // isn't exactly the number of output control points.
    // For passthrough shaders, the register field is set to 1, so use the number of
    // input control points
    u32 NumOutputControlPoints() const {
        return IsPassthrough() ? num_input_control_points : num_threads;
    }
};

struct SwTessEvalRuntimeInfo {
    u32 hs_output_cp_stride;
    AmdGpu::TessellationType tess_type;
    AmdGpu::TessellationTopology tess_topology;
    AmdGpu::TessellationPartitioning tess_partitioning;

    bool operator==(const SwTessEvalRuntimeInfo&) const noexcept = default;
};

static constexpr auto GsMaxOutputStreams = 4u;
using GsOutputPrimTypes = std::array<AmdGpu::GsOutputPrimitiveType, GsMaxOutputStreams>;
struct HwGeometryRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    u32 num_invocations{};
    u32 output_vertices{};
    u32 in_vertex_data_size{};
    u32 out_vertex_data_size{};
    AmdGpu::PrimitiveType in_primitive;
    GsOutputPrimTypes out_primitive;
    AmdGpu::GsScenario mode;
    std::span<const u32> vs_copy;
    u64 vs_copy_hash;

    bool operator==(const HwGeometryRuntimeInfo& other) const {
        return num_outputs == other.num_outputs && outputs == other.outputs &&
               num_invocations == other.num_invocations &&
               output_vertices == other.output_vertices && in_primitive == other.in_primitive &&
               std::ranges::equal(out_primitive, other.out_primitive) &&
               vs_copy_hash == other.vs_copy_hash;
    }
};

enum class MrtSwizzle : u8 {
    Identity = 0,
    Alt = 1,
    Reverse = 2,
    ReverseAlt = 3,
};
static constexpr u32 MaxColorBuffers = 8;

struct PsColorBuffer {
    AmdGpu::DataFormat data_format : 6;
    AmdGpu::NumberFormat num_format : 4;
    AmdGpu::NumberConversion num_conversion : 3;
    AmdGpu::ShaderExportFormat export_format : 4;
    // GCN applies blend factors to min/max ops while Vulkan ignores them. For the self-scaled
    // pattern min/max(src*src, dst*dst) the shader squares its color output instead, keeping
    // the attachment in the squared domain end to end.
    u32 blend_self_scale : 1; ///< gow3: unused, kept so cached shader keys stay valid
    AmdGpu::CompMapping swizzle;

    bool operator==(const PsColorBuffer& other) const = default;
};

struct HwFragmentRuntimeInfo {
    struct PsInput {
        u8 param_index;
        bool is_default;
        bool is_flat;
        u8 default_value;

        bool IsDefault() const {
            return is_default && !is_flat;
        }

        bool IsPassthrough() const {
            return is_default && is_flat;
        }

        bool operator==(const PsInput&) const noexcept = default;
    };
    AmdGpu::PsInput en_flags;
    AmdGpu::PsInput addr_flags;
    u32 num_inputs;
    std::array<PsInput, 32> inputs;
    std::array<PsColorBuffer, MaxColorBuffers> color_buffers;
    AmdGpu::ShaderExportFormat z_export_format;
    u8 num_samples{1};
    u8 mrtz_mask{};
    bool front_face_all_bits{false};
    bool dual_source_blending{false};
    bool clip_distance_emulation{false};
    /// gow3: writes the object motion vector to MotionVectors::Output.
    bool motion_vectors{false};
    /// gow3 21 Dec 2026: guest DB_SHADER_CONTROL.DEPTH_BEFORE_SHADER asked for early fragment
    /// tests (EarlyFragmentTestsEnabled, emit_spirv.cpp).
    bool depth_before_shader{false};

    bool operator==(const HwFragmentRuntimeInfo& other) const noexcept {
        return std::ranges::equal(color_buffers, other.color_buffers) &&
               en_flags == other.en_flags && addr_flags == other.addr_flags &&
               num_inputs == other.num_inputs && z_export_format == other.z_export_format &&
               num_samples == other.num_samples && mrtz_mask == other.mrtz_mask &&
               front_face_all_bits == other.front_face_all_bits &&
               dual_source_blending == other.dual_source_blending &&
               clip_distance_emulation == other.clip_distance_emulation &&
               motion_vectors == other.motion_vectors &&
               depth_before_shader == other.depth_before_shader &&
               std::ranges::equal(inputs.begin(), inputs.begin() + num_inputs, other.inputs.begin(),
                                  other.inputs.begin() + num_inputs);
    }
};

/// gow3 6 Nov 2026 (on by default with the PS4 LDS bounds checks, GOW3_LDS_SIZE_KEY=0: off): the
/// shared memory size is part of a compute permutation's key. It sizes the shader's shared array (and bounds its accesses,
/// SharedMemoryBoundsPass), and the same shader is dispatched with different sizes: without it a
/// permutation built for a smaller size served larger ones, whose accesses then ran past the array.
inline bool& LdsSizeKey() {
    static bool value = [] {
        const char* env = std::getenv("GOW3_LDS_SIZE_KEY");
        return !(env && env[0] == '0');
    }();
    return value;
}

struct HwComputeRuntimeInfo {
    u32 shared_memory_size;
    std::array<u32, 3> workgroup_size;
    std::array<bool, 3> tgid_enable;

    bool operator==(const HwComputeRuntimeInfo& other) const noexcept {
        return workgroup_size == other.workgroup_size && tgid_enable == other.tgid_enable &&
               (!LdsSizeKey() || shared_memory_size == other.shared_memory_size);
    }
};

/// gow3 5 Nov 2026 (GitHub #350 #362 #353 and the NVIDIA "device lost" group: the GPU is lost in
/// long runs of the effect skinning shaders): cs 8f067540 and 7d7e7206 run 1024-thread
/// workgroups. Compiled to 64 registers per thread, one such workgroup needs an SM's whole
/// register file, and NVIDIA's scheduler then intermittently faults under load. Those two share
/// nothing between their threads (no LDS, no barriers, no atomics; each thread's index is
/// WorkgroupId.x * 1024 + LocalInvocationId.x: analysis/optimization-1028/DISPATCH-MERGE.md), so
/// each guest workgroup runs as 4 host workgroups of 256 and the dispatch has 4 times the
/// workgroups in X; the shader rebuilds the guest IDs. Set by the pipeline cache: on for NVIDIA's
/// driver; GOW3_WORKGROUP_SPLIT=0: off, =1: on for every driver.
inline bool& WorkgroupSplitOn() {
    static bool on = false;
    return on;
}
inline bool WorkgroupSplitListed(u64 pgm_hash) {
    return WorkgroupSplitOn() && (pgm_hash == 0x8f067540 || pgm_hash == 0x7d7e7206);
}
/// How many host workgroups one guest workgroup runs as (1: unchanged).
inline u32 WorkgroupSplit(u64 pgm_hash, const std::array<u32, 3>& size) {
    constexpr u32 HostSize = 256;
    if (!WorkgroupSplitListed(pgm_hash) || size[1] != 1 || size[2] != 1 || size[0] <= HostSize ||
        size[0] % HostSize != 0) {
        return 1;
    }
    return size[0] / HostSize;
}

/// gow3 21 Dec 2026: shader optimization switches. Each is a process-wide setting fixed by the
/// pipeline cache before the first shader compiles. Switches that change emitted SPIR-V (the
/// uniform buffers, fragment contraction and relaxed float modes) add a suffix to the shader's
/// cache name (vk_pipeline_serialization.cpp, ShaderBinaryName), so a binary compiled under one
/// setting is never loaded under another; the default-off switches leave the default cache names
/// and existing caches valid.
///
/// Early fragment testing: adapted from shadPS4 PR #5264 (TheTurtle,
/// 7d28d2790bf1fffacb35a3035dddf9b9cccb84dc, 2026-10-05). The guest's
/// DB_SHADER_CONTROL.DEPTH_BEFORE_SHADER bit asks for the depth/stencil tests before the fragment
/// shader runs, so the GPU can reject hidden fragments without shading them. SPIR-V requests it
/// with ExecutionMode EarlyFragmentTests on the fragment entry point (emit_spirv.cpp). Default on,
/// since it follows the guest's request; GOW3_EARLY_FRAGMENT_TESTS=0 turns it off for an A/B run.
inline bool& EarlyFragmentTestsEnabled() {
    static bool on = true;
    return on;
}
/// Flattened user data (srt_flatbuf) as a fixed 64 KiB uniform block: adapted from The Last of Us
/// Remastered's FlatbufUniform (Caio Magalhaes, ravencaio/tlou-remastered-pc 8e3b3a1, 2026-11-23),
/// opt-in here with GOW3_FLATBUF_UBO=1 (default off; Uncharted is not measured). A shader's scalar
/// constant reads then go through the constant cache instead of a storage buffer's L1 path.
/// On a GTX 1050 Ti at 1080p TLOU measured the main menu 48.5-49.9 -> 56.3-57.4 FPS and GPU frame
/// time 20.4 -> 17.7 ms (a particle shader reading ~64 constants a pixel: 3.47 -> 1.85 ms). On
/// Windows with an RX 9070 XT the TLOU author saw particles as coloured squares with this on and
/// fixed them by returning to the storage buffer; the cause was not found, so this port keeps the
/// switch off unless asked for. Needs uniformBufferStandardLayout (4-byte array stride) and
/// maxUniformBufferRange >= 64 KiB; the pipeline cache rejects the switch otherwise.
inline bool& FlatbufUniform() {
    static bool on = false;
    return on;
}
/// Guest buffers a shader reads only with scalar constant loads (s_buffer_load, ReadConstBuffer)
/// as uniform blocks as well: The Last of Us Remastered's ConstBufferUniform (Caio Magalhaes,
/// 9c4df10, 2026-12-06). GOW3_CONST_UBO=1 (default off, needs GOW3_FLATBUF_UBO=1). TLOU measured
/// the GTX 1050 Ti main menu at 16.5 -> 14.9 ms GPU a frame, nothing beyond noise on its recorded
/// routes, so it stayed opt-in. A bound buffer larger than the 64 KiB block reads zeros past
/// 64 KiB where the storage-buffer binding saw data (logged once per binding in BindBuffers).
/// The HDR10 tone pass (HasFixedBufferDescriptors, resource.h) is excluded: it can be drawn with
/// the statically compiled replacement module gow3_pc/hdr/fs_3371ae8d_hdr.spv, which declares
/// guest bindings 0 and 1 as storage buffers, so its translated guest buffers must stay storage
/// buffers too.
inline bool& ConstBufferUniform() {
    static bool on = false;
    return on;
}
/// Fragment shaders' float ops without the NoContraction decoration, so the driver may fuse a
/// translated v_mad/v_mac multiply-add into an FMA: The Last of Us Remastered's FragmentContraction
/// (Caio Magalhaes, 5d9155c, 2026-12-06). GOW3_FS_CONTRACT=1 (default off). GCN's v_mad is unfused,
/// so the fused result can differ in the last bit; vertex shaders stay exact. TLOU measured the
/// final tonemap pass 0.77 -> 0.70 ms on a GTX 1050 Ti and nothing else measurable, so it stayed
/// off by default.
inline bool& FragmentContraction() {
    static bool on = false;
    return on;
}
/// Fragment shaders without the DenormFlushToZero and SignedZeroInfNanPreserve execution modes and
/// without NoContraction, for drivers whose compiler holds back on them: Unicorn Overlord's
/// relaxed_fragment_float (hachi23, unicorn_overlord_pc a8a0287, 2026-11-10, PR #74), which enabled
/// it by default on AMD's Windows driver only. Here GOW3_RELAXED_FLOAT=1 opts in on any driver
/// (default off). The upstream measurement on an RX 9070 XT was a 127-tap blur at 3.7 -> 0.4 ms a
/// frame; it changes denormal, NaN and rounding behaviour in fragment shaders. Rounding modes are
/// kept; vertex/compute stages keep the exact modes.
inline bool& RelaxedFragmentFloat() {
    static bool on = false;
    return on;
}
/// The declared size of a uniform-block shader constant buffer. Uniform blocks cannot have a
/// runtime array; 64 KiB is maxUniformBufferRange on NVIDIA and AMD (and the pipeline cache checks
/// the device advertises at least this much).
constexpr u32 FlatbufUniformBytes = 65536;

/**
 * Stores information relevant to shader compilation sourced from liverpool registers.
 * It may potentially differ with the same shader module so must be checked.
 * It's also possible to store any other custom information that needs to be part of shader key.
 */
struct RuntimeInfo {
    SwStage sw_stage;
    HwStage hw_stage;
    struct Properties {
        AmdGpu::FpDenormMode fp_denorm_mode32;
        AmdGpu::FpDenormMode fp_denorm_mode16_64;
        AmdGpu::FpRoundMode fp_round_mode32;
        AmdGpu::FpRoundMode fp_round_mode16_64;
        u32 num_user_data;
        u32 num_input_vgprs;
        u32 num_allocated_vgprs;
        bool operator==(const Properties&) const noexcept = default;
    } props;
    union SwInfo {
        SwVertexRuntimeInfo vs;
        SwTessControlRuntimeInfo tcs;
        SwTessEvalRuntimeInfo tes;
    } sw;
    union HwInfo {
        HwLocalRuntimeInfo ls;
        HwExportRuntimeInfo es;
        HwGeometryRuntimeInfo gs;
        HwVertexRuntimeInfo vs;
        HwFragmentRuntimeInfo fs;
        HwComputeRuntimeInfo cs;
    } hw;

    void Initialize(HwStage stage, SwStage l_stage) {
        memset(this, 0, sizeof(*this));
        this->hw_stage = stage;
        this->sw_stage = l_stage;
        if (stage == HwStage::Fragment) {
            hw.fs.num_samples = 1;
        }
    }

    bool operator==(const RuntimeInfo& other) const noexcept {
        return hw_stage == other.hw_stage && sw_stage == other.sw_stage && props == other.props &&
               HasSameSwInfo(other.sw) && HasSameHwInfo(other.hw);
    }

    bool HasSameSwInfo(const SwInfo& other) const noexcept {
        switch (sw_stage) {
        case SwStage::Vertex:
            return sw.vs == other.vs;
        case SwStage::TessellationControl:
            return sw.tcs == other.tcs;
        case SwStage::TessellationEval:
            return sw.tes == other.tes;
        default:
            return true;
        }
    }

    bool HasSameHwInfo(const HwInfo& other) const noexcept {
        switch (hw_stage) {
        case HwStage::Local:
            return hw.ls == other.ls;
        case HwStage::Export:
            return hw.es == other.es;
        case HwStage::Geometry:
            return hw.gs == other.gs;
        case HwStage::Vertex:
            return hw.vs == other.vs;
        case HwStage::Fragment:
            return hw.fs == other.fs;
        case HwStage::Compute:
            return hw.cs == other.cs;
        default:
            return true;
        }
    }

    void InitFromTessConstants(Shader::TessellationDataConstantBuffer& tess_constants) {
        if (sw_stage == SwStage::TessellationControl) {
            sw.tcs.hs_output_cp_stride = tess_constants.hs_cp_stride;
            sw.tcs.ls_stride = tess_constants.ls_stride;
            sw.tcs.hs_output_base = tess_constants.hs_output_base;
        } else if (sw_stage == SwStage::TessellationEval) {
            sw.tes.hs_output_cp_stride = tess_constants.hs_cp_stride;
        }
    }
};

} // namespace Shader

template <>
struct fmt::formatter<Shader::HwStage> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(const Shader::HwStage stage, format_context& ctx) const {
        constexpr static std::array names = {"fs", "vs", "gs", "es", "hs", "ls", "cs"};
        return fmt::format_to(ctx.out(), "{}", names[static_cast<size_t>(stage)]);
    }
};
