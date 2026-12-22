// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif
#include <boost/container/small_vector.hpp>

#include "common/assert.h"
#include "core/emulator_settings.h"
#include "gow3_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv_discard_frag.h"
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "video_core/renderer_vulkan/hdr_session.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_blend_rewrite.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "common/elf_info.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

using Shader::Backend::SPIRV::AuxShaderType;

// gow3: where pipeline construction time goes (reported when the background warm-up ends).
std::atomic<u64> g_gow3_pipeline_total_ns, g_gow3_pipeline_driver_ns;
std::atomic<u32> g_gow3_pipelines_built;
namespace {
using Clock = std::chrono::steady_clock;
// gow3 19 Oct 2026 (#40, AMD Radeon RX 9070 XT): a graphics pipeline the driver refused
// (ErrorInitializationFailed) stopped every game at start. It is now created again without the
// pipeline cache and pipeline binaries; refused again, its draws are skipped and it is logged.
// GOW3_TEST_PIPELINE_FAIL=<n> (tests): the n-th graphics pipeline's first attempt fails as if
// refused; -<n>: both attempts.
bool TestPipelineRefusal(bool retry) {
    static const long test = [] {
        const char* env = std::getenv("GOW3_TEST_PIPELINE_FAIL");
        return env ? std::atol(env) : 0L;
    }();
    static std::atomic<long> created{0};
    static thread_local long current = 0;
    if (!test) {
        return false;
    }
    if (!retry) {
        current = ++created;
    }
    return current == (test > 0 ? test : -test) && (!retry || test < 0);
}

vk::UniquePipeline CreateRefusedAgain(vk::Device device, const vk::GraphicsPipelineCreateInfo& info,
                                      vk::Result first, u64 key_hash, const char* what) {
    auto result = device.createGraphicsPipelineUnique(nullptr, info);
    if (TestPipelineRefusal(true)) {
        result.result = vk::Result::eErrorInitializationFailed;
        result.value.reset();
    }
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        std::printf("GPU: the driver refused %s %#llx (%s); %s\n", what,
                    static_cast<unsigned long long>(key_hash), vk::to_string(first).c_str(),
                    result.result == vk::Result::eSuccess
                        ? "created without the pipeline cache"
                        : "refused again: its draws are skipped");
        std::fflush(stdout);
    }
    return result.result == vk::Result::eSuccess ? std::move(result.value) : vk::UniquePipeline{};
}

u64 NsSince(Clock::time_point start) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

// gow3: HDR10 tone pass replacements: SPIR-V fragment shaders named fs_<guest hash>_hdr.spv in
// the hdr folder next to the executable (GOW3_HDR_SHADER_DIR overrides), read once per hash.
// They keep the translated shader descriptors and push constants, plus a read-only settings
// buffer at binding 12 for live peak and diffuse-white values. The shipped tone replacement
// declares guest bindings 0 and 1 as storage buffers, so the translated tone pass (0x3371ae8d)
// must keep those bindings storage buffers too: Shader::HasFixedBufferDescriptors excludes it
// from ConstBufferUniform (resource.h), and the pipeline layout below must agree with this module.
const std::vector<u32>* HdrShadowShader(u64 ps_hash) {
    static std::mutex mutex;
    static std::unordered_map<u64, std::vector<u32>> shaders;
    std::scoped_lock lock{mutex};
    const auto [it, fresh] = shaders.try_emplace(ps_hash);
    if (fresh) {
        std::filesystem::path dir;
        if (const char* env = std::getenv("GOW3_HDR_SHADER_DIR"); env && *env) {
            dir = env;
        } else {
#ifdef _WIN32
            wchar_t path[MAX_PATH];
            const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
            dir = std::filesystem::path(std::wstring(path, length)).parent_path() / "hdr";
#else
            std::error_code error;
            const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
            dir = (error ? std::filesystem::current_path() : executable.parent_path()) / "hdr";
#endif
        }
        const auto file = dir / fmt::format("fs_{:08x}_hdr.spv", u32(ps_hash));
        if (std::ifstream in{file, std::ios::binary | std::ios::ate}) {
            const auto bytes = size_t(in.tellg());
            if (bytes >= 20 && bytes % 4 == 0) {
                it->second.resize(bytes / 4);
                in.seekg(0);
                in.read(reinterpret_cast<char*>(it->second.data()), std::streamsize(bytes));
                if (!in || it->second[0] != 0x07230203) {
                    it->second.clear();
                    return nullptr;
                }
                std::printf("HDR: tone pass shader %s\n", file.string().c_str());
                std::fflush(stdout);
            }
        }
    }
    return it->second.empty() ? nullptr : &it->second;
}

// gow3: the HDR10 chain's extra pipelines (float-target variants, the tone pass shadow and its
// binding 12) are built while HDR output is active (Gow3Settings hdr_pipelines, live). Pipelines
// built while HDR is off store only the construction state of their candidates and build the
// variants when HDR is enabled live.
bool HdrPipelines() {
    return EmulatorSettings.IsHdrAllowed() && Gow3Settings::Get().hdr_pipelines;
}

