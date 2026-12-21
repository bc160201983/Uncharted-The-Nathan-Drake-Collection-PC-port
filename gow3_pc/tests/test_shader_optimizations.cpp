// SPDX-License-Identifier: GPL-2.0-or-later
// Shader optimization switches (runtime_info.h): SPIR-V emission and uniform-buffer decisions.
// No Vulkan device, game or window is needed: this exercises the SPIR-V backend on small IR programs
// and checks the instructions/decorations the switches add or remove.
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/resource.h"

namespace {

using Shader::IR::IREmitter;

// SPIR-V 1.6 unified1 enumerant values (sirit's spirv.hpp11).
constexpr u32 OpExecutionMode = 16;
constexpr u32 OpVariable = 59;
constexpr u32 OpDecorate = 71;
constexpr u32 StorageClassUniform = 2;
constexpr u32 StorageClassStorageBuffer = 12;
constexpr u32 ExecutionModeEarlyFragmentTests = 9;
constexpr u32 ExecutionModeDepthReplacing = 12;
constexpr u32 ExecutionModeDenormFlushToZero = 4460;
constexpr u32 ExecutionModeSignedZeroInfNanPreserve = 4461;
constexpr u32 DecorationNoContraction = 42;

int failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition);     \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

bool HasExecutionMode(const std::vector<u32>& code, u32 mode) {
    for (size_t i = 5; i + 1 < code.size();) {
        const u32 word_count = code[i] >> 16;
        const u32 opcode = code[i] & 0xFFFFu;
        if (word_count == 0 || i + word_count > code.size()) {
           break;
        }
        if (opcode == OpExecutionMode && word_count >= 3 && code[i + 2] == mode) {
            return true;
        }
        i += word_count;
    }
    return false;
}

bool HasDecoration(const std::vector<u32>& code, u32 decoration) {
    for (size_t i = 5; i + 1 < code.size();) {
        const u32 word_count = code[i] >> 16;
        const u32 opcode = code[i] & 0xFFFFu;
        if (word_count == 0 || i + word_count > code.size()) {
            break;
        }
        if (opcode == OpDecorate && word_count >= 3 && code[i + 2] == decoration) {
            return true;
        }
        i += word_count;
    }
    return false;
}

bool HasStorageClass(const std::vector<u32>& code, u32 storage_class) {
    for (size_t i = 5; i + 1 < code.size();) {
        const u32 word_count = code[i] >> 16;
        const u32 opcode = code[i] & 0xFFFFu;
        if (word_count == 0 || i + word_count > code.size()) {
            break;
        }
        if (opcode == OpVariable && word_count >= 4 && code[i + 3] == storage_class) {
            return true;
        }
        i += word_count;
    }
    return false;
}

using Setup = std::function<void(Shader::Info&, Shader::RuntimeInfo&, Shader::IR::IREmitter&)>;

void SetFragmentOutputs(Shader::Info& info, Shader::IR::IREmitter& ir, bool with_fp) {
    using namespace Shader;
    for (u32 comp = 0; comp < 4; ++comp) {
        info.stores.Set(IR::Attribute::RenderTarget0, comp);
        if (comp == 0 && with_fp) {
            const IR::F32 sum = ir.FPAdd(ir.Imm32(1.0f), ir.Imm32(2.0f));
            ir.SetAttribute(IR::Attribute::RenderTarget0, sum, comp);
        } else {
            ir.SetAttribute(IR::Attribute::RenderTarget0, ir.Imm32(comp == 3 ? 1.0f : 0.0f), comp);
        }
    }
}

void SetVertexOutputs(Shader::Info& info, Shader::IR::IREmitter& ir, bool with_fp) {
    using namespace Shader;
    for (u32 comp = 0; comp < 4; ++comp) {
        info.stores.Set(IR::Attribute::Position0, comp);
        if (comp == 0 && with_fp) {
            const IR::F32 sum = ir.FPAdd(ir.Imm32(1.0f), ir.Imm32(2.0f));
            ir.SetAttribute(IR::Attribute::Position0, sum, comp);
        } else {
            ir.SetAttribute(IR::Attribute::Position0, ir.Imm32(comp == 3 ? 1.0f : 0.0f), comp);
        }
    }
}

