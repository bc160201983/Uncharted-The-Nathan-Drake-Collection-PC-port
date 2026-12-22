// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr3_framegen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <span>
#include <unordered_map>

#include <vk_mem_alloc.h>

#include "ffx_vk_framegeneration_presenter.h"
#include "ffx_vk_fsr3_3_1_5_bridge.h"
#include "gow3_settings.h"
#include "video_core/renderer_vulkan/ffx_official.h"
#include "video_core/host_shaders/fs_tri_vert.h"
#include "video_core/host_shaders/fsr3_fg_color_hdr_comp.h"
#include "video_core/host_shaders/fsr3_fg_color_ldr_comp.h"
#include "video_core/host_shaders/fsr3_fg_depth_comp.h"
#include "video_core/host_shaders/fsr3_fg_output_frag.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {

bool Finite(float value) {
    return std::isfinite(value);
}

bool FinitePositive(float value) {
    return std::isfinite(value) && value > 0.0f;
}

bool FiniteVector(const float* value, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!Finite(value[i])) {
            return false;
        }
    }
    return true;
}

} // namespace

struct Fsr3FrameGen::Impl {
    Impl(const Instance& instance_, Scheduler& scheduler_)
        : instance{instance_}, scheduler{scheduler_} {}
    ~Impl() {
        std::scoped_lock lock{mutex};
        DestroyContext();
        DestroyImages();
        DestroyPipelines();
    }

    const Instance& instance;
    Scheduler& scheduler;
    std::mutex mutex;
    std::string error;

    // Pipelines and descriptor layouts (built once, independent of frame sizes).
    bool pipelines_ready{false};
    vk::UniqueDescriptorSetLayout compute_desc_layout;
    vk::UniquePipelineLayout compute_pipeline_layout;
    vk::UniquePipeline color_pipeline_ldr;
    vk::UniquePipeline color_pipeline_hdr;
    vk::UniquePipeline depth_pipeline;
    vk::UniqueDescriptorSetLayout output_desc_layout;
    vk::UniquePipelineLayout output_pipeline_layout;
    std::unordered_map<int, vk::UniquePipeline> output_pipelines;

    // FSR 3 context and its persistent (non-imported) conversion images.
    FfxVkFsr3_3_1_6FrameGenerationContext* context{};
    std::unique_ptr<FfxOfficial::FrameGen> official;
    bool official_active{};
    int active_provider{-1};
    vk::Format color_format{};
    bool hdr{};
    u32 display_width{}, display_height{};
    u32 render_width{}, render_height{};
    vk::Image color_input{};
    VmaAllocation color_input_allocation{};
    vk::ImageView color_input_view{};
    /// FSR 3.1.6 hudless input conversion (same normalized RGBA8/RGBA16F domain as color_input).
    vk::Image hudless_input{};
    VmaAllocation hudless_input_allocation{};
    vk::ImageView hudless_input_view{};
    vk::Image depth_input{};
    VmaAllocation depth_input_allocation{};
    vk::ImageView depth_input_view{};
    vk::Image fsr_output{};
    VmaAllocation fsr_output_allocation{};
    vk::ImageView fsr_output_view{};
    vk::ImageLayout color_input_layout{vk::ImageLayout::eUndefined};
    vk::ImageLayout hudless_input_layout{vk::ImageLayout::eUndefined};
    vk::ImageLayout depth_input_layout{vk::ImageLayout::eUndefined};
    vk::ImageLayout fsr_output_layout{vk::ImageLayout::eUndefined};
    u64 pending_error_frame{};

    void SetError(std::string text) {
        error = std::move(text);
    }