// The replacement is the tone pass as translated with manual interpolation (per-vertex inputs
// through VK_KHR_fragment_shader_barycentric, HdrSession::ShadowShaderUsable). Elsewhere the
// translated interface differs, so the scene stays SDR (inside HDR10 output). `warn`: log the
// reason once; a plain SDR session checks this only to know whether the tone pass could get a
// shadow pipeline if HDR were enabled live, and should not print the message.
bool HdrShadowShaderUsable(const Instance& instance, bool warn) {
    const bool usable = HdrSession::ShadowShaderUsable(
        instance.IsFragmentShaderBarycentricSupported(),
        instance.GetDriverID() == vk::DriverId::eNvidiaProprietary);
    static std::once_flag logged;
    if (!usable && warn) {
        std::call_once(logged, [] {
            std::printf("HDR: no scene HDR on this GPU (the tone pass replacement needs the "
                        "NVIDIA barycentric shader path); HDR10 output of the SDR scene\n");
            std::fflush(stdout);
        });
    }
    return usable;
}
} // namespace

// gow3: what a pipeline needs to build its HDR10 variants after construction (live HDR toggling):
// only stored for HDR candidates (an RGBA8 single-target pipeline that can take the RGBA16F
// HUD/display target, and the tone pass that gets the replacement shadow shader). SDR sessions
// keep no HDR pipelines; they only keep this small construction state for those candidates.
struct GraphicsPipeline::HdrVariantSource {
    struct Stage {
        vk::ShaderStageFlagBits stage{};
        vk::ShaderModule module{};
    };
    SerializationSupport sdata{};
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats{};
    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> attachments{};
    std::array<Stage, 8> stages{};
    u32 stage_count = 0;
    vk::Format depth_format{};
    vk::PipelineCache pipeline_cache{};
    bool float_candidate = false;
    bool shadow_candidate = false;
    bool coverage_candidate = false;
    // gow3: auxiliary TCS/TES/discard-FS modules compiled by the constructor are owned here when
    // a live HDR variant can rebuild this pipeline from them.
    vk::Device device{};
    std::vector<vk::ShaderModule> owned_modules;
    ~HdrVariantSource() {
        for (const vk::ShaderModule module : owned_modules) {
            if (module) {
                device.destroyShaderModule(module);
            }
        }
    }
};

static constexpr std::array LogicalStageToStageBit = {
    vk::ShaderStageFlagBits::eFragment,
    vk::ShaderStageFlagBits::eTessellationControl,
    vk::ShaderStageFlagBits::eTessellationEvaluation,
    vk::ShaderStageFlagBits::eVertex,
    vk::ShaderStageFlagBits::eGeometry,
    vk::ShaderStageFlagBits::eCompute,
};