std::vector<u32> Emit(bool vertex, const Shader::Profile& profile, const Setup& setup) {
    using namespace Shader;
    Info info{};
    info.hw_stage = vertex ? HwStage::Vertex : HwStage::Fragment;
    info.sw_stage = vertex ? SwStage::Vertex : SwStage::Fragment;
    RuntimeInfo runtime{};
    runtime.Initialize(info.hw_stage, info.sw_stage);
    if (!vertex) {
        runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    }
    Common::ObjectPool<IR::Inst> pool;
    IR::Block block(pool);
    IR::IREmitter ir(block);
    setup(info, runtime, ir);
    ir.Epilogue();
    IR::Program program(info);
    program.blocks.push_back(&block);
    program.syntax_list.push_back({.data = {.block = &block},
                                   .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Backend::Bindings bindings{};
    return Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void TestEarlyFragmentTests() {
    using namespace Shader;
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.supports_shader_stencil_export = true;

    // Not requested by the guest: no early fragment tests mode.
    auto plain = Emit(false, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetFragmentOutputs(info, ir, false);
    });
    CHECK(!HasExecutionMode(plain, ExecutionModeEarlyFragmentTests));
    CHECK(!HasExecutionMode(plain, ExecutionModeDepthReplacing));

    // Guest DEPTH_BEFORE_SHADER bit, no depth/stencil export: EarlyFragmentTests.
    auto early = Emit(false, profile, [](Info& info, RuntimeInfo& runtime, IREmitter& ir) {
        runtime.hw.fs.depth_before_shader = true;
        SetFragmentOutputs(info, ir, false);
    });
    CHECK(HasExecutionMode(early, ExecutionModeEarlyFragmentTests));
    CHECK(!HasExecutionMode(early, ExecutionModeDepthReplacing));

    // DEPTH_BEFORE_SHADER with depth export: late tests (DepthReplacing), never the assert path
    // upstream #5264 had; the two modes are not combined.
    auto depth_export = Emit(false, profile, [](Info& info, RuntimeInfo& runtime, IREmitter& ir) {
        runtime.hw.fs.depth_before_shader = true;
        info.stores.Set(IR::Attribute::Depth, 0);
        SetFragmentOutputs(info, ir, false);
    });
    CHECK(HasExecutionMode(depth_export, ExecutionModeDepthReplacing));
    CHECK(!HasExecutionMode(depth_export, ExecutionModeEarlyFragmentTests));

    // DEPTH_BEFORE_SHADER with stencil-reference export: likewise late tests only.
    auto stencil_export = Emit(false, profile, [](Info& info, RuntimeInfo& runtime, IREmitter& ir) {
        runtime.hw.fs.depth_before_shader = true;
        info.stores.Set(IR::Attribute::StencilRef, 0);
        SetFragmentOutputs(info, ir, false);
    });
    CHECK(!HasExecutionMode(stencil_export, ExecutionModeEarlyFragmentTests));

    // The runtime-info field takes part in the shader specialization equality (cache key).
    RuntimeInfo a{};
    RuntimeInfo b{};
    a.Initialize(HwStage::Fragment, SwStage::Fragment);
    b.Initialize(HwStage::Fragment, SwStage::Fragment);
    CHECK(a == b);
    b.hw.fs.depth_before_shader = true;
    CHECK(!(a == b));
}

void TestFragmentFloatModes() {
    using namespace Shader;
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.support_fp32_denorm_flush = true;
    profile.support_fp32_signed_zero_inf_nan_preserve = true;

    CHECK(!FragmentContraction());
    CHECK(!RelaxedFragmentFloat());

    // Default: float ops carry NoContraction and the guest's denorm / NaN modes are emitted.
    auto exact = Emit(false, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetFragmentOutputs(info, ir, true);
    });
    CHECK(HasDecoration(exact, DecorationNoContraction));
    CHECK(HasExecutionMode(exact, ExecutionModeDenormFlushToZero));
    CHECK(HasExecutionMode(exact, ExecutionModeSignedZeroInfNanPreserve));

    // GOW3_FS_CONTRACT=1: fragment NoContraction removed, float control modes kept.
    FragmentContraction() = true;
    auto contract = Emit(false, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetFragmentOutputs(info, ir, true);
    });
    CHECK(!HasDecoration(contract, DecorationNoContraction));
    CHECK(HasExecutionMode(contract, ExecutionModeDenormFlushToZero));
    CHECK(HasExecutionMode(contract, ExecutionModeSignedZeroInfNanPreserve));

    // Vertex shaders stay exact with the fragment-only switch on.
    auto vertex = Emit(true, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetVertexOutputs(info, ir, true);
    });
    CHECK(HasDecoration(vertex, DecorationNoContraction));
    FragmentContraction() = false;

    // GOW3_RELAXED_FLOAT=1: fragment NoContraction, DenormFlushToZero and
    // SignedZeroInfNanPreserve all gone; vertex shaders keep them.
    RelaxedFragmentFloat() = true;
    auto relaxed = Emit(false, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetFragmentOutputs(info, ir, true);
    });
    CHECK(!HasDecoration(relaxed, DecorationNoContraction));
    CHECK(!HasExecutionMode(relaxed, ExecutionModeDenormFlushToZero));
    CHECK(!HasExecutionMode(relaxed, ExecutionModeSignedZeroInfNanPreserve));
    auto relaxed_vertex = Emit(true, profile, [](Info& info, RuntimeInfo&, IREmitter& ir) {
        SetVertexOutputs(info, ir, true);
    });
    CHECK(HasDecoration(relaxed_vertex, DecorationNoContraction));
    CHECK(HasExecutionMode(relaxed_vertex, ExecutionModeDenormFlushToZero));
    CHECK(HasExecutionMode(relaxed_vertex, ExecutionModeSignedZeroInfNanPreserve));
    RelaxedFragmentFloat() = false;
}