    vk::UniquePipeline CreateComputePipeline(vk::PipelineLayout layout,
                                             std::span<const u32> code) {
        const vk::Device device = instance.GetDevice();
        const vk::ShaderModule module = CompileSPV(code, device);
        if (!module) {
            SetError("FSR 3 Frame Generation shader module creation failed");
            return {};
        }
        const vk::ComputePipelineCreateInfo info{
            .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                      .module = module,
                      .pName = "main"},
            .layout = layout,
        };
        auto [result, pipeline] = device.createComputePipelineUnique({}, info);
        device.destroyShaderModule(module);
        if (result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation compute pipeline creation failed");
            return {};
        }
        return std::move(pipeline);
    }

    vk::UniquePipeline CreateOutputPipeline(vk::Format format) {
        const vk::Device device = instance.GetDevice();
        const vk::ShaderModule vs = CompileSPV(FS_TRI_VERT, device);
        const vk::ShaderModule fs = CompileSPV(FSR3_FG_OUTPUT_FRAG, device);
        if (!vs || !fs) {
            if (vs) device.destroyShaderModule(vs);
            if (fs) device.destroyShaderModule(fs);
            SetError("FSR 3 Frame Generation output shader creation failed");
            return {};
        }
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = fs, .pName = "main"},
        };
        const vk::PipelineVertexInputStateCreateInfo vertex_input{
            .vertexBindingDescriptionCount = 0u,
            .vertexAttributeDescriptionCount = 0u,
        };
        const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        const vk::Viewport viewport{
            .x = 0.0f, .y = 0.0f, .width = 1.0f, .height = 1.0f,
            .minDepth = 0.0f, .maxDepth = 1.0f,
        };
        const vk::Rect2D scissor{.offset = {0, 0}, .extent = {1, 1}};
        const vk::PipelineViewportStateCreateInfo viewport_state{
            .viewportCount = 1,
            .pViewports = &viewport,
            .scissorCount = 1,
            .pScissors = &scissor,
        };
        const vk::PipelineRasterizationStateCreateInfo rasterization{
            .depthClampEnable = false,
            .rasterizerDiscardEnable = false,
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eClockwise,
            .depthBiasEnable = false,
            .lineWidth = 1.0f,
        };
        const vk::PipelineMultisampleStateCreateInfo multisampling{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const vk::PipelineColorBlendAttachmentState attachment{
            .blendEnable = false,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo color_blending{
            .logicOpEnable = false,
            .logicOp = vk::LogicOp::eCopy,
            .attachmentCount = 1,
            .pAttachments = &attachment,
            .blendConstants = std::array{0.0f, 0.0f, 0.0f, 0.0f},
        };
        const std::array dynamic_states{vk::DynamicState::eViewport,
                                        vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
            .pDynamicStates = dynamic_states.data(),
        };
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &format,
        };
        const vk::GraphicsPipelineCreateInfo info{
            .pNext = &rendering,
            .stageCount = static_cast<u32>(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &input_assembly,
            .pViewportState = &viewport_state,
            .pRasterizationState = &rasterization,
            .pMultisampleState = &multisampling,
            .pColorBlendState = &color_blending,
            .pDynamicState = &dynamic,
            .layout = *output_pipeline_layout,
        };
        auto [result, pipeline] = device.createGraphicsPipelineUnique({}, info);
        device.destroyShaderModule(vs);
        device.destroyShaderModule(fs);
        if (result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation output pipeline creation failed");
            return {};
        }
        return std::move(pipeline);
    }

    bool EnsurePipelines() {
        if (pipelines_ready) {
            return true;
        }
        const vk::Device device = instance.GetDevice();
        const std::array compute_bindings{
            vk::DescriptorSetLayoutBinding{
                .binding = 0,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
            vk::DescriptorSetLayoutBinding{
                .binding = 1,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            },
        };
        auto desc_layout = device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(compute_bindings.size()),
            .pBindings = compute_bindings.data(),
        });
        if (desc_layout.result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation compute descriptor layout creation failed");
            return false;
        }
        compute_desc_layout = std::move(desc_layout.value);
        auto compute_layout = device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*compute_desc_layout,
        });
        if (compute_layout.result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation compute pipeline layout creation failed");
            return false;
        }
        compute_pipeline_layout = std::move(compute_layout.value);
        color_pipeline_ldr = CreateComputePipeline(*compute_pipeline_layout, FSR3_FG_COLOR_LDR_COMP);
        color_pipeline_hdr = CreateComputePipeline(*compute_pipeline_layout, FSR3_FG_COLOR_HDR_COMP);
        depth_pipeline = CreateComputePipeline(*compute_pipeline_layout, FSR3_FG_DEPTH_COMP);
        if (!color_pipeline_ldr || !color_pipeline_hdr || !depth_pipeline) {
            return false;
        }
        const vk::DescriptorSetLayoutBinding output_binding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        auto output_desc = device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 1,
            .pBindings = &output_binding,
        });
        if (output_desc.result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation output descriptor layout creation failed");
            return false;
        }
        output_desc_layout = std::move(output_desc.value);
        auto output_layout = device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*output_desc_layout,
        });
        if (output_layout.result != vk::Result::eSuccess) {
            SetError("FSR 3 Frame Generation output pipeline layout creation failed");
            return false;
        }
        output_pipeline_layout = std::move(output_layout.value);
        pipelines_ready = true;
        return true;
    }

    void DestroyPipelines() {
        output_pipelines.clear();
        color_pipeline_ldr.reset();
        color_pipeline_hdr.reset();
        depth_pipeline.reset();
        output_pipeline_layout.reset();
        output_desc_layout.reset();
        compute_pipeline_layout.reset();
        compute_desc_layout.reset();
        pipelines_ready = false;
    }

    bool CreateImage(vk::Format format, u32 width, u32 height, vk::ImageUsageFlags usage,
                     vk::Image& image, VmaAllocation& allocation, vk::ImageView& view) {
        const vk::ImageCreateInfo image_info{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        const VmaAllocationCreateInfo alloc_info{
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        const VkImageCreateInfo unsafe_info = static_cast<VkImageCreateInfo>(image_info);
        VkImage native_image{};
        if (vmaCreateImage(instance.GetAllocator(), &unsafe_info, &alloc_info, &native_image,
                           &allocation, nullptr) != VK_SUCCESS) {
            allocation = {};
            SetError("FSR 3 Frame Generation could not allocate a conversion image");
            return false;
        }
        image = vk::Image{native_image};
        auto [result, created_view] = instance.GetDevice().createImageView({
            .image = image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(instance.GetAllocator(), image, allocation);
            image = nullptr;
            allocation = {};
            SetError("FSR 3 Frame Generation could not create a conversion image view");
            return false;
        }
        view = created_view;
        return true;
    }

    void DestroyImages() {
        const vk::Device device = instance.GetDevice();
        const VmaAllocator allocator = instance.GetAllocator();
        if (color_input_view) device.destroyImageView(color_input_view);
        if (color_input) vmaDestroyImage(allocator, color_input, color_input_allocation);
        if (hudless_input_view) device.destroyImageView(hudless_input_view);
        if (hudless_input) vmaDestroyImage(allocator, hudless_input, hudless_input_allocation);
        if (depth_input_view) device.destroyImageView(depth_input_view);
        if (depth_input) vmaDestroyImage(allocator, depth_input, depth_input_allocation);
        if (fsr_output_view) device.destroyImageView(fsr_output_view);
        if (fsr_output) vmaDestroyImage(allocator, fsr_output, fsr_output_allocation);
        color_input_view = nullptr;
        color_input = nullptr;
        color_input_allocation = {};
        hudless_input_view = nullptr;
        hudless_input = nullptr;
        hudless_input_allocation = {};
        depth_input_view = nullptr;
        depth_input = nullptr;
        depth_input_allocation = {};
        fsr_output_view = nullptr;
        fsr_output = nullptr;
        fsr_output_allocation = {};
        color_input_layout = vk::ImageLayout::eUndefined;
        hudless_input_layout = vk::ImageLayout::eUndefined;
        depth_input_layout = vk::ImageLayout::eUndefined;
        fsr_output_layout = vk::ImageLayout::eUndefined;
    }

    void DestroyContext() {
        official.reset();
        if (context) {
            ffxVkFsr3_3_1_6FrameGenerationContextDestroy(context);
            context = nullptr;
        }
        official_active = false;
    }

    bool EnsureContext() {
        if (context) {
            return true;
        }
        FfxVkFsr3_3_1_6FrameGenerationCreateInfo info{};
        info.physicalDevice = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());
        info.device = static_cast<VkDevice>(instance.GetDevice());
        info.maxRenderWidth = render_width;
        info.maxRenderHeight = render_height;
        info.displayWidth = display_width;
        info.displayHeight = display_height;
        info.colorFormat = static_cast<VkFormat>(color_format);
        FfxVkFsr3_3_1_6FrameGenerationContext* created{};
        const auto result =
            ffxVkFsr3_3_1_6FrameGenerationContextCreate(&info, &created);
        if (result != FFX_VK_FSR3_3_1_6_FRAMEGEN_OK || !created) {
            SetError("FSR 3 Frame Generation context creation failed");
            std::printf("Frame Generation: FSR 3 context creation failed (code %d)\n",
                        static_cast<int>(result));
            return false;
        }
        context = created;
        return true;
    }

    bool EnsureResources(const Inputs& inputs, bool& recreated) {
        recreated = false;
        const bool want_hdr = inputs.hdr;
        const vk::Format want_format =
            want_hdr ? vk::Format::eR16G16B16A16Sfloat : vk::Format::eR8G8B8A8Unorm;
        const vk::Format output_format = inputs.color_format;
        if (want_hdr && output_format != vk::Format::eA2B10G10R10UnormPack32) {
            SetError("FSR 3 Frame Generation: HDR input frame format is unsupported");
            return false;
        }
        if (!want_hdr && output_format != vk::Format::eR8G8B8A8Unorm &&
            output_format != vk::Format::eB8G8R8A8Unorm) {
            SetError("FSR 3 Frame Generation: SDR input frame format is unsupported");
            return false;
        }
        const auto& settings = Gow3Settings::Get();
        const int selected_provider = settings.frame_gen.load();
        bool want_official = false;
        FfxOfficial::FrameGen::Version official_version = FfxOfficial::FrameGen::Version::Auto;
        if (selected_provider == Gow3Settings::FrameGenFsr4) {
            want_official = true;
            official_version = FfxOfficial::FrameGen::Version::Fsr4;
        } else if (selected_provider == Gow3Settings::FrameGenFsr3 &&
                   FfxOfficial::Installed(true)) {
            std::string problem;
            const auto versions = FfxOfficial::QueryFrameGenVersions(instance, &problem);
            if (FfxOfficial::HasMajor(versions, 3)) {
                want_official = true;
                official_version = FfxOfficial::FrameGen::Version::Fsr3;
            }
        }
        const bool have_context = context || official;
        const bool changed = have_context &&
                             (want_hdr != hdr || display_width != inputs.width ||
                              display_height != inputs.height ||
                              render_width != inputs.render_width ||
                              render_height != inputs.render_height ||
                              color_format != want_format ||
                              want_official != official_active ||
                              selected_provider != active_provider);
        if (changed) {
            // The previous context/images may still be referenced by submitted work.
            scheduler.WaitSubmitted();
            DestroyContext();
            DestroyImages();
        }
        if (!context && !official) {
            recreated = true;
            if (inputs.width == 0 || inputs.height == 0 || inputs.render_width == 0 ||
                inputs.render_height == 0) {
                SetError("FSR 3 Frame Generation: invalid frame dimensions");
                return false;
            }
            DestroyImages();
            hdr = want_hdr;
            color_format = want_format;
            official_active = want_official;
            active_provider = selected_provider;
            display_width = inputs.width;
            display_height = inputs.height;
            render_width = inputs.render_width;
            render_height = inputs.render_height;
            const vk::ImageUsageFlags fsr_usage =
                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
            if (!CreateImage(color_format, display_width, display_height, fsr_usage, color_input,
                             color_input_allocation, color_input_view) ||
                !CreateImage(color_format, display_width, display_height, fsr_usage, hudless_input,
                             hudless_input_allocation, hudless_input_view) ||
                !CreateImage(vk::Format::eR32Sfloat, render_width, render_height, fsr_usage,
                             depth_input, depth_input_allocation, depth_input_view) ||
                !CreateImage(color_format, display_width, display_height,
                             fsr_usage | vk::ImageUsageFlagBits::eTransferSrc, fsr_output,
                             fsr_output_allocation, fsr_output_view)) {
                DestroyImages();
                return false;
            }
            if (want_official) {
                official = std::make_unique<FfxOfficial::FrameGen>(instance, scheduler,
                                                                    official_version);
            } else if (!EnsureContext()) {
                DestroyImages();
                return false;
            }
        }
        return true;
    }

    vk::Pipeline GetOutputPipeline(vk::Format format) {
        const auto found = output_pipelines.find(static_cast<int>(format));
        if (found != output_pipelines.end()) {
            return *found->second;
        }
        auto created = CreateOutputPipeline(format);
        if (!created) {
            return {};
        }
        vk::Pipeline handle = *created;
        output_pipelines.emplace(static_cast<int>(format), std::move(created));
        return handle;
    }
};

Fsr3FrameGen::Fsr3FrameGen(const Instance& instance, Scheduler& scheduler)
    : impl{std::make_unique<Impl>(instance, scheduler)} {}

Fsr3FrameGen::~Fsr3FrameGen() = default;

const std::string& Fsr3FrameGen::LastError() const {
    return impl->error;
}

bool Fsr3FrameGen::HasContext() const {
    return impl->context != nullptr || (impl->official && impl->official->HasContext());
}

void Fsr3FrameGen::RetireFrame(u64 completed_frame_id) {
    std::scoped_lock lock{impl->mutex};
    if (impl->context) {
        ffxVkFsr3_3_1_6FrameGenerationContextRetireFrame(impl->context, completed_frame_id);
    } else if (impl->official) {
        impl->official->RetireFrame(completed_frame_id);
    }
}

void Fsr3FrameGen::Release() {
    auto& m = *impl;
    std::scoped_lock lock{m.mutex};
    if (!m.context && !m.official && !m.color_input && !m.hudless_input && !m.depth_input &&
        !m.fsr_output) {
        return;
    }
    // Submitted commands may still reference the context, its bridge allocations or the
    // imported conversion images. Keep the scheduler's current command buffer open while
    // waiting, then tear the provider state down.
    m.scheduler.WaitSubmitted();
    m.DestroyContext();
    m.DestroyImages();
    m.pending_error_frame = 0;
    m.hdr = false;
    m.color_format = {};
    m.display_width = m.display_height = 0;
    m.render_width = m.render_height = 0;
    m.error.clear();
}

Fsr3FrameGen::Result Fsr3FrameGen::Record(vk::CommandBuffer cmdbuf, const Inputs& inputs,
                                          vk::Image output_image, vk::ImageView output_view,
                                          vk::Format output_format, vk::ImageLayout& output_layout,
                                          u64 frame_id, bool reset) {
    auto& m = *impl;
    std::scoped_lock lock{m.mutex};
    auto fail = [&](std::string text) {
        m.SetError(std::move(text));
        return Result::Failed;
    };
    if (m.pending_error_frame) {
        // The previous frame's partially recorded scheduler state can only be retired after its
        // submitted command buffer completes.
        m.scheduler.WaitSubmitted();
        if (m.context) {
            ffxVkFsr3_3_1_6FrameGenerationContextRetireFrame(m.context, m.pending_error_frame);
        }
        m.pending_error_frame = 0;
    }

    if (!inputs.color_image || !inputs.color_view || !inputs.depth_image || !inputs.depth_view ||
        !inputs.motion_image || !inputs.motion_view || !inputs.width || !inputs.height ||
        !inputs.render_width || !inputs.render_height || !output_image || !output_view) {
        return fail("FSR 3 Frame Generation: missing frame inputs");
    }
    // Optional hudless mode: both the image and its view must be supplied (the presenter passes
    // the post-processed, post-FSR1/PP HUDless in the same display format as the final colour).
    if (bool(inputs.hudless_image) != bool(inputs.hudless_view)) {
        return fail("FSR 3 Frame Generation: incomplete hudless input");
    }
    const bool has_hudless = bool(inputs.hudless_image) && bool(inputs.hudless_view);
    if (has_hudless && inputs.hudless_format != inputs.color_format) {
        return fail("FSR 3 Frame Generation: hudless input format differs from the final frame");
    }
    const auto& camera = inputs.camera;
    if (!camera.valid || !FiniteVector(camera.pos.data(), 3) ||
        !FiniteVector(camera.up.data(), 3) || !FiniteVector(camera.right.data(), 3) ||
        !FiniteVector(camera.fwd.data(), 3) || !Finite(camera.jitter[0]) ||
        !Finite(camera.jitter[1]) || !FinitePositive(camera.near_plane) ||
        !FinitePositive(camera.far_plane) || camera.far_plane <= camera.near_plane ||
        !FinitePositive(camera.fov)) {
        return fail("FSR 3 Frame Generation: invalid camera state");
    }
    if (!FinitePositive(inputs.frame_ms) || inputs.frame_ms > 1000.0f) {
        return fail("FSR 3 Frame Generation: invalid frame time");
    }
    if (!Finite(inputs.max_luminance) || inputs.max_luminance <= 0.0f) {
        return fail("FSR 3 Frame Generation: invalid peak luminance");
    }
    if (!m.EnsurePipelines()) {
        return Result::Failed;
    }
    bool recreated = false;
    if (!m.EnsureResources(inputs, recreated)) {
        return Result::Failed;
    }
    if (recreated || reset) {
        reset = true;
    }

    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const auto write = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderWrite;
    const auto barrier = [&](vk::Image image, vk::ImageAspectFlags aspect,
                             vk::ImageLayout old_layout, vk::ImageLayout new_layout,
                             vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = new_layout,
            .image = image,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };

    // Make the final frame, depth and motion inputs visible to the conversion/sampling compute work.
    barrier(inputs.color_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all,
            vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eMemoryWrite |
                vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
            compute | all, vk::AccessFlagBits2::eShaderRead);
    barrier(inputs.depth_image, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all,
            vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eMemoryWrite |
                vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
            compute | all, vk::AccessFlagBits2::eShaderRead);
    barrier(inputs.motion_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all,
            write | vk::AccessFlagBits2::eTransferWrite, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    if (has_hudless) {
        // The HUDless frame comes from the presenter's post pass (color attachment write, General).
        barrier(inputs.hudless_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eGeneral, all,
                vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eMemoryWrite |
                    vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
                compute | all, vk::AccessFlagBits2::eShaderRead);
    }

    // Color conversion into the FSR 3 input image (RGBA8 SDR or RGBA16F PQ HDR10).
    barrier(m.color_input, vk::ImageAspectFlagBits::eColor, m.color_input_layout,
            vk::ImageLayout::eGeneral, all,
            m.color_input_layout == vk::ImageLayout::eUndefined
                ? vk::AccessFlagBits2::eNone
                : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderRead |
                      vk::AccessFlagBits2::eTransferWrite,
            compute | all, write);
    m.color_input_layout = vk::ImageLayout::eGeneral;
    {
        const std::array infos{
            vk::DescriptorImageInfo{.imageView = inputs.color_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
            vk::DescriptorImageInfo{.imageView = m.color_input_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &infos[0]},
            vk::WriteDescriptorSet{.dstBinding = 1,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageImage,
                                   .pImageInfo = &infos[1]},
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute,
                            m.hdr ? *m.color_pipeline_hdr : *m.color_pipeline_ldr);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                    *m.compute_pipeline_layout, 0, writes);
        cmdbuf.dispatch((m.display_width + 7) / 8, (m.display_height + 7) / 8, 1);
    }

    // Optional hudless conversion into the same normalized RGBA8/RGBA16F domain (stored transfer
    // code values copied unchanged, alpha forced to 1) through the same colour pipeline.
    if (has_hudless) {
        barrier(m.hudless_input, vk::ImageAspectFlagBits::eColor, m.hudless_input_layout,
                vk::ImageLayout::eGeneral, all,
                m.hudless_input_layout == vk::ImageLayout::eUndefined
                    ? vk::AccessFlagBits2::eNone
                    : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderRead |
                          vk::AccessFlagBits2::eTransferWrite,
                compute | all, write);
        m.hudless_input_layout = vk::ImageLayout::eGeneral;
        const std::array infos{
            vk::DescriptorImageInfo{.imageView = inputs.hudless_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
            vk::DescriptorImageInfo{.imageView = m.hudless_input_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &infos[0]},
            vk::WriteDescriptorSet{.dstBinding = 1,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageImage,
                                   .pImageInfo = &infos[1]},
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute,
                            m.hdr ? *m.color_pipeline_hdr : *m.color_pipeline_ldr);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                    *m.compute_pipeline_layout, 0, writes);
        cmdbuf.dispatch((m.display_width + 7) / 8, (m.display_height + 7) / 8, 1);
    }

    // Depth conversion into the R32_SFLOAT image FSR 3 requires.
    barrier(m.depth_input, vk::ImageAspectFlagBits::eColor, m.depth_input_layout,
            vk::ImageLayout::eGeneral, all,
            m.depth_input_layout == vk::ImageLayout::eUndefined
                ? vk::AccessFlagBits2::eNone
                : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderRead |
                      vk::AccessFlagBits2::eTransferWrite,
            compute | all, write);
    m.depth_input_layout = vk::ImageLayout::eGeneral;
    {
        const std::array infos{
            vk::DescriptorImageInfo{.imageView = inputs.depth_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
            vk::DescriptorImageInfo{.imageView = m.depth_input_view,
                                    .imageLayout = vk::ImageLayout::eGeneral},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &infos[0]},
            vk::WriteDescriptorSet{.dstBinding = 1,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageImage,
                                   .pImageInfo = &infos[1]},
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *m.depth_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                    *m.compute_pipeline_layout, 0, writes);
        cmdbuf.dispatch((m.render_width + 7) / 8, (m.render_height + 7) / 8, 1);
    }

    // Conversion outputs are consumed by the FSR 3 compute dispatch.
    barrier(m.color_input, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, compute, vk::AccessFlagBits2::eShaderWrite, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    if (has_hudless) {
        barrier(m.hudless_input, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eGeneral, compute, vk::AccessFlagBits2::eShaderWrite,
                compute | all, vk::AccessFlagBits2::eShaderRead);
    }
    barrier(m.depth_input, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, compute, vk::AccessFlagBits2::eShaderWrite, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    barrier(m.fsr_output, vk::ImageAspectFlagBits::eColor, m.fsr_output_layout,
            vk::ImageLayout::eGeneral, all,
            m.fsr_output_layout == vk::ImageLayout::eUndefined
                ? vk::AccessFlagBits2::eNone
                : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderRead |
                      vk::AccessFlagBits2::eTransferRead,
            compute | all, write);
    m.fsr_output_layout = vk::ImageLayout::eGeneral;

    if (m.official) {
        FfxOfficial::FrameGen::Frame frame{};
        frame.cmdbuf = cmdbuf;
        frame.color = {m.color_input, m.color_input_view, m.color_format, m.display_width,
                       m.display_height};
        if (has_hudless) {
            frame.hudless = {m.hudless_input, m.hudless_input_view, m.color_format,
                             m.display_width, m.display_height};
        }
        frame.depth = {m.depth_input, m.depth_input_view, vk::Format::eR32Sfloat,
                       m.render_width, m.render_height};
        frame.motion = {inputs.motion_image, inputs.motion_view, vk::Format::eR16G16Sfloat,
                        m.render_width, m.render_height};
        frame.output = {m.fsr_output, m.fsr_output_view, m.color_format, m.display_width,
                        m.display_height};
        frame.display_width = m.display_width;
        frame.display_height = m.display_height;
        frame.render_width = m.render_width;
        frame.render_height = m.render_height;
        frame.jitter = {camera.jitter[0], camera.jitter[1]};
        for (int i = 0; i < 3; ++i) {
            frame.camera_position[size_t(i)] = camera.pos[i];
            frame.camera_up[size_t(i)] = camera.up[i];
            frame.camera_right[size_t(i)] = camera.right[i];
            frame.camera_forward[size_t(i)] = camera.fwd[i];
        }
        frame.frame_ms = inputs.frame_ms;
        frame.near_plane = camera.near_plane;
        frame.far_plane = camera.far_plane;
        frame.vertical_fov = camera.fov;
        frame.max_luminance = inputs.max_luminance;
        frame.frame_id = frame_id;
        frame.hdr = m.hdr;
        frame.reset = reset;
        const bool generated = m.official->Record(frame);
        if (!generated) {
            if (const char* problem = m.official->Problem()) {
                m.pending_error_frame = frame_id;
                return fail(std::string{"FSR Frame Generation: "} + problem);
            }
            // The reset dispatch established history, but there is no previous frame to
            // interpolate.
            return Result::ResetDispatched;
        }
    } else {
    const VkImageUsageFlags sampled_usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags writable_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    FfxVkFsr3_3_1_6FrameGenerationImage color_desc{
        static_cast<VkImage>(m.color_input),
        static_cast<VkFormat>(m.color_format),
        m.display_width,
        m.display_height,
        VK_IMAGE_LAYOUT_GENERAL,
        sampled_usage,
    };
    // Optional hudless colour: the bridge validates it (same format/extent as the final colour),
    // runs optical flow on it and sets currentBackBuffer_HUDLess for UI extraction.
    FfxVkFsr3_3_1_6FrameGenerationImage hudless_desc{};
    if (has_hudless) {
        hudless_desc = FfxVkFsr3_3_1_6FrameGenerationImage{
            static_cast<VkImage>(m.hudless_input),
            static_cast<VkFormat>(m.color_format),
            m.display_width,
            m.display_height,
            VK_IMAGE_LAYOUT_GENERAL,
            sampled_usage,
        };
    }
    FfxVkFsr3_3_1_6FrameGenerationImage depth_desc{
        static_cast<VkImage>(m.depth_input),
        VK_FORMAT_R32_SFLOAT,
        m.render_width,
        m.render_height,
        VK_IMAGE_LAYOUT_GENERAL,
        sampled_usage,
    };
    FfxVkFsr3_3_1_6FrameGenerationImage motion_desc{
        static_cast<VkImage>(inputs.motion_image),
        VK_FORMAT_R16G16_SFLOAT,
        m.render_width,
        m.render_height,
        VK_IMAGE_LAYOUT_GENERAL,
        sampled_usage,
    };
    FfxVkFsr3_3_1_6FrameGenerationImage output_desc{
        static_cast<VkImage>(m.fsr_output),
        static_cast<VkFormat>(m.color_format),
        m.display_width,
        m.display_height,
        VK_IMAGE_LAYOUT_GENERAL,
        writable_usage,
    };
    const FfxVkFsr3_3_1_6FrameGenerationTransferFunction transfer =
        m.hdr ? FFX_VK_FSR3_3_1_6_FRAMEGEN_TRANSFER_PQ
              : FFX_VK_FSR3_3_1_6_FRAMEGEN_TRANSFER_SRGB;
    FfxVkFsr3_3_1_6FrameGenerationPrepareInfo prepare{};
    prepare.commandBuffer = static_cast<VkCommandBuffer>(cmdbuf);
    prepare.color = color_desc;
    prepare.hudlessColor = hudless_desc;
    prepare.depth = depth_desc;
    prepare.motionVectors = motion_desc;
    prepare.renderWidth = m.render_width;
    prepare.renderHeight = m.render_height;
    prepare.jitterOffsetX = camera.jitter[0];
    prepare.jitterOffsetY = camera.jitter[1];
    // camera_motion's vectors are already render-pixel displacements current -> previous.
    prepare.motionVectorScaleX = 1.0f;
    prepare.motionVectorScaleY = 1.0f;
    prepare.frameTimeMilliseconds = inputs.frame_ms;
    prepare.minLuminance = 0.0f;
    prepare.maxLuminance = inputs.max_luminance;
    prepare.transferFunction = transfer;
    prepare.cameraNear = camera.near_plane;
    prepare.cameraFar = camera.far_plane;
    prepare.viewSpaceToMeters = 1.0f;
    prepare.cameraVerticalFovRadians = camera.fov;
    for (int i = 0; i < 3; ++i) {
        prepare.cameraPosition[i] = camera.pos[i];
        prepare.cameraUp[i] = camera.up[i];
        prepare.cameraRight[i] = camera.right[i];
        prepare.cameraForward[i] = camera.fwd[i];
    }
    prepare.frameId = frame_id;
    prepare.reset = reset ? VK_TRUE : VK_FALSE;
    auto result = ffxVkFsr3_3_1_6FrameGenerationContextRecordPrepare(m.context, &prepare);
    if (result != FFX_VK_FSR3_3_1_6_FRAMEGEN_OK) {
        m.pending_error_frame = frame_id;
        return fail("FSR 3 Frame Generation prepare failed (code " +
                    std::to_string(static_cast<int>(result)) + ")");
    }
    FfxVkFsr3_3_1_6FrameGenerationDispatchInfo dispatch{};
    dispatch.commandBuffer = prepare.commandBuffer;
    dispatch.color = color_desc;
    dispatch.hudlessColor = hudless_desc;
    dispatch.output = output_desc;
    dispatch.displayWidth = m.display_width;
    dispatch.displayHeight = m.display_height;
    dispatch.frameTimeMilliseconds = inputs.frame_ms;
    dispatch.cameraNear = camera.near_plane;
    dispatch.cameraFar = camera.far_plane;
    dispatch.viewSpaceToMeters = 1.0f;
    dispatch.cameraVerticalFovRadians = camera.fov;
    dispatch.minLuminance = 0.0f;
    dispatch.maxLuminance = inputs.max_luminance;
    dispatch.transferFunction = transfer;
    dispatch.frameId = frame_id;
    dispatch.reset = reset ? VK_TRUE : VK_FALSE;
    result = ffxVkFsr3_3_1_6FrameGenerationContextRecordDispatch(m.context, &dispatch);
    if (result != FFX_VK_FSR3_3_1_6_FRAMEGEN_OK) {
        m.pending_error_frame = frame_id;
        return fail("FSR 3 Frame Generation dispatch failed (code " +
                    std::to_string(static_cast<int>(result)) + ")");
    }
    if (!ffxVkFrameGenerationShouldPresentGenerated(true, reset)) {
        // The reset dispatch established history, but there is no previous frame to interpolate.
        return Result::ResetDispatched;
    }
    }

    // Generated output -> the display-format frame image (render target of any supported swapchain
    // format: RGBA8/BGRA8 or HDR10 A2B10G10R10).
    const vk::Pipeline output_pipeline = m.GetOutputPipeline(output_format);
    if (!output_pipeline) {
        return Result::Failed;
    }
    barrier(m.fsr_output, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, compute | all, write, vk::PipelineStageFlagBits2::eFragmentShader,
            vk::AccessFlagBits2::eShaderRead);
    barrier(output_image, vk::ImageAspectFlagBits::eColor, output_layout,
            vk::ImageLayout::eColorAttachmentOptimal, all,
            output_layout == vk::ImageLayout::eUndefined
                ? vk::AccessFlagBits2::eNone
                : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead |
                      vk::AccessFlagBits2::eColorAttachmentWrite |
                      vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderWrite,
            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            vk::AccessFlagBits2::eColorAttachmentWrite);
    const vk::RenderingAttachmentInfo attachment{
        .imageView = output_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering{
        .renderArea = {{0, 0}, {m.display_width, m.display_height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    cmdbuf.beginRendering(rendering);
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, output_pipeline);
    cmdbuf.setViewport(0, vk::Viewport{.x = 0.0f,
                                        .y = 0.0f,
                                        .width = float(m.display_width),
                                        .height = float(m.display_height),
                                        .minDepth = 0.0f,
                                        .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, {m.display_width, m.display_height}});
    const vk::DescriptorImageInfo source_info{.imageView = m.fsr_output_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const vk::WriteDescriptorSet write_desc{
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eSampledImage,
        .pImageInfo = &source_info,
    };
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *m.output_pipeline_layout, 0,
                                write_desc);
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    barrier(output_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eTransferSrcOptimal,
            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            vk::AccessFlagBits2::eColorAttachmentWrite, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferRead);
    output_layout = vk::ImageLayout::eTransferSrcOptimal;
    return Result::Generated;
}

} // namespace Vulkan