GraphicsPipeline::GraphicsPipeline(
    const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
    const Shader::Profile& profile, const GraphicsPipelineKey& key_,
    vk::PipelineCache pipeline_cache, std::span<const Shader::Info*, MaxShaderStages> infos,
    std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader_,
    std::span<const vk::ShaderModule> modules, SerializationSupport& sdata, bool preloading)
    : Pipeline{instance, scheduler, desc_heap, profile, pipeline_cache}, key{key_},
      fetch_shader{std::move(fetch_shader_)} {
    const auto started = Clock::now();
    const vk::Device device = instance.GetDevice();
    std::ranges::copy(infos, stages.begin());
    BuildDescSetLayout(preloading);
    const auto debug_str = GetDebugString();

    const vk::PushConstantRange push_constants = {
        .stageFlags = AllGraphicsStageBits,
        .offset = 0,
        .size = sizeof(Shader::PushData),
    };

    const vk::DescriptorSetLayout set_layout = *desc_layout;
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = 1U,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    };
    auto [layout_result, layout] = instance.GetDevice().createPipelineLayoutUnique(layout_info);
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create graphics pipeline layout: {}", vk::to_string(layout_result));
    pipeline_layout = std::move(layout);
    SetObjectName(device, *pipeline_layout, "Graphics PipelineLayout {}", debug_str);

    if (!preloading) {
        VertexInputs<AmdGpu::Buffer> guest_buffers;
        if (!instance.IsVertexInputDynamicState()) {
            const auto& vs_info = runtime_infos[u32(Shader::SwStage::Vertex)].sw.vs;
            GetVertexInputs(sdata.vertex_attributes, sdata.vertex_bindings, sdata.divisors,
                            guest_buffers, vs_info.step_rate_0, vs_info.step_rate_1);
        }
    }

    const vk::PipelineVertexInputDivisorStateCreateInfo divisor_state = {
        .vertexBindingDivisorCount = static_cast<u32>(sdata.divisors.size()),
        .pVertexBindingDivisors = sdata.divisors.data(),
    };

    const vk::PipelineVertexInputStateCreateInfo vertex_input_info = {
        .pNext = sdata.divisors.empty() ? nullptr : &divisor_state,
        .vertexBindingDescriptionCount = static_cast<u32>(sdata.vertex_bindings.size()),
        .pVertexBindingDescriptions = sdata.vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(sdata.vertex_attributes.size()),
        .pVertexAttributeDescriptions = sdata.vertex_attributes.data(),
    };

    const auto topology = LiverpoolToVK::PrimitiveType(key.prim_type);
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly = {
        .topology = topology,
    };

    const bool is_rect_list = key.prim_type == AmdGpu::PrimitiveType::RectList;
    const bool is_quad_list = key.prim_type == AmdGpu::PrimitiveType::QuadList;
    const vk::PipelineTessellationStateCreateInfo tessellation_state = {
        .patchControlPoints = is_rect_list ? 3U : (is_quad_list ? 4U : key.patch_control_points),
    };

    vk::StructureChain raster_chain = {
        vk::PipelineRasterizationStateCreateInfo{
            .depthClampEnable = key.depth_clamp_enable &&
                                (!key.depth_clip_enable || instance.IsDepthClipEnableSupported()),
            .rasterizerDiscardEnable = false,
            .polygonMode = LiverpoolToVK::PolygonMode(key.polygon_mode),
            .lineWidth = 1.0f,
        },
        vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT{
            .provokingVertexMode = key.provoking_vtx_last == AmdGpu::ProvokingVtxLast::First
                                       ? vk::ProvokingVertexModeEXT::eFirstVertex
                                       : vk::ProvokingVertexModeEXT::eLastVertex,
        },
        vk::PipelineRasterizationDepthClipStateCreateInfoEXT{
            .depthClipEnable = key.depth_clip_enable,
        },
    };

    if (!instance.IsProvokingVertexSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT>();
    }
    if (!instance.IsDepthClipEnableSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationDepthClipStateCreateInfoEXT>();
    }

    if (!preloading) {
        const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
        sdata.multisampling = {
            .rasterizationSamples = LiverpoolToVK::NumSamples(
                key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts()),
            .sampleShadingEnable =
                fs_info.addr_flags.persp_sample_ena || fs_info.addr_flags.linear_sample_ena,
        };
    }

    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control = {
        .negativeOneToOne = key.clip_space == AmdGpu::ClipSpace::MinusWToW,
    };

    const vk::PipelineViewportStateCreateInfo viewport_info = {
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };

    boost::container::static_vector<vk::DynamicState, 32> dynamic_states = {
        vk::DynamicState::eViewportWithCount,  vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eBlendConstants,     vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::eDepthBias,
        vk::DynamicState::eStencilTestEnable,  vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilOp,          vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,          vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,          vk::DynamicState::ePrimitiveRestartEnable,
    };

    if (instance.IsDepthBoundsSupported()) {
        dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
        dynamic_states.push_back(vk::DynamicState::eDepthBounds);
    }
    if (instance.IsDynamicColorWriteMaskSupported()) {
        dynamic_states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    if (instance.IsVertexInputDynamicState()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputEXT);
    } else if (!sdata.vertex_bindings.empty()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputBindingStride);
    }

    const vk::PipelineDynamicStateCreateInfo dynamic_info = {
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages>
        shader_stages;
    // gow3 (crossfork-port): the auxiliary stage modules compiled below are ours to destroy once
    // the pipeline is created, unless an HDR variant source takes them over.
    std::vector<vk::ShaderModule> owned_aux_modules;
    struct AuxModuleGuard {
        std::vector<vk::ShaderModule>* modules;
        vk::Device device;
        bool transferred = false;
        ~AuxModuleGuard() {
            if (!transferred) {
                for (const vk::ShaderModule module : *modules) {
                    if (module) {
                        device.destroyShaderModule(module);
                    }
                }
            }
        }
    } aux_guard{&owned_aux_modules, device};
    const auto add_aux_module = [&](const std::vector<u32>& code) {
        const auto module = CompileSPV(code, device);
        owned_aux_modules.push_back(module);
        return module;
    };
    auto stage = u32(Shader::SwStage::Vertex);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::Geometry);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eGeometry,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::TessellationControl);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        const auto type = is_quad_list ? AuxShaderType::QuadListTCS : AuxShaderType::RectListTCS;
        if (!preloading) {
            const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
            sdata.tcs = Shader::Backend::SPIRV::EmitAuxilaryTessShader(type, fs_info);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = add_aux_module(sdata.tcs),
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::TessellationEval);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        if (!preloading) {
            const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
            sdata.tes = Shader::Backend::SPIRV::EmitAuxilaryTessShader(
                AuxShaderType::PassthroughTES, fs_info);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = add_aux_module(sdata.tes),
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::Fragment);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs.clip_distance_emulation) {
        if (!preloading) {
            const auto& vs = runtime_infos[static_cast<u32>(Shader::SwStage::Vertex)].hw.vs;

            sdata.fragment = Shader::Backend::SPIRV::EmitDiscardFragmentShader(vs.outputs);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = add_aux_module(sdata.fragment),
            .pName = "main",
        });
    }

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    for (auto& stage : shader_stages) {
        // gow3 (Mevlock 9faefc9d): only the stages the device lists can be required to use 64.
        stage.pNext = instance.CanRequireSubgroupSize64(stage.stage) ? &subgroup_size_ci : nullptr;
    }

    const auto depth_format =
        instance.GetSupportedFormat(LiverpoolToVK::DepthFormat(key.z_format, key.stencil_format),
                                    vk::FormatFeatureFlagBits2::eDepthStencilAttachment);
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats{};
    for (s32 i = 0; i < key.num_color_attachments; ++i) {
        const auto& col_buf = key.color_buffers[i];
        const auto format = LiverpoolToVK::SurfaceFormat(col_buf.data_format, col_buf.num_format);
        const auto color_format =
            instance.GetSupportedFormat(format, vk::FormatFeatureFlagBits2::eColorAttachment);
        if (!instance.IsFormatSupported(color_format,
                                        vk::FormatFeatureFlagBits2::eColorAttachment)) {
            LOG_WARNING(Render_Vulkan,
                        "color buffer format {} does not support COLOR_ATTACHMENT_BIT",
                        vk::to_string(color_format));
        }
        color_formats[i] = color_format;
    }

    std::array<vk::SampleCountFlagBits, AmdGpu::NUM_COLOR_BUFFERS> color_samples;
    std::ranges::transform(key.color_samples, color_samples.begin(), [&instance](u8 num_samples) {
        return num_samples ? LiverpoolToVK::NumSamples(num_samples, instance.GetColorSampleCounts())
                           : vk::SampleCountFlagBits::e1;
    });
    const vk::AttachmentSampleCountInfoAMD mixed_samples = {
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = color_samples.data(),
        .depthStencilAttachmentSamples =
            LiverpoolToVK::NumSamples(key.depth_samples, instance.GetDepthSampleCounts()),
    };

    const vk::PipelineRenderingCreateInfo pipeline_rendering_ci = {
        .pNext = instance.IsMixedDepthSamplesSupported() ? &mixed_samples : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = key.z_format != AmdGpu::DepthBuffer::ZFormat::Invalid
                                     ? depth_format
                                     : vk::Format::eUndefined,
        .stencilAttachmentFormat = key.stencil_format != AmdGpu::DepthBuffer::StencilFormat::Invalid
                                       ? depth_format
                                       : vk::Format::eUndefined,
    };

    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> attachments{};
    // gow3: GNM scales MIN/MAX operands, Vulkan does not (vk_blend_rewrite.h). A self-scaled
    // MIN/MAX is drawn twice: native, then this pipeline squares the destination.
    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> square_attachments;
    bool needs_square_pass = false;
    for (u32 i = 0; i < key.num_color_attachments; i++) {
        const auto& control = key.blend_controls[i];
        const auto target_format = key.color_buffers[i].num_format;
        BlendEquation color_equation{control.color_src_factor, control.color_func,
                                     control.color_dst_factor};
        BlendEquation alpha_equation{
            control.separate_alpha_blend ? control.alpha_src_factor : control.color_src_factor,
            control.separate_alpha_blend ? control.alpha_func : control.color_func,
            control.separate_alpha_blend ? control.alpha_dst_factor : control.color_dst_factor};
        const auto color_rewrite =
            RewriteScaledMinMaxBlend(color_equation, target_format, BlendChannel::Color);
        const auto alpha_rewrite =
            RewriteScaledMinMaxBlend(alpha_equation, target_format, BlendChannel::Alpha);
        const bool writes_color = bool(key.write_masks[i] & (vk::ColorComponentFlagBits::eR |
                                                             vk::ColorComponentFlagBits::eG |
                                                             vk::ColorComponentFlagBits::eB));
        const bool writes_alpha = bool(key.write_masks[i] & vk::ColorComponentFlagBits::eA);
        if (control.enable &&
            ((writes_color && color_rewrite == BlendRewriteResult::Unsupported) ||
             (writes_alpha && alpha_rewrite == BlendRewriteResult::Unsupported))) {
            LOG_WARNING(Render_Vulkan,
                        "Scaled MIN/MAX blend on attachment {} has no Vulkan equivalent "
                        "(format {}, color {}/{}/{}, alpha {}/{}/{})",
                        i, u32(target_format), u32(color_equation.src_factor),
                        u32(color_equation.function), u32(color_equation.dst_factor),
                        u32(alpha_equation.src_factor), u32(alpha_equation.function),
                        u32(alpha_equation.dst_factor));
        }
        const bool square_color =
            control.enable && writes_color && color_rewrite == BlendRewriteResult::Squared;
        const bool square_alpha =
            control.enable && writes_alpha && alpha_rewrite == BlendRewriteResult::Squared;
        needs_square_pass |= square_color || square_alpha;

        const auto src_color = LiverpoolToVK::BlendFactor(color_equation.src_factor);
        const auto dst_color = LiverpoolToVK::BlendFactor(color_equation.dst_factor);

        attachments[i] = vk::PipelineColorBlendAttachmentState{
            .blendEnable = control.enable,
            .srcColorBlendFactor = src_color,
            .dstColorBlendFactor = dst_color,
            .colorBlendOp = LiverpoolToVK::BlendOp(color_equation.function),
            .srcAlphaBlendFactor = LiverpoolToVK::BlendFactor(alpha_equation.src_factor),
            .dstAlphaBlendFactor = LiverpoolToVK::BlendFactor(alpha_equation.dst_factor),
            .alphaBlendOp = LiverpoolToVK::BlendOp(alpha_equation.function),
            .colorWriteMask =
                instance.IsDynamicColorWriteMaskSupported()
                    ? vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA
                    : key.write_masks[i],
        };
        square_attachments[i] = vk::PipelineColorBlendAttachmentState{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eZero,
            .dstColorBlendFactor = square_color ? vk::BlendFactor::eDstColor : vk::BlendFactor::eOne,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = square_alpha ? vk::BlendFactor::eDstAlpha : vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = attachments[i].colorWriteMask,
        };

        // On GCN GPU there is an additional mask which allows to control color components exported
        // from a pixel shader. A situation possible, when the game may mask out the alpha channel,
        // while it is still need to be used in blending ops. For such cases, HW will default alpha
        // to 1 and perform the blending, while shader normally outputs 0 in the last component.
        // Unfortunatelly, Vulkan doesn't provide any control on blend inputs, so below we detecting
        // such cases and override alpha value in order to emulate HW behaviour.
        const auto has_alpha_masked_out =
            (key.cb_shader_mask.GetMask(i) & AmdGpu::ColorBufferMask::ComponentA) == 0;
        const auto has_src_alpha_in_src_blend = src_color == vk::BlendFactor::eSrcAlpha ||
                                                src_color == vk::BlendFactor::eOneMinusSrcAlpha;
        const auto has_src_alpha_in_dst_blend = dst_color == vk::BlendFactor::eSrcAlpha ||
                                                dst_color == vk::BlendFactor::eOneMinusSrcAlpha;
        if (has_alpha_masked_out && has_src_alpha_in_src_blend) {
            attachments[i].srcColorBlendFactor = src_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }
        if (has_alpha_masked_out && has_src_alpha_in_dst_blend) {
            attachments[i].dstColorBlendFactor = dst_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }
    }

    const vk::PipelineColorBlendStateCreateInfo color_blending = {
        .logicOpEnable =
            instance.IsLogicOpSupported() && key.logic_op != AmdGpu::ColorControl::LogicOp::Copy,
        .logicOp = LiverpoolToVK::LogicOp(key.logic_op),
        .attachmentCount = key.num_color_attachments,
        .pAttachments = attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };

    // Required by spec unless VK_EXT_extended_dynamic_state3 is supported.
    // In practice, we use dynamic state for all of it.
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info = {};

    const vk::GraphicsPipelineCreateInfo pipeline_info = {
        .pNext = &pipeline_rendering_ci,
        .stageCount = static_cast<u32>(shader_stages.size()),
        .pStages = shader_stages.data(),
        .pVertexInputState = !instance.IsVertexInputDynamicState() ? &vertex_input_info : nullptr,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = &tessellation_state,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_chain.get(),
        .pMultisampleState = &sdata.multisampling,
        .pDepthStencilState =
            !instance.IsExtendedDynamicState3Supported() ? &depth_stencil_info : nullptr,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = *pipeline_layout,
    };

    const auto binary_directory = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
        Common::ElfInfo::Instance().GameSerial() / "pipeline-binaries";
    auto [pipeline_result, pipe] =
        CreateCachedGraphicsPipeline(device, pipeline_cache, pipeline_info, key,
                                     instance.GetPipelineBinaryGlobalKey(), binary_directory);
    if (TestPipelineRefusal(false)) {
        pipeline_result = vk::Result::eErrorInitializationFailed;
        pipe.reset();
    }
    const u64 key_hash = std::hash<GraphicsPipelineKey>{}(key);
    if (pipeline_result != vk::Result::eSuccess) {
        pipe = CreateRefusedAgain(device, pipeline_info, pipeline_result, key_hash, "graphics pipeline");
    }
    pipeline = std::move(pipe);
    if (!pipeline) {
        g_gow3_pipeline_total_ns += NsSince(started);
        return; // Failed(): its draws are skipped
    }
    SetObjectName(device, *pipeline, "Graphics Pipeline {}", debug_str);

    if (needs_square_pass) {
        auto square_blending = color_blending;
        square_blending.logicOpEnable = false;
        square_blending.pAttachments = square_attachments.data();
        auto square_info = pipeline_info;
        square_info.pColorBlendState = &square_blending;
        auto [square_result, square] =
            CreateCachedGraphicsPipeline(device, pipeline_cache, square_info, key,
                                         instance.GetPipelineBinaryGlobalKey(), binary_directory);
        if (square_result != vk::Result::eSuccess) {
            square = CreateRefusedAgain(device, square_info, square_result, key_hash,
                                        "squaring pipeline");
        }
        if (!square) {
            pipeline.reset(); // Failed(): the draws need both
            g_gow3_pipeline_total_ns += NsSince(started);
            return;
        }
        square_pipeline = std::move(square);
        SetObjectName(device, *square_pipeline, "Graphics Pipeline {} squaring pass", debug_str);
    }
    // gow3: HDR10 output keeps the upscaled frame, its HUD and the display buffer in RGBA16F
    // (TemporalUpscaler::HdrChain). Draws redirected there need this variant: same shaders and
    // state, only color target 0's format differs (about 1 in 12 pipelines in Uncharted 2).
    // HDR10 tone pass shadow (TemporalUpscaler::HdrShadowTarget): this pipeline with the
    // replacement fragment shader and an RGBA16F target. Brightness comes from binding 12.
    // When HDR is on now (HdrPipelines) both are built at once; when HDR is off, only the
    // candidates keep the construction state so enabling HDR live can build them on first use
    // (EnsureHdrFloatVariant / EnsureHdrShadowVariant). SDR sessions build no HDR pipeline.
    const bool hdr_allowed = EmulatorSettings.IsHdrAllowed();
    const bool float_candidate =
        hdr_allowed && key.num_color_attachments == 1 && !needs_square_pass &&
        (color_formats[0] == vk::Format::eR8G8B8A8Unorm ||
         color_formats[0] == vk::Format::eR8G8B8A8Srgb);
    const auto* fragment_info = stages[u32(Shader::SwStage::Fragment)];
    const bool shadow_candidate = hdr_allowed && hdr_settings_binding && fragment_info &&
                                  key.num_color_attachments == 1 && !needs_square_pass &&
                                  HdrShadowShader(fragment_info->pgm_hash);
    // gow3 Frame Generation UIR: every single-target, single-sample, non-squaring pipeline keeps
    // its construction state so a coverage-alpha variant (R8Unorm target, ONE/ONE_MINUS_SRC_ALPHA
    // alpha blend) can be built on first use when its draws are redirected to the UI layer.
    const bool coverage_candidate = key.num_color_attachments == 1 && !needs_square_pass &&
                                    key.color_samples[0] <= 1 && key.depth_samples <= 1;
    if (float_candidate || shadow_candidate || coverage_candidate) {
        auto source = std::make_unique<HdrVariantSource>();
        source->sdata = sdata;
        source->color_formats = color_formats;
        source->attachments = attachments;
        source->depth_format = depth_format;
        source->pipeline_cache = pipeline_cache;
        source->float_candidate = float_candidate;
        source->shadow_candidate = shadow_candidate;
        source->coverage_candidate = coverage_candidate;
        source->device = device;
        source->owned_modules = owned_aux_modules;
        aux_guard.transferred = true;
        for (const auto& stage : shader_stages) {
            if (source->stage_count < source->stages.size()) {
                source->stages[source->stage_count++] = {stage.stage, stage.module};
            }
        }
        hdr_variants = std::move(source);
    }
    if (HdrPipelines()) {
        if (hdr_variants && hdr_variants->float_candidate) {
            EnsureHdrFloatVariant();
        }
        if (hdr_variants && hdr_variants->shadow_candidate) {
            EnsureHdrShadowVariant();
        }
    }
    g_gow3_pipeline_total_ns += NsSince(started);
    ++g_gow3_pipelines_built;
}