void TestUniformBufferPolicy() {
    using namespace Shader;
    const bool saved_flat = FlatbufUniform();
    const bool saved_const = ConstBufferUniform();
    FlatbufUniform() = false;
    ConstBufferUniform() = false;
    constexpr u64 test_hash = 0x12345678u;

    BufferResource flat{};
    flat.used_types = IR::Type::U32;
    flat.buffer_type = BufferType::Flatbuf;
    BufferResource guest{};
    guest.used_types = IR::Type::U32;
    guest.buffer_type = BufferType::Guest;
    guest.has_const_read = true;
    guest.has_other_read = false;

    // Off: everything is a storage buffer.
    CHECK(!flat.IsUniform(test_hash));
    CHECK(!guest.IsUniform(test_hash));

    // FlatbufUniform alone: only the flat buffer becomes uniform.
    FlatbufUniform() = true;
    CHECK(flat.IsUniform(test_hash));
    CHECK(!guest.IsUniform(test_hash));

    // ConstBufferUniform needs FlatbufUniform; then a read-only constant-only guest buffer too.
    ConstBufferUniform() = true;
    CHECK(guest.IsUniform(test_hash));
    BufferResource mixed = guest;
    mixed.has_other_read = true;
    CHECK(!mixed.IsUniform(test_hash));
    BufferResource written = guest;
    written.is_written = true;
    CHECK(!written.IsUniform(test_hash));
    BufferResource written_flat = flat;
    written_flat.is_written = true;
    CHECK(!written_flat.IsUniform(test_hash));
    // The HDR tone pass keeps storage buffers: its replacement module fixes bindings 0 and 1.
    CHECK(!guest.IsUniform(HdrTonePassPgmHash));
    FlatbufUniform() = false;
    ConstBufferUniform() = true;
    CHECK(!flat.IsUniform(test_hash));
    CHECK(!guest.IsUniform(test_hash));

    // Emission: the SPIR-V variable's storage class follows the same decision as the descriptor
    // type the pipeline layouts and BindBuffers choose (BufferDescriptorType).
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    const auto setup_flat = [](Info& info, RuntimeInfo&, IREmitter& ir) {
        BufferResource buffer{};
        buffer.used_types = IR::Type::U32;
        buffer.buffer_type = BufferType::Flatbuf;
        info.buffers.push_back(buffer);
        const IR::U32 value = ir.ReadConstBuffer(ir.Imm32(0), ir.Imm32(0), IR::BufferInstInfo{});
        (void)value;
        SetFragmentOutputs(info, ir, false);
    };
    FlatbufUniform() = false;
    ConstBufferUniform() = false;
    auto storage_flat = Emit(false, profile, setup_flat);
    CHECK(!HasStorageClass(storage_flat, StorageClassUniform));
    CHECK(HasStorageClass(storage_flat, StorageClassStorageBuffer));

    FlatbufUniform() = true;
    auto uniform_flat = Emit(false, profile, setup_flat);
    CHECK(HasStorageClass(uniform_flat, StorageClassUniform));
    CHECK(!HasStorageClass(uniform_flat, StorageClassStorageBuffer));

    const auto setup_guest = [](Info& info, RuntimeInfo&, IREmitter& ir) {
        info.pgm_hash = 0x12345678u;
        BufferResource buffer{};
        buffer.used_types = IR::Type::U32;
        buffer.buffer_type = BufferType::Guest;
        buffer.has_const_read = true;
        buffer.has_other_read = false;
        info.buffers.push_back(buffer);
        const IR::U32 value = ir.ReadConstBuffer(ir.Imm32(0), ir.Imm32(0), IR::BufferInstInfo{});
        (void)value;
        SetFragmentOutputs(info, ir, false);
    };
    ConstBufferUniform() = false;
    auto storage_guest = Emit(false, profile, setup_guest);
    CHECK(!HasStorageClass(storage_guest, StorageClassUniform));
    CHECK(HasStorageClass(storage_guest, StorageClassStorageBuffer));

    ConstBufferUniform() = true;
    auto uniform_guest = Emit(false, profile, setup_guest);
    CHECK(HasStorageClass(uniform_guest, StorageClassUniform));
    CHECK(!HasStorageClass(uniform_guest, StorageClassStorageBuffer));

    // The translated HDR tone pass (HdrTonePassPgmHash) keeps its guest buffers as storage
    // buffers under ConstBufferUniform: the checked-in replacement shader
    // (gow3_pc/hdr/fs_3371ae8d_hdr.spv) declares binding 0 as a storage buffer and is built into
    // the HDR shadow pipeline with this same layout.
    const auto setup_tone_pass = [](Info& info, RuntimeInfo&, IREmitter& ir) {
        info.pgm_hash = HdrTonePassPgmHash;
        BufferResource buffer{};
        buffer.used_types = IR::Type::U32;
        buffer.buffer_type = BufferType::Guest;
        buffer.has_const_read = true;
        buffer.has_other_read = false;
        info.buffers.push_back(buffer);
        const IR::U32 value = ir.ReadConstBuffer(ir.Imm32(0), ir.Imm32(0), IR::BufferInstInfo{});
        (void)value;
        SetFragmentOutputs(info, ir, false);
    };
    auto tone_pass = Emit(false, profile, setup_tone_pass);
    CHECK(!HasStorageClass(tone_pass, StorageClassUniform));
    CHECK(HasStorageClass(tone_pass, StorageClassStorageBuffer));

    FlatbufUniform() = saved_flat;
    ConstBufferUniform() = saved_const;
}

