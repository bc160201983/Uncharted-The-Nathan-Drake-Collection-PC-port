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

    BufferResource flat{};
    flat.used_types = IR::Type::U32;
    flat.buffer_type = BufferType::Flatbuf;
    BufferResource guest{};
    guest.used_types = IR::Type::U32;
    guest.buffer_type = BufferType::Guest;
    guest.has_const_read = true;
    guest.has_other_read = false;

    // Off: everything is a storage buffer.
    CHECK(!flat.IsUniform());
    CHECK(!guest.IsUniform());

    // FlatbufUniform alone: only the flat buffer becomes uniform.
    FlatbufUniform() = true;
    CHECK(flat.IsUniform());
    CHECK(!guest.IsUniform());

    // ConstBufferUniform needs FlatbufUniform; then a read-only constant-only guest buffer too.
    ConstBufferUniform() = true;
    CHECK(guest.IsUniform());
    BufferResource mixed = guest;
    mixed.has_other_read = true;
    CHECK(!mixed.IsUniform());
    BufferResource written = guest;
    written.is_written = true;
    CHECK(!written.IsUniform());
    BufferResource written_flat = flat;
    written_flat.is_written = true;
    CHECK(!written_flat.IsUniform());
    FlatbufUniform() = false;
    ConstBufferUniform() = true;
    CHECK(!flat.IsUniform());
    CHECK(!guest.IsUniform());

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

    FlatbufUniform() = saved_flat;
    ConstBufferUniform() = saved_const;
}

} // Anonymous namespace

int main() {
    TestEarlyFragmentTests();
    TestFragmentFloatModes();
    TestUniformBufferPolicy();
    if (failures != 0) {
        std::fprintf(stderr, "shader-optimization-test: %d check(s) failed\n", failures);
        return 1;
    }
    std::printf("shader-optimization-test: all checks passed\n");
    return 0;
}