bool GraphicsPipeline::EnsureHdrFloatVariant() const {
    if (float_pipeline) {
        return true;
    }
    if (!hdr_variants || !hdr_variants->float_candidate) {
        return false;
    }
    float_pipeline = BuildHdrVariant(vk::Format::eR16G16B16A16Sfloat, vk::ShaderModule{});
    return bool(float_pipeline);
}

bool GraphicsPipeline::EnsureCoverageVariant() const {
    if (coverage_pipeline) {
        return true;
    }
    if (!hdr_variants || !hdr_variants->coverage_candidate) {
        return false;
    }
    coverage_pipeline = BuildHdrVariant(vk::Format::eR8Unorm, vk::ShaderModule{}, true);
    return bool(coverage_pipeline);
}

bool GraphicsPipeline::EnsureHdrShadowVariant() const {
    if (hdr_shadow_pipeline) {
        return true;
    }
    if (!hdr_variants || !hdr_variants->shadow_candidate) {
        return false;
    }
    const auto* fragment = stages[u32(Shader::SwStage::Fragment)];
    if (!fragment) {
        return false;
    }
    const std::vector<u32>* code = HdrShadowShader(fragment->pgm_hash);
    if (!code) {
        return false;
    }
    const vk::Device device = instance.GetDevice();
    const auto module = Check<"create HDR shadow shader">(device.createShaderModule({
        .codeSize = code->size() * sizeof(u32),
        .pCode = code->data(),
    }));
    hdr_shadow_pipeline = BuildHdrVariant(vk::Format::eR16G16B16A16Sfloat, module);
    device.destroyShaderModule(module);
    if (!hdr_shadow_pipeline) {
        static std::atomic<u32> refused{0};
        if (refused.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("HDR: the tone pass shadow pipeline was refused (shader %016llx)\n",
                        static_cast<unsigned long long>(fragment->pgm_hash));
            std::fflush(stdout);
        }
    }
    return bool(hdr_shadow_pipeline);
}