// --- Ambient occlusion center reads (ao_center_texel_pass.cpp) -------------------------------

namespace ao_test {

using namespace Shader;
using Shader::IR::Block;
using Shader::IR::IREmitter;
using Shader::IR::Inst;
using Shader::IR::Opcode;
using Shader::IR::Program;
using Shader::IR::TextureInstInfo;
using Shader::IR::Value;
using Shader::IR::VectorReg;

struct TestProgram {
    Shader::Info info{};
    Common::ObjectPool<Inst> pool;
    Block block;
    Program program;

    explicit TestProgram(u64 hash) : block{pool}, program{info} {
        info.pgm_hash = hash;
        info.hw_stage = Shader::HwStage::Compute;
        info.sw_stage = Shader::SwStage::Compute;
        program.blocks.push_back(&block);
    }
};

struct CenterParts {
    Value texel_x;
    Value texel_y;
    Value thread_x;
    Value thread_y;
};

struct SampleRef {
    Value value;
    Inst* inst;
    Value address;
    Value image;
};

void SetAoEnv(const char* value) {
#ifdef _WIN32
    _putenv_s("GOW3_AO_CENTER_TEXEL", value);
#else
    if (value[0] == '\0') {
        unsetenv("GOW3_AO_CENTER_TEXEL");
    } else {
        setenv("GOW3_AO_CENTER_TEXEL", value, 1);
    }
#endif
}

CenterParts MakeCenterParts(IREmitter& ir) {
    CenterParts parts{};
    parts.texel_x = ir.GetVectorReg<Shader::IR::F32>(VectorReg{0});
    parts.texel_y = ir.GetVectorReg<Shader::IR::F32>(VectorReg{1});
    parts.thread_x = ir.GetVectorReg<Shader::IR::U32>(VectorReg{2});
    parts.thread_y = ir.GetVectorReg<Shader::IR::U32>(VectorReg{3});
    return parts;
}

Value MakeCenterCoord(IREmitter& ir, const Value& texel_size, const Value& thread,
                      bool swap_add, bool swap_mul) {
    const Shader::IR::F32 converted{ir.ConvertUToF(32, 32, thread)};
    const Shader::IR::F32 half = ir.Imm32(0.5f);
    const Shader::IR::F32 added =
        swap_add ? ir.FPAdd(converted, half) : ir.FPAdd(half, converted);
    const Shader::IR::F32 scaled = swap_mul
                                       ? ir.FPMul(added, Shader::IR::F32{texel_size})
                                       : ir.FPMul(Shader::IR::F32{texel_size}, added);
    return scaled;
}

Value MakeCenterAddress(IREmitter& ir, const CenterParts& parts, bool swap_add = false,
                        bool swap_mul = false) {
    const Value x = MakeCenterCoord(ir, parts.texel_x, parts.thread_x, swap_add, swap_mul);
    const Value y = MakeCenterCoord(ir, parts.texel_y, parts.thread_y, swap_add, swap_mul);
    return ir.CompositeConstruct(x, y, ir.Imm32(0.0f), ir.Imm32(1.0f));
}

Value MakeOffsetAddress(IREmitter& ir, const CenterParts& parts) {
    const Shader::IR::F32 center_x{
        MakeCenterCoord(ir, parts.texel_x, parts.thread_x, false, false)};
    const Shader::IR::F32 center_y{
        MakeCenterCoord(ir, parts.texel_y, parts.thread_y, false, false)};
    const Shader::IR::F32 offset_x =
        ir.FPFma(ir.Imm32(0.1f), Shader::IR::F32{parts.texel_x}, center_x);
    const Shader::IR::F32 offset_y =
        ir.FPFma(ir.Imm32(0.1f), Shader::IR::F32{parts.texel_y}, center_y);
    return ir.CompositeConstruct(offset_x, offset_y, ir.Imm32(0.0f), ir.Imm32(1.0f));
}

SampleRef EmitRawSample(IREmitter& ir, std::size_t slot, const Value& address,
                        TextureInstInfo flags = {}) {
    const Value image = ir.GetVectorReg<Shader::IR::U32>(VectorReg{32 + u32(slot)});
    const Value sampler = ir.GetVectorReg<Shader::IR::U32>(VectorReg{56});
    const Value zero = ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f), ir.Imm32(0.0f),
                                             ir.Imm32(0.0f));
    const Value value = ir.ImageSampleRaw(image, sampler, address, zero, zero, ir.Imm32(0.0f),
                                          flags);
    return {value, value.TryInst(), address, image};
}

std::size_t CountOpcode(const Program& program, Opcode opcode) {
    std::size_t count = 0;
    for (const Block* const block : program.blocks) {
        for (const Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == opcode) {
                ++count;
            }
        }
    }
    return count;
}

void CheckCenterRewritten(const SampleRef& sample) {
    CHECK(sample.inst->GetOpcode() == Opcode::ImageSampleRaw);
    CHECK(sample.inst->Arg(0) == sample.image);
    CHECK(sample.inst->Arg(2).TryInst() != sample.address.TryInst());
    const Inst* const address = sample.inst->Arg(2).TryInst();
    CHECK(address != nullptr);
    if (address != nullptr) {
        CHECK(address->GetOpcode() == Opcode::CompositeConstructF32x4);
        CHECK(address->Arg(0).TryInst() != nullptr);
        CHECK(address->Arg(1).TryInst() != nullptr);
        if (address->Arg(0).TryInst()) {
            CHECK(address->Arg(0).TryInst()->GetOpcode() == Opcode::FPDiv32);
        }
        if (address->Arg(1).TryInst()) {
            CHECK(address->Arg(1).TryInst()->GetOpcode() == Opcode::FPDiv32);
        }
    }
}

void CheckUnchanged(const SampleRef& sample) {
    CHECK(sample.inst->Arg(2).TryInst() == sample.address.TryInst());
}