vk::UniquePipeline GraphicsPipeline::BuildHdrVariant(vk::Format color_format,
                                                      vk::ShaderModule fragment_module,
                                                      bool coverage) const {
    if (!hdr_variants) {
        return {};
    }
    const HdrVariantSource& source = *hdr_variants;
    const SerializationSupport& sdata = source.sdata;
    const vk::Device device = instance.GetDevice();
    const bool is_rect_list = key.prim_type == AmdGpu::PrimitiveType::RectList;
    const bool is_quad_list = key.prim_type == AmdGpu::PrimitiveType::QuadList;

    const vk::PipelineVertexInputDivisorStateCreateInfo divisor_state = {
        .vertexBindingDivisorCount = static_cast<u32>(sdata.divisors.size()),
        .pVertexBindingDivisors = sdata.divisors.data(),
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input_info = {
        .pNext = sdata.divisors.empty() ? nullptr : &divisor_state,
        .vertexBindingDescriptionCount = static_cast<u32>(sdata.vertex_bindings.size()),
        .pVertexBindingDescriptions = sdata.vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(sdata.vertex_attributes.size()),
        .pVertexAttributeDescriptions = sdata.vertex_attributes.data(),
    };
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly = {
        .topology = LiverpoolToVK::PrimitiveType(key.prim_type),
    };
    const vk::PipelineTessellationStateCreateInfo tessellation_state = {
        .patchControlPoints = is_rect_list ? 3U : (is_quad_list ? 4U : key.patch_control_points),
    };
    vk::StructureChain raster_chain = {
        vk::PipelineRasterizationStateCreateInfo{
            .depthClampEnable = key.depth_clamp_enable &&
                                (!key.depth_clip_enable || instance.IsDepthClipEnableSupported()),
            .rasterizerDiscardEnable = false,
            .polygonMode = LiverpoolToVK::PolygonMode(key.polygon_mode),
            .lineWidth = 1.0f,
        },
        vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT{
            .provokingVertexMode = key.provoking_vtx_last == AmdGpu::ProvokingVtxLast::First
                                       ? vk::ProvokingVertexModeEXT::eFirstVertex
                                       : vk::ProvokingVertexModeEXT::eLastVertex,
        },
        vk::PipelineRasterizationDepthClipStateCreateInfoEXT{
            .depthClipEnable = key.depth_clip_enable,
        },
    };
    if (!instance.IsProvokingVertexSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT>();
    }
    if (!instance.IsDepthClipEnableSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationDepthClipStateCreateInfoEXT>();
    }
    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control = {
        .negativeOneToOne = key.clip_space == AmdGpu::ClipSpace::MinusWToW,
    };
    const vk::PipelineViewportStateCreateInfo viewport_info = {
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };
    boost::container::static_vector<vk::DynamicState, 32> dynamic_states = {
        vk::DynamicState::eViewportWithCount,  vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eBlendConstants,     vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::eDepthBias,
        vk::DynamicState::eStencilTestEnable,  vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilOp,          vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,          vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,          vk::DynamicState::ePrimitiveRestartEnable,
    };
    if (instance.IsDepthBoundsSupported()) {
        dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
        dynamic_states.push_back(vk::DynamicState::eDepthBounds);
    }
    if (instance.IsDynamicColorWriteMaskSupported()) {
        dynamic_states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    if (instance.IsVertexInputDynamicState()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputEXT);
    } else if (!sdata.vertex_bindings.empty()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputBindingStride);
    }
    const vk::PipelineDynamicStateCreateInfo dynamic_info = {
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages>
        shader_stages;
    for (u32 i = 0; i < source.stage_count; ++i) {
        const auto& source_stage = source.stages[i];
        vk::ShaderModule module = source_stage.module;
        if (fragment_module && source_stage.stage == vk::ShaderStageFlagBits::eFragment) {
            module = fragment_module;
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = source_stage.stage,
            .module = module,
            .pName = "main",
        });
    }
    for (auto& stage : shader_stages) {
        // gow3 (Mevlock 9faefc9d): only the stages the device lists can be required to use 64.
        stage.pNext = instance.CanRequireSubgroupSize64(stage.stage) ? &subgroup_size_ci : nullptr;
    }

    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats = source.color_formats;
    if (key.num_color_attachments > 0) {
        color_formats[0] = color_format;
    }
    std::array<vk::SampleCountFlagBits, AmdGpu::NUM_COLOR_BUFFERS> color_samples;
    std::ranges::transform(key.color_samples, color_samples.begin(), [this](u8 num_samples) {
        return num_samples ? LiverpoolToVK::NumSamples(num_samples, instance.GetColorSampleCounts())
                           : vk::SampleCountFlagBits::e1;
    });
    const vk::AttachmentSampleCountInfoAMD mixed_samples = {
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = color_samples.data(),
        .depthStencilAttachmentSamples =
            LiverpoolToVK::NumSamples(key.depth_samples, instance.GetDepthSampleCounts()),
    };
    const vk::PipelineRenderingCreateInfo pipeline_rendering_ci = {
        .pNext = instance.IsMixedDepthSamplesSupported() ? &mixed_samples : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = key.z_format != AmdGpu::DepthBuffer::ZFormat::Invalid
                                     ? source.depth_format
                                     : vk::Format::eUndefined,
        .stencilAttachmentFormat = key.stencil_format != AmdGpu::DepthBuffer::StencilFormat::Invalid
                                       ? source.depth_format
                                       : vk::Format::eUndefined,
    };
    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> attachments =
        source.attachments;
    if (coverage) {
        // UI coverage alpha: a_out = a_src + a_dst * (1 - a_src). The fragment shader's alpha is
        // the source opacity; the R8Unorm target's R channel receives it (alpha blending reads
        // SRC_ALPHA regardless of the destination channel). The guest's colour blend state is
        // deliberately not reused (it may premultiply in RGB or leave alpha at the destination).
        attachments[0] = vk::PipelineColorBlendAttachmentState{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne,
            .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne,
            .dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR,
        };
    }
    const vk::PipelineColorBlendStateCreateInfo color_blending = {
        .logicOpEnable = !coverage && instance.IsLogicOpSupported() &&
                         key.logic_op != AmdGpu::ColorControl::LogicOp::Copy,
        .logicOp = LiverpoolToVK::LogicOp(key.logic_op),
        .attachmentCount = key.num_color_attachments,
        .pAttachments = attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info = {};
    const vk::GraphicsPipelineCreateInfo pipeline_info = {
        .pNext = &pipeline_rendering_ci,
        .stageCount = static_cast<u32>(shader_stages.size()),
        .pStages = shader_stages.data(),
        .pVertexInputState = !instance.IsVertexInputDynamicState() ? &vertex_input_info : nullptr,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = &tessellation_state,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_chain.get(),
        .pMultisampleState = &sdata.multisampling,
        .pDepthStencilState =
            !instance.IsExtendedDynamicState3Supported() ? &depth_stencil_info : nullptr,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = *pipeline_layout,
    };
    const auto binary_directory = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                                  Common::ElfInfo::Instance().GameSerial() / "pipeline-binaries";
    auto [result, pipe] = CreateCachedGraphicsPipeline(
        device, source.pipeline_cache, pipeline_info, key, instance.GetPipelineBinaryGlobalKey(),
        binary_directory);
    if (TestPipelineRefusal(false)) {
        result = vk::Result::eErrorInitializationFailed;
        pipe.reset();
    }
    if (result != vk::Result::eSuccess) {
        pipe = CreateRefusedAgain(device, pipeline_info, result,
                                  std::hash<GraphicsPipelineKey>{}(key), "graphics pipeline");
    }
    if (pipe) {
        SetObjectName(device, *pipe,
                      coverage          ? "Graphics Pipeline {} coverage alpha"
                      : fragment_module ? "Graphics Pipeline {} HDR shadow"
                                        : "Graphics Pipeline {} float target",
                      GetDebugString());
    }
    return std::move(pipe);
}

GraphicsPipeline::~GraphicsPipeline() = default;

template <typename Attribute, typename Binding>
void GraphicsPipeline::GetVertexInputs(
    VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const {
    using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
    if (!fetch_shader || fetch_shader->attributes.empty()) {
        return;
    }
    const auto& vs_info = GetStage(Shader::SwStage::Vertex);
    for (const auto& attrib : fetch_shader->attributes) {
        const auto step_rate = attrib.GetStepRate();
        const auto buffer = attrib.GetSharp(vs_info);
        attributes.push_back(Attribute{
            .location = attrib.semantic,
            .binding = attrib.semantic,
            .format = LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt()),
            .offset = 0,
        });
        bindings.push_back(Binding{
            .binding = attrib.semantic,
            .stride = buffer.GetStride(),
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
        });
        const u32 divisor = step_rate == InstanceIdType::OverStepRate0
                                ? step_rate_0
                                : (step_rate == InstanceIdType::OverStepRate1 ? step_rate_1 : 1);
        if constexpr (std::is_same_v<Binding, vk::VertexInputBindingDescription2EXT>) {
            bindings.back().divisor = divisor;
        } else if (step_rate != InstanceIdType::None) {
            divisors.push_back(vk::VertexInputBindingDivisorDescriptionEXT{
                .binding = attrib.semantic,
                .divisor = divisor,
            });
        }
        guest_buffers.emplace_back(buffer);
    }
}

// Declare templated GetVertexInputs for necessary types.
template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription>& attributes,
    VertexInputs<vk::VertexInputBindingDescription>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const;
template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
    VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const;

void GraphicsPipeline::BuildDescSetLayout(bool preloading) {
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    u32 binding{};

    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto stage_bit = LogicalStageToStageBit[u32(stage->sw_stage)];
        for (const auto& buffer : stage->buffers) {
            const auto sharp =
                preloading ? AmdGpu::Buffer{}
                           : buffer.GetSharp(*stage); // See for the comment in compute PL creation
            bindings.push_back({
                .binding = binding++,
                .descriptorType = BufferDescriptorType(buffer, stage->pgm_hash),
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
        for (const auto& image : stage->images) {
            const u32 num_bindings = image.NumBindings(*stage);
            bindings.push_back({
                .binding = binding,
                .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage
                                                   : vk::DescriptorType::eSampledImage,
                .descriptorCount = num_bindings,
                .stageFlags = stage_bit,
            });
            binding += num_bindings;
        }
        for (const auto& sampler : stage->samplers) {
            bindings.push_back({
                .binding = binding++,
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
    }
    // The tone pass replacement adds a settings buffer after the translated bindings 0-11. The
    // binding is part of the layout whenever HDR is allowed and the GPU can run the replacement,
    // not only while HDR is on: a tone pass pipeline built during an SDR session must be able to
    // get its shadow pipeline when HDR is enabled live (no full pipeline rebuild). Bindings are
    // only pushed when the shadow is actually drawn.
    const auto* ps = stages[u32(Shader::SwStage::Fragment)];
    hdr_settings_binding = ps && u32(ps->pgm_hash) == 0x3371ae8d && binding == 12 &&
                           EmulatorSettings.IsHdrAllowed() &&
                           HdrShadowShaderUsable(instance, HdrPipelines()) &&
                           HdrShadowShader(ps->pgm_hash);
    if (hdr_settings_binding) {
        bindings.push_back({.binding = binding++,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .descriptorCount = 1,
                            .stageFlags = vk::ShaderStageFlagBits::eFragment});
    }
    uses_push_descriptors = binding < instance.MaxPushDescriptors();
    const auto flags = uses_push_descriptors
                           ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                           : vk::DescriptorSetLayoutCreateFlagBits{};
    const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
        .flags = flags,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    auto [layout_result, layout] =
        instance.GetDevice().createDescriptorSetLayoutUnique(desc_layout_ci);
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create graphics descriptor set layout: {}", vk::to_string(layout_result));
    desc_layout = std::move(layout);
}

} // namespace Vulkan