void TestAoCenterTexelHashesAndEnv() {
    using namespace Shader::Optimization;
    const char* const old_env = std::getenv("GOW3_AO_CENTER_TEXEL");
    const std::string saved = old_env ? old_env : "";

    SetAoEnv("1");
    CHECK(AoCenterTexel(0x3f1210b1ULL));
    CHECK(AoCenterTexel(0x12ed77bfULL));
    CHECK(AoCenterTexel(0xd0aca433ULL));
    CHECK(AoCenterTexel(0xa0b87e41ULL));
    CHECK(!AoCenterTexel(0xaaae0737ULL)); // TLOU's hash is not an Uncharted SSAO shader
    CHECK(!AoCenterTexel(0x12345678ULL));

    SetAoEnv("0");
    CHECK(!AoCenterTexel(0xd0aca433ULL));
    CHECK(!AoCenterTexel(0xa0b87e41ULL));
    {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const SampleRef s0 = EmitRawSample(ir, 0, MakeCenterAddress(ir, parts));
        const SampleRef s1 = EmitRawSample(ir, 1, MakeCenterAddress(ir, parts));
        Optimization::AoCenterTexelPass(p.program);
        CheckUnchanged(s0);
        CheckUnchanged(s1);
        CHECK(CountOpcode(p.program, Opcode::ImageQueryDimensions) == 0);
        CHECK(CountOpcode(p.program, Opcode::FPDiv32) == 0);
    }

    SetAoEnv(saved.c_str());
}

void TestAoCenterTexelVerifiedLayouts() {
    using namespace Shader::Optimization;
    const char* const old_env = std::getenv("GOW3_AO_CENTER_TEXEL");
    const std::string saved = old_env ? old_env : "";
    SetAoEnv("1");

    // 0xd0aca433 (v1.02): two center reads (depth and normals) at one shared center coordinate.
    // Both FPMul/FPAdd operand orders are accepted; the kernel's FMA-offset sample is untouched.
    {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        TextureInstInfo flags{};
        flags.is_array.Assign(1u);
        flags.is_r128.Assign(1u);
        const SampleRef s0 =
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts, false, false), flags);
        const SampleRef s1 = EmitRawSample(ir, 1, MakeCenterAddress(ir, parts, true, true));
        const SampleRef kernel = EmitRawSample(ir, 2, MakeOffsetAddress(ir, parts));
        Optimization::AoCenterTexelPass(p.program);
        CHECK(CountOpcode(p.program, Opcode::ImageQueryDimensions) == 2);
        CHECK(CountOpcode(p.program, Opcode::FPDiv32) == 4);
        CHECK(CountOpcode(p.program, Opcode::FPRecip32) == 4);
        CHECK(CountOpcode(p.program, Opcode::FPRoundEven32) == 4);
        CHECK(CountOpcode(p.program, Opcode::UMin32) == 4);
        CheckCenterRewritten(s0);
        CheckCenterRewritten(s1);
        CheckUnchanged(kernel);
        const auto after = s0.inst->Flags<TextureInstInfo>();
        CHECK(after.is_array.Value() != 0);
        CHECK(after.is_r128.Value() != 0);
    }

    // 0xa0b87e41 (v1.02): three center reads (unknown u32 auxiliary image, depth and normals)
    // at one shared center coordinate. The old two-sample-only guard would skip this shader.
    {
        TestProgram p(0xa0b87e41ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const SampleRef s0 = EmitRawSample(ir, 0, MakeCenterAddress(ir, parts));
        const SampleRef s1 = EmitRawSample(ir, 1, MakeCenterAddress(ir, parts));
        const SampleRef s2 = EmitRawSample(ir, 2, MakeCenterAddress(ir, parts));
        const SampleRef kernel = EmitRawSample(ir, 3, MakeOffsetAddress(ir, parts));
        Optimization::AoCenterTexelPass(p.program);
        CHECK(CountOpcode(p.program, Opcode::ImageQueryDimensions) == 3);
        CHECK(CountOpcode(p.program, Opcode::FPDiv32) == 6);
        CHECK(CountOpcode(p.program, Opcode::FPRecip32) == 6);
        CHECK(CountOpcode(p.program, Opcode::FPRoundEven32) == 6);
        CHECK(CountOpcode(p.program, Opcode::UMin32) == 6);
        CheckCenterRewritten(s0);
        CheckCenterRewritten(s1);
        CheckCenterRewritten(s2);
        CheckUnchanged(kernel);
    }

    // v1.00 hashes (not disassembled locally): guarded as either verified layout, with all
    // center reads sharing one coordinate; both two- and three-read programs are accepted.
    for (const u64 hash : {0x3f1210b1ULL, 0x12ed77bfULL}) {
        for (const std::size_t count : {std::size_t{2}, std::size_t{3}}) {
            TestProgram p(hash);
            IREmitter ir{p.block};
            const CenterParts parts = MakeCenterParts(ir);
            std::vector<SampleRef> centers;
            for (std::size_t i = 0; i < count; ++i) {
                centers.push_back(EmitRawSample(ir, i, MakeCenterAddress(ir, parts)));
            }
            const SampleRef kernel = EmitRawSample(ir, count, MakeOffsetAddress(ir, parts));
            Optimization::AoCenterTexelPass(p.program);
            CHECK(CountOpcode(p.program, Opcode::ImageQueryDimensions) == count);
            CHECK(CountOpcode(p.program, Opcode::FPDiv32) == count * 2);
            for (const SampleRef& center : centers) {
                CheckCenterRewritten(center);
            }
            CheckUnchanged(kernel);
        }
    }

    SetAoEnv(saved.c_str());
}

void TestAoCenterTexelRejectsUnexpectedPrograms() {
    using namespace Shader::Optimization;
    const char* const old_env = std::getenv("GOW3_AO_CENTER_TEXEL");
    const std::string saved = old_env ? old_env : "";
    SetAoEnv("1");

    const auto expect_rejected = [](TestProgram& p, const std::vector<SampleRef>& samples) {
        CHECK(CountOpcode(p.program, Opcode::ImageQueryDimensions) == 0);
        CHECK(CountOpcode(p.program, Opcode::FPDiv32) == 0);
        CHECK(CountOpcode(p.program, Opcode::FPRecip32) == 0);
        for (const SampleRef& sample : samples) {
            CheckUnchanged(sample);
        }
    };

    // Unknown shader hash with the center pattern: never modified.
    {
        TestProgram p(0x12345678ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const std::vector<SampleRef> samples{
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 1, MakeCenterAddress(ir, parts)),
        };
        CHECK(!AoCenterTexel(p.info.pgm_hash));
        AoCenterTexelPass(p.program);
        expect_rejected(p, samples);
    }

    // Verified two-read hash with three reads: reject instead of feeding a partial match.
    {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const std::vector<SampleRef> samples{
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 1, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 2, MakeCenterAddress(ir, parts)),
        };
        AoCenterTexelPass(p.program);
        expect_rejected(p, samples);
    }

    // Verified three-read hash with only two reads: reject.
    {
        TestProgram p(0xa0b87e41ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const std::vector<SampleRef> samples{
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 1, MakeCenterAddress(ir, parts)),
        };
        AoCenterTexelPass(p.program);
        expect_rejected(p, samples);
    }

    // Two reads that do not share one center coordinate: reject both.
    {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        CenterParts parts = MakeCenterParts(ir);
        const SampleRef s0 = EmitRawSample(ir, 0, MakeCenterAddress(ir, parts));
        parts.texel_y = ir.GetVectorReg<Shader::IR::F32>(VectorReg{9});
        const SampleRef s1 = EmitRawSample(ir, 1, MakeCenterAddress(ir, parts));
        AoCenterTexelPass(p.program);
        expect_rejected(p, {s0, s1});
    }

    // A center-shaped sample with an unsupported flag makes the whole shader unrecognized.
    for (const u32 flagged_kind : {0u, 1u, 2u}) {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        TextureInstInfo flagged{};
        if (flagged_kind == 0) {
            flagged.has_offset.Assign(1u);
        } else if (flagged_kind == 1) {
            flagged.is_unnormalized.Assign(1u);
        } else {
            flagged.is_gather.Assign(1u);
        }
        const std::vector<SampleRef> samples{
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 1, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 2, MakeCenterAddress(ir, parts), flagged),
        };
        AoCenterTexelPass(p.program);
        expect_rejected(p, samples);
    }

    // v1.00 guarded hashes: one or four reads are outside the supported 2/3 layout.
    for (const u64 hash : {0x3f1210b1ULL, 0x12ed77bfULL}) {
        for (const std::size_t count : {std::size_t{1}, std::size_t{4}}) {
            TestProgram p(hash);
            IREmitter ir{p.block};
            const CenterParts parts = MakeCenterParts(ir);
            std::vector<SampleRef> samples;
            for (std::size_t i = 0; i < count; ++i) {
                samples.push_back(EmitRawSample(ir, i, MakeCenterAddress(ir, parts)));
            }
            AoCenterTexelPass(p.program);
            expect_rejected(p, samples);
        }
    }

    // One true center read plus one FMA-offset kernel read: only one center read is found.
    {
        TestProgram p(0xd0aca433ULL);
        IREmitter ir{p.block};
        const CenterParts parts = MakeCenterParts(ir);
        const std::vector<SampleRef> samples{
            EmitRawSample(ir, 0, MakeCenterAddress(ir, parts)),
            EmitRawSample(ir, 1, MakeOffsetAddress(ir, parts)),
        };
        AoCenterTexelPass(p.program);
        expect_rejected(p, samples);
    }

    SetAoEnv(saved.c_str());
}

} // namespace ao_test

void TestAoCenterTexelPass() {
    ao_test::TestAoCenterTexelHashesAndEnv();
    ao_test::TestAoCenterTexelVerifiedLayouts();
    ao_test::TestAoCenterTexelRejectsUnexpectedPrograms();
}

} // Anonymous namespace

int main() {
    TestEarlyFragmentTests();
    TestFragmentFloatModes();
    TestUniformBufferPolicy();
    TestAoCenterTexelPass();
    if (failures != 0) {
        std::fprintf(stderr, "shader-optimization-test: %d check(s) failed\n", failures);
        return 1;
    }
    std::printf("shader-optimization-test: all checks passed\n");
    return 0;
}
