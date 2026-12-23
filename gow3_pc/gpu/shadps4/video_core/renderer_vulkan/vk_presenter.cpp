// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "gow3_overlay.h"
#include "gow3_perf_stats.h"
#include "gow3_settings.h"
#include "gow3_graphics.h"
#include "gow3_movie.h"
#include "gow3_thumbnail.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_fsr3_framegen.h"
#include "video_core/renderer_vulkan/fg_hudless_policy.h"
#include "video_core/renderer_vulkan/vk_xess.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/hdr_session.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/amdgpu/liverpool.h" // gow3 21 Oct 2026: ServiceQueuedCommands
#include "video_core/texture_cache/image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>
#ifdef MemoryBarrier
#undef MemoryBarrier // gow3: winnt.h macro (through fmt), clashes with vk::MemoryBarrier
#endif

namespace Vulkan {

namespace {
/// gow3 Frame Generation: DLSS-G User Interface Recomposition (HUDless + UI coverage alpha) and
/// FSR 3.1.6 hudlessColor are on by default; the environment switches select the previous
/// non-HUDless evaluation for A/B (neither pauses Frame Generation for UI).
bool DlssUirRequested() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_DLSS_FG_UIR");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool Fsr3HudlessRequested() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_FSR3_FG_HUDLESS");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// gow3 20 Oct 2026: presents on their own queue (Instance::SeparatePresentQueue) take that
/// queue's lock only; on the graphics queue the submit lock, as before.
std::mutex& PresentLock(const Instance& instance) {
    static std::mutex present_queue_mutex;
    return instance.SeparatePresentQueue() ? present_queue_mutex : Scheduler::submit_mutex;
}
} // namespace

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

[[nodiscard]] vk::ImageBlit MakeImageBlitCrop(const Gow3Thumbnail::Crop& crop, s32 dst_width,
                                              s32 dst_height) {
    const s32 src_left = s32(crop.x);
    const s32 src_top = s32(crop.y);
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{.x = src_left, .y = src_top, .z = 0},
                vk::Offset3D{
                    .x = src_left + s32(crop.width),
                    .y = src_top + s32(crop.height),
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{.x = 0, .y = 0, .z = 0},
                vk::Offset3D{.x = dst_width, .y = dst_height, .z = 1},
            },
    };
}

// gow3: screenshot capture and ImGui overlays removed; the port presents directly.

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      draw_scheduler{instance, true}, present_scheduler{instance}, flip_scheduler{instance},
      swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();
    fsr3_frame_gen = std::make_unique<Fsr3FrameGen>(instance, draw_scheduler);

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

    // Two FSR 1/RCAS calls per presented frame when Frame Generation is active (final frame and
    // HUDless source, each a full chain): every slot must survive one swapchain ring of frames.
    fsr_pass.Create(device, instance.GetAllocator(), num_images * 2);
    pp_pass.Create(device, swapchain.GetSurfaceFormat().format,
                   vk::Format::eA2B10G10R10UnormPack32);
    Gow3Overlay::Init(instance, swapchain.GetSurfaceFormat().format, num_images);
    {
        auto& settings = Gow3Settings::Get();
        settings.hdr_supported = swapchain.HasHDR();
        if (HdrSession::DisableHdrWhenUnavailable(settings.hdr.load(),
                                                  settings.hdr_supported.load())) {
            settings.hdr = false;
            Gow3Settings::Save();
            std::printf("HDR: HDR10 is not available; HDR switched off\n");
            std::fflush(stdout);
        }
    }
    // Before the pipeline warm-up below: SDR sessions build none of the HDR10 pipelines.
    Gow3Settings::Get().hdr_pipelines = Gow3Settings::Get().hdr && swapchain.HasHDR();
    if (Gow3Settings::Get().hdr_pipelines) {
        pp_pass.EnsureHdrPipelines();
    }

    const bool binary_cache = EmulatorSettingsImpl::Flag("GOW3_PIPELINE_BINARIES", false) &&
                              EmulatorSettings.IsPipelineCacheEnabled();
    const bool capture_only = EmulatorSettingsImpl::Flag("GOW3_PIPELINE_BINARY_ISOLATED", false) &&
                              EmulatorSettingsImpl::Flag("GOW3_PIPELINE_CAPTURE_ONLY", false);
    // gow3 18 Oct 2026: the background warm-up also with pipeline binaries. On demand, each compute
    // shader was translated on the GPU thread the first time a level used it: Uncharted 3 hitched
    // 90-170 ms right after loading (35 compiles of 10-15 ms in 5 s); with the warm-up (2,440
    // pipelines in 16 s on background threads during the title screen) none were left in play.
    // GOW3_ON_DEMAND_PIPELINES=1 keeps the on-demand start.
    if (EmulatorSettingsImpl::Flag("GOW3_ON_DEMAND_PIPELINES", false) &&
        UseOnDemandPipelines(binary_cache, instance.GetPipelineBinaryGlobalKey().keySize != 0,
                            capture_only)) {
        rasterizer->GetPipelineCache().StartOnDemand();
        return;
    }

    // gow3: by default the cached pipelines load while the game runs (a corner note shows the
    // progress). Otherwise rebuilding them takes up to minutes before the first game frame:
    // show what is happening instead of a black window.
    const char* background_warmup = std::getenv("GOW3_BACKGROUND_WARMUP");
    if ((!background_warmup || *background_warmup != '0') &&
        rasterizer->GetPipelineCache().StartBackgroundWarmUp()) {
        return;
    }
    Gow3Overlay::SetLoading(true, 0, 0);
    PresentLoadingFrame();
    auto last = std::chrono::steady_clock::now();
    rasterizer->GetPipelineCache().WarmUp([&](u32 done, u32 total) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::milliseconds(250)) {
            return;
        }
        last = now;
        Gow3Overlay::SetLoading(true, done, total);
        PresentLoadingFrame();
    });
    Gow3Overlay::SetLoading(false, 0, 0);

}

Presenter::~Presenter() {

    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    Check(draw_scheduler.CommandBuffer().reset());
    Check(present_scheduler.CommandBuffer().reset());
    Check(flip_scheduler.CommandBuffer().reset());
    // GPU work is idle here: release the FSR 3 context and conversion images before the
    // frames and device are torn down.
    fsr3_frame_gen.reset();
    // Release NGX while its Vulkan device is still alive. Waiting for the atexit hook would
    // call NGX shutdown after the device has already been destroyed.
    if (Dlss* dlss = Dlss::Get()) {
        dlss->Shutdown();
    }
    if (Xess* xess = Xess::Get()) {
        xess->Shutdown();
    }

    const vk::Device device = instance.GetDevice();
    if (thumbnail.image) {
        vmaDestroyImage(instance.GetAllocator(), thumbnail.image, thumbnail.image_allocation);
    }
    if (thumbnail.buffer) {
        vmaDestroyBuffer(instance.GetAllocator(), thumbnail.buffer, thumbnail.buffer_allocation);
    }
    for (auto& frame : present_frames) {
        for (auto& out : frame.fg_outputs) {
            if (out.view) {
                device.destroyImageView(out.view);
            }
            if (out.image) {
                vmaDestroyImage(instance.GetAllocator(), out.image, out.allocation);
            }
        }
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
    if (overlay_image) {
        device.destroyImageView(overlay_view);
        vmaDestroyImage(instance.GetAllocator(), overlay_image, overlay_allocation);
    }
}

void Presenter::RenderOverlay(vk::CommandBuffer cmdbuf, vk::Extent2D extent) {
    if (!swapchain.GetHDR()) {
        Gow3Overlay::Render(cmdbuf, swapchain.ImageView(), extent);
        return;
    }
    // HDR10: the menu keeps its 8-bit pipeline, drawn into a cleared image of the window's size.
    const vk::Device device = instance.GetDevice();
    if (!overlay_image || overlay_extent != extent) {
        if (overlay_image) {
            // vkDeviceWaitIdle excludes queue submissions; the game scheduler submits on another
            // thread (as in Swapchain::Destroy). The present lock is only taken later, at submit.
            std::scoped_lock submit_lock{Scheduler::submit_mutex};
            Check(device.waitIdle());
            device.destroyImageView(overlay_view);
            vmaDestroyImage(instance.GetAllocator(), overlay_image, overlay_allocation);
        }
        const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = swapchain.GetSurfaceFormat().format,
            .extent = {extent.width, extent.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment |
                     vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
        });
        const VmaAllocationCreateInfo alloc_info = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage image{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &image,
                           &overlay_allocation, nullptr) != VK_SUCCESS) {
            overlay_image = vk::Image{};
            return;
        }
        overlay_image = vk::Image{image};
        overlay_view = Check<"create overlay view">(device.createImageView(vk::ImageViewCreateInfo{
            .image = overlay_image,
            .viewType = vk::ImageViewType::e2D,
            .format = swapchain.GetSurfaceFormat().format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        overlay_extent = extent;
    }
    const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags src,
                             vk::AccessFlags dst) {
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {},
                               vk::ImageMemoryBarrier{
                                   .srcAccessMask = src,
                                   .dstAccessMask = dst,
                                   .oldLayout = from,
                                   .newLayout = to,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = overlay_image,
                                   .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                               });
    };
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
            vk::AccessFlagBits::eTransferWrite);
    cmdbuf.clearColorImage(overlay_image, vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                           vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
    barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
    Gow3Overlay::Render(cmdbuf, overlay_view, extent);
    barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::AccessFlagBits::eColorAttachmentWrite, vk::AccessFlagBits::eShaderRead);
    pp_pass.RenderOverlay(cmdbuf, overlay_view, swapchain.ImageView(), extent, pp_settings);
}

bool Presenter::EnsureFrameGenImage(Frame* frame, u32 index, u32 width, u32 height,
                                    vk::Format format, bool storage) {
    if (index >= frame->fg_outputs.size()) {
        return false;
    }
    auto& out = frame->fg_outputs[index];
    if (out.image && out.width == width && out.height == height && out.format == format &&
        out.storage == storage) {
        return true;
    }
    const vk::Device device = instance.GetDevice();
    if (out.view) {
        device.destroyImageView(out.view);
        out.view = nullptr;
    }
    if (out.image) {
        vmaDestroyImage(instance.GetAllocator(), out.image, out.allocation);
        out.image = nullptr;
        out.allocation = {};
    }
    out.format = {};
    out.width = out.height = 0;
    out.layout = vk::ImageLayout::eUndefined;
    out.storage = false;
    const vk::FormatProperties format_props =
        instance.GetPhysicalDevice().getFormatProperties(format);
    const vk::FormatFeatureFlags required =
        storage ? vk::FormatFeatureFlagBits::eStorageImage
                : vk::FormatFeatureFlagBits::eColorAttachment;
    if (!(format_props.optimalTilingFeatures & required)) {
        static bool logged_storage = false;
        if (!logged_storage) {
            logged_storage = true;
            std::printf("Frame Generation: %s has no %s support\n", vk::to_string(format).c_str(),
                        storage ? "storage-image" : "color-attachment");
        }
        return false;
    }
    const vk::ImageUsageFlags usage =
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc |
        vk::ImageUsageFlagBits::eTransferDst |
        (storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlagBits::eColorAttachment);
    const vk::ImageCreateInfo image_info{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
    };
    const VmaAllocationCreateInfo alloc_info{
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage unsafe_image{};
    const VkImageCreateInfo unsafe_info = static_cast<VkImageCreateInfo>(image_info);
    const VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_info, &alloc_info,
                                           &unsafe_image, &out.allocation, nullptr);
    if (result != VK_SUCCESS) {
        std::printf("Frame Generation: could not allocate the %ux%u output image (%s)\n", width,
                    height, vk::to_string(format).c_str());
        out.allocation = {};
        return false;
    }
    out.image = vk::Image{unsafe_image};
    const vk::ImageViewCreateInfo view_info{
        .image = out.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    const auto [view_result, view] = device.createImageView(view_info);
    if (view_result != vk::Result::eSuccess) {
        vmaDestroyImage(instance.GetAllocator(), out.image, out.allocation);
        out.image = nullptr;
        out.allocation = {};
        std::printf("Frame Generation: could not create the output image view\n");
        return false;
    }
    out.view = view;
    out.format = format;
    out.width = width;
    out.height = height;
    out.storage = storage;
    return true;
}

void Presenter::TrimFrameGenOutputs(Frame* frame, u32 keep) {
    const vk::Device device = instance.GetDevice();
    for (u32 i = keep; i < frame->fg_outputs.size(); ++i) {
        auto& out = frame->fg_outputs[i];
        if (out.view) {
            device.destroyImageView(out.view);
        }
        if (out.image) {
            vmaDestroyImage(instance.GetAllocator(), out.image, out.allocation);
        }
        out = {};
    }
}

void Presenter::DestroyFrameHudless(Frame* frame) {
    const vk::Device device = instance.GetDevice();
    if (frame->hudless_view) {
        device.destroyImageView(frame->hudless_view);
        frame->hudless_view = nullptr;
    }
    if (frame->hudless_image) {
        vmaDestroyImage(instance.GetAllocator(), frame->hudless_image, frame->hudless_allocation);
        frame->hudless_image = nullptr;
        frame->hudless_allocation = {};
    }
    frame->hudless_format = {};
    frame->hudless_width = frame->hudless_height = 0;
    frame->hudless_valid = false;
    if (frame->ui_alpha_view) {
        device.destroyImageView(frame->ui_alpha_view);
        frame->ui_alpha_view = nullptr;
    }
    if (frame->ui_alpha_image) {
        vmaDestroyImage(instance.GetAllocator(), frame->ui_alpha_image,
                        frame->ui_alpha_allocation);
        frame->ui_alpha_image = nullptr;
        frame->ui_alpha_allocation = {};
    }
    frame->ui_alpha_layout = vk::ImageLayout::eUndefined;
    frame->ui_alpha_width = frame->ui_alpha_height = 0;
    frame->ui_alpha_valid = false;
}

void Presenter::PrepareFrameGenHudless(Frame* frame, vk::CommandBuffer cmdbuf,
                                       vk::Extent2D image_size, vk::Format view_format,
                                       const HostPasses::PostProcessingPass::Settings& render_settings,
                                       bool encode_hdr) {
    frame->hudless_valid = false;
    frame->ui_alpha_valid = false;
    if (!Gow3Settings::FrameGenActive() || frame->movie) {
        return;
    }
    TemporalUpscaler::FrameGenInputs inputs;
    if (!rasterizer->GetUpscaler().GetFrameGenInputs(inputs) ||
        !FgHudless::HudlessFresh(inputs.valid, inputs.serial, inputs.hudless_valid,
                                 inputs.hudless_serial) ||
        inputs.serial <= last_frame_gen_serial || !inputs.hudless_image ||
        inputs.hudless_width != image_size.width || inputs.hudless_height != image_size.height ||
        inputs.hudless_format == vk::Format::eUndefined) {
        // A native non-composite frame (no upscale snapshot) lands here too: its FG keeps the
        // legacy full-frame evaluation; a composite frame without a HUDless is skipped.
        return;
    }
    // All UI draws of this frame are recorded. Finish the HDR10 3D-UI scene replay encode and,
    // when post-upscale 3D UI geometry was replayed into the HUDless scene, extend the captured
    // FG depth/motion inputs from the output-size UI depth (scene depth + 3D UI depth) before the
    // presenter consumes them in RecordFrameGen.
    if (!rasterizer->GetUpscaler().FinalizeFrameGen(cmdbuf)) {
        return;
    }
    // DLSS-G User Interface Recomposition takes HUDless and UI coverage alpha at the
    // presentation frame size. The upscaler's UI coverage alpha is rendered at the game's
    // output size, which can differ from the window/swapchain frame when the aspect or window
    // scaling differs (for example a 1920x1080 output in a 2560x1440 borderless frame).
    // Scale that coverage layer to the frame size instead of dropping every generated frame.
    if (inputs.ui_alpha_valid && inputs.ui_alpha_image && inputs.ui_alpha_view &&
        inputs.ui_alpha_format == vk::Format::eR8Unorm && inputs.ui_alpha_width &&
        inputs.ui_alpha_height && inputs.ui_alpha_serial == inputs.serial &&
        (inputs.ui_alpha_width != frame->width || inputs.ui_alpha_height != frame->height)) {
        if (!frame->ui_alpha_image || frame->ui_alpha_width != frame->width ||
            frame->ui_alpha_height != frame->height) {
            if (frame->ui_alpha_view) {
                instance.GetDevice().destroyImageView(frame->ui_alpha_view);
                frame->ui_alpha_view = nullptr;
            }
            if (frame->ui_alpha_image) {
                vmaDestroyImage(instance.GetAllocator(), frame->ui_alpha_image,
                                frame->ui_alpha_allocation);
                frame->ui_alpha_image = nullptr;
                frame->ui_alpha_allocation = {};
            }
            const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = vk::Format::eR8Unorm,
                .extent = {frame->width, frame->height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                         vk::ImageUsageFlagBits::eTransferSrc,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            const VmaAllocationCreateInfo alloc_info{};
            VkImage unsafe_image{};
            if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &unsafe_image,
                               &frame->ui_alpha_allocation, nullptr) != VK_SUCCESS) {
                static bool logged_alpha = false;
                if (!logged_alpha) {
                    logged_alpha = true;
                    std::printf("Frame Generation: could not allocate the %ux%u UI coverage "
                                "image; DLSS UIR treats it as unavailable\n", frame->width,
                                frame->height);
                    std::fflush(stdout);
                }
                frame->ui_alpha_allocation = {};
                return;
            }
            frame->ui_alpha_image = vk::Image{unsafe_image};
            SetObjectName(instance.GetDevice(), frame->ui_alpha_image,
                          "Frame UI coverage image #{}", frame->id);
            auto [result, view] = instance.GetDevice().createImageView({
                .image = frame->ui_alpha_image,
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eR8Unorm,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            });
            if (result != vk::Result::eSuccess) {
                vmaDestroyImage(instance.GetAllocator(), frame->ui_alpha_image,
                                frame->ui_alpha_allocation);
                frame->ui_alpha_image = nullptr;
                frame->ui_alpha_allocation = {};
                return;
            }
            frame->ui_alpha_view = view;
            frame->ui_alpha_width = frame->width;
            frame->ui_alpha_height = frame->height;
            frame->ui_alpha_layout = vk::ImageLayout::eUndefined;
        }
        const std::array copy_before{
            vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eShaderWrite |
                                 vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = inputs.ui_alpha_image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            },
            vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = frame->ui_alpha_layout,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = frame->ui_alpha_image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            },
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(copy_before.size()),
                                 .pImageMemoryBarriers = copy_before.data()});
        vk::ImageBlit blit{};
        blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        blit.srcOffsets[0] = vk::Offset3D{0, 0, 0};
        blit.srcOffsets[1] = vk::Offset3D{int32_t(inputs.ui_alpha_width),
                                          int32_t(inputs.ui_alpha_height), 1};
        blit.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        blit.dstOffsets[0] = vk::Offset3D{0, 0, 0};
        blit.dstOffsets[1] = vk::Offset3D{int32_t(frame->width), int32_t(frame->height), 1};
        cmdbuf.blitImage(inputs.ui_alpha_image, vk::ImageLayout::eTransferSrcOptimal,
                         frame->ui_alpha_image, vk::ImageLayout::eTransferDstOptimal, blit,
                         vk::Filter::eLinear);
        const std::array copy_after{
            vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eShaderWrite |
                                 vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = inputs.ui_alpha_image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            },
            vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = frame->ui_alpha_image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            },
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(copy_after.size()),
                                 .pImageMemoryBarriers = copy_after.data()});
        frame->ui_alpha_layout = vk::ImageLayout::eGeneral;
        frame->ui_alpha_valid = true;
    }
    // The HUDless result uses the same swapchain format and size as frame->image so it is the
    // provider's display-domain HUDless backbuffer.
    const vk::Format format = swapchain.GetImageFormatFor(frame->is_hdr);
    if (!frame->hudless_image || frame->hudless_format != format ||
        frame->hudless_width != frame->width || frame->hudless_height != frame->height) {
        DestroyFrameHudless(frame);
        const vk::Device device = instance.GetDevice();
        const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .flags = vk::ImageCreateFlagBits::eMutableFormat,
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {frame->width, frame->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment |
                     vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc |
                     vk::ImageUsageFlagBits::eSampled,
        });
        const VmaAllocationCreateInfo alloc_info{
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        VkImage unsafe_image{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &unsafe_image,
                           &frame->hudless_allocation, nullptr) != VK_SUCCESS) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::printf("Frame Generation: could not allocate the %ux%u HUDless image (%s); "
                            "composite frames without it are not generated\n",
                            frame->width, frame->height, vk::to_string(format).c_str());
                std::fflush(stdout);
            }
            frame->hudless_allocation = {};
            return;
        }
        frame->hudless_image = vk::Image{unsafe_image};
        SetObjectName(device, frame->hudless_image, "Frame HUDless image #{}", frame->id);
        auto [view_result, view] = device.createImageView({
            .image = frame->hudless_image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        if (view_result != vk::Result::eSuccess) {
            vmaDestroyImage(instance.GetAllocator(), frame->hudless_image,
                            frame->hudless_allocation);
            frame->hudless_image = nullptr;
            frame->hudless_allocation = {};
            return;
        }
        frame->hudless_view = view;
        frame->hudless_format = format;
        frame->hudless_width = frame->width;
        frame->hudless_height = frame->height;
    }

    // Read the upscaler's clean snapshot through the same view format the final frame's source
    // uses (sRGB view decode / stored HDR10 values identical to the final pass). The snapshot is
    // the RGBA16F stored image of the HDR10 chain, otherwise the 8-bit UNorm/BGRA8 copy of
    // ui_image; both accept that view format.
    const vk::Format source_format =
        inputs.hudless_stored_float ? vk::Format::eR16G16B16A16Sfloat : view_format;
    const vk::Device device = instance.GetDevice();
    auto [source_result, source_view] = device.createImageView({
        .image = inputs.hudless_image,
        .viewType = vk::ImageViewType::e2D,
        .format = source_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    });
    if (source_result != vk::Result::eSuccess) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::printf("Frame Generation: no %s view over the HUDless snapshot (%s); composite "
                        "frames without a HUDless are not generated\n",
                        vk::to_string(source_format).c_str(),
                        vk::to_string(inputs.hudless_format).c_str());
            std::fflush(stdout);
        }
        return;
    }
    draw_scheduler.DeferOperation([device, source_view] { device.destroyImageView(source_view); });
    // The upscaler keeps its snapshot in General layout; the FSR pass / presentation pass sample
    // it as a shader-read image.
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                         vk::AccessFlagBits2::eColorAttachmentWrite |
                         vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = inputs.hudless_image,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});

    // Same FSR 1 (EASU) / RCAS settings and frame colour domain as the final frame. The FSR pass
    // ring holds 2 x swapchain images so the second Render per frame never reuses a slot that a
    // queued presentation frame still shows.
    vk::ImageView hudless_view = fsr_pass.Render(cmdbuf, source_view, image_size,
                                                 {frame->width, frame->height}, fsr_settings,
                                                 frame->is_hdr && !encode_hdr);
    // Presentation post pass in the final frame's exact settings (SDR gamma or HDR10 PQ/encode
    // with the resolved white levels); movie inverse tone mapping never applies to the scene.
    Frame hudless_frame{};
    hudless_frame.image = frame->hudless_image;
    hudless_frame.image_view = frame->hudless_view;
    hudless_frame.width = frame->width;
    hudless_frame.height = frame->height;
    hudless_frame.is_hdr = frame->is_hdr;
    auto hudless_pp = render_settings;
    hudless_pp.movie = 0u;
    pp_pass.Render(cmdbuf, hudless_view, image_size, hudless_frame, hudless_pp);
    frame->hudless_valid = true;
}

void Presenter::RecordFrameGen(Frame* frame, vk::CommandBuffer cmdbuf) {
    frame->fg_count = 0;
    ++frame_gen_frame_id;
    // Consume the upscaler's capture for this presentation frame up front. Early returns below
    // (movies, a disabled/unavailable provider, missing inputs) must not leave a previous
    // frame's snapshot behind for a later frame that did not upscale at all.
    TemporalUpscaler::FrameGenInputs inputs;
    const bool inputs_allowed = rasterizer->GetUpscaler().GetFrameGenInputs(inputs);
    const bool fresh = inputs_allowed && inputs.valid && inputs.render_width &&
                       inputs.render_height && inputs.serial > last_frame_gen_serial;
    if (fresh) {
        last_frame_gen_serial = inputs.serial;
    }
    // This presentation frame carries a post-processed HUDless snapshot for the same upscale
    // serial as the depth/motion inputs, or it does not (native non-composite path, snapshot
    // failure, movie frame).
    const bool hudless_ok =
        fresh && frame->hudless_valid && frame->hudless_image &&
        FgHudless::HudlessFresh(inputs.valid, inputs.serial, inputs.hudless_valid,
                                inputs.hudless_serial);
    auto& settings = Gow3Settings::Get();
    const int provider = Gow3Settings::ActiveFrameGenProvider();
    auto set_frame_gen_status = [&settings](int status, int generated = 0) {
        settings.frame_gen_status = status;
        settings.frame_gen_generated = generated;
    };
    if (provider != Gow3Settings::FrameGenDlss &&
        last_frame_gen_provider == Gow3Settings::FrameGenDlss) {
        // DLSS Frame Generation is no longer active: release its feature only after the GPU is
        // done with the frames that used it.
        if (Dlss* old_dlss = Dlss::Get()) {
            draw_scheduler.WaitSubmitted();
            old_dlss->ReleaseFrameGen();
        }
    }
    const bool fsr_provider = provider == Gow3Settings::FrameGenFsr3 ||
                              provider == Gow3Settings::FrameGenFsr4;
    const bool last_fsr_provider = last_frame_gen_provider == Gow3Settings::FrameGenFsr3 ||
                                   last_frame_gen_provider == Gow3Settings::FrameGenFsr4;
    if (!fsr_provider && last_fsr_provider && fsr3_frame_gen) {
        // Same for the FSR context and its persistent conversion images.
        fsr3_frame_gen->Release();
    }
    if (provider != last_frame_gen_provider) {
        frame_gen_reset = true;
        last_frame_gen_provider = provider;
    }
    if (frame->movie) {
        // Prerecorded movie frames have no scene depth/motion for generated frames.
        frame_gen_reset = true;
        set_frame_gen_status(Gow3Settings::FrameGenRuntimeWaiting);
        return;
    }
    if (provider < 0) {
        frame_gen_reset = true;
        TrimFrameGenOutputs(frame, 0);
        DestroyFrameHudless(frame);
        if (settings.frame_gen_status.load() < Gow3Settings::FrameGenRuntimeNoHudless) {
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeOff);
        } else {
            settings.frame_gen_generated = 0;
        }
        return;
    }
    Dlss* dlss = nullptr;
    if (provider == Gow3Settings::FrameGenDlss) {
        dlss = Dlss::Get();
        if (!dlss || !dlss->FrameGenAvailable()) {
            frame_gen_reset = true;
            TrimFrameGenOutputs(frame, 0);
            return;
        }
    } else if (!fsr3_frame_gen) {
        frame_gen_reset = true;
        TrimFrameGenOutputs(frame, 0);
        return;
    }
    if (!fresh) {
        // The upscaler did not capture inputs for this presentation frame (menus, loading,
        // movies, or a disabled/unsupported path). Never evaluate from a stale snapshot.
        frame_gen_reset = true;
        set_frame_gen_status(Gow3Settings::FrameGenRuntimeWaiting);
        return;
    }
    // gow3 Frame Generation policy: post-upscale UI (HUD, menus, 3D UI geometry) never pauses FG.
    // Only movies suppress it (handled above). The composite chain requires the clean HUDless
    // snapshot; without one the frame keeps real frames only instead of smearing UI.
    if (FgHudless::SkipForMissingHudless(inputs.composite, hudless_ok)) {
        static bool noted_hudless = false;
        if (!noted_hudless) {
            noted_hudless = true;
            std::printf("Frame Generation: composite frame without a HUDless snapshot; generated "
                        "frames skipped for it\n");
            std::fflush(stdout);
        }
        frame_gen_reset = true;
        set_frame_gen_status(Gow3Settings::FrameGenRuntimeNoHudless);
        return;
    }
    // The frame image was created with the format of frame->is_hdr (RecreateFrame, under
    // hdr_mutex). Do not re-read the live swapchain HDR state here: a concurrent HDR toggle
    // would pair this frame's colour image with the other mode's format.
    const vk::Format format = swapchain.GetImageFormatFor(frame->is_hdr);
    const bool reset = frame_gen_reset.load() || inputs.reset;

    if (provider == Gow3Settings::FrameGenFsr3 ||
        provider == Gow3Settings::FrameGenFsr4) {
        TrimFrameGenOutputs(frame, 1);
        static std::chrono::steady_clock::time_point last_fsr3_frame{};
        static bool have_last_fsr3_frame = false;
        const auto now = std::chrono::steady_clock::now();
        float frame_ms = 16.6667f;
        if (have_last_fsr3_frame) {
            const auto delta = now - last_fsr3_frame;
            if (delta > std::chrono::microseconds(100) &&
                delta < std::chrono::milliseconds(200)) {
                frame_ms = std::chrono::duration<float, std::milli>(delta).count();
            }
        }
        last_fsr3_frame = now;
        have_last_fsr3_frame = true;
        if (!EnsureFrameGenImage(frame, 0, frame->width, frame->height, format, false)) {
            frame_gen_reset = true;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeCreateFailed);
            return;
        }
        auto& out = frame->fg_outputs[0];
        Fsr3FrameGen::Inputs fsr_inputs;
        fsr_inputs.color_image = frame->image;
        fsr_inputs.color_view = frame->image_view;
        fsr_inputs.color_format = format;
        fsr_inputs.width = frame->width;
        fsr_inputs.height = frame->height;
        fsr_inputs.depth_image = inputs.depth_image;
        fsr_inputs.depth_view = inputs.depth_view;
        fsr_inputs.depth_format = inputs.depth_format;
        fsr_inputs.motion_image = inputs.motion_image;
        fsr_inputs.motion_view = inputs.motion_view;
        fsr_inputs.render_width = inputs.render_width;
        fsr_inputs.render_height = inputs.render_height;
        fsr_inputs.camera = inputs.camera;
        fsr_inputs.hdr = frame->is_hdr;
        fsr_inputs.frame_ms = frame_ms;
        fsr_inputs.max_luminance =
            frame->is_hdr ? float(std::max(1, settings.hdr_peak_nits.load())) : 1.0f;
        // FSR 3.1.6 hudless mode: the provider computes optical flow on the HUDless colour and
        // takes UI from final-vs-HUDless itself (static-content preservation). Native
        // non-composite frames have no HUDless and keep the legacy full-frame input.
        if (FgHudless::FsrHudlessEligible(Gow3Settings::FrameGenActive(), hudless_ok, false) &&
            Fsr3HudlessRequested()) {
            fsr_inputs.hudless_image = frame->hudless_image;
            fsr_inputs.hudless_view = frame->hudless_view;
            fsr_inputs.hudless_format = frame->hudless_format;
        }
        // Retire this frame's bridge imports the next time the presentation frame is reused.
        frame->fg_fsr3_id = frame_gen_frame_id;
        const auto result = fsr3_frame_gen->Record(cmdbuf, fsr_inputs, out.image, out.view,
                                                   format, out.layout, frame_gen_frame_id, reset);
        switch (result) {
        case Fsr3FrameGen::Result::Failed: {
            static u32 reported = 0;
            if (reported++ < 3) {
                std::printf("Frame Generation: FSR %s\n", fsr3_frame_gen->LastError().c_str());
                std::fflush(stdout);
            }
            if (!fsr3_frame_gen->HasContext()) {
                // Missing device capability/context: expose the problem instead of retrying.
                if (provider == Gow3Settings::FrameGenFsr4) {
                    Gow3Settings::ConfigureFsr4FrameGenSupport(
                        false, fsr3_frame_gen->LastError().c_str());
                } else {
                    Gow3Settings::ConfigureFsr3FrameGenSupport(
                        false, fsr3_frame_gen->LastError().c_str());
                }
            }
            frame_gen_reset = true;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeProviderFailed);
            return;
        }
        case Fsr3FrameGen::Result::ResetDispatched:
            frame->fg_count = 0;
            frame_gen_reset = false;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeWaiting);
            return;
        case Fsr3FrameGen::Result::Generated:
            frame->fg_count = 1;
            frame_gen_reset = false;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeActive, 1);
            if (static bool noted = false; !noted) {
                noted = true;
                std::printf("Frame Generation: AMD FSR %s generates %ux%u from %ux%u, 2x total "
                            "(%s, %s)\n",
                            provider == Gow3Settings::FrameGenFsr4 ? "4.0.2" : "3.1.6",
                            frame->width, frame->height, inputs.render_width, inputs.render_height,
                            vk::to_string(format).c_str(), frame->is_hdr ? "HDR10 PQ" : "SDR");
                std::fflush(stdout);
            }
            return;
        }
        return;
    }

    const u32 requested_multiplier = u32(std::clamp(settings.frame_gen_multiplier.load(), 2, 8));
    // Pass the requested multiplier through (1..7 generated frames): Multi Frame Generation
    // may be enabled on older GPUs by mods even when stock NGX reports a lower limit.
    const u32 generated = requested_multiplier - 1;
    TrimFrameGenOutputs(frame, generated);
    // DLSS-G User Interface Recomposition (HUDless + UI coverage alpha). Enabled only with both
    // inputs present for this frame; the wrapper falls back to the standard creation if the
    // installed runtime/driver rejects the UIR parameter. Native non-composite frames keep the
    // legacy full-frame evaluation.
    const bool direct_alpha =
        inputs.ui_alpha_valid && inputs.ui_alpha_view && inputs.ui_alpha_image &&
        inputs.ui_alpha_serial == inputs.serial && inputs.ui_alpha_format == vk::Format::eR8Unorm &&
        inputs.ui_alpha_width == frame->width && inputs.ui_alpha_height == frame->height;
    const bool scaled_alpha =
        frame->ui_alpha_valid && frame->ui_alpha_view && frame->ui_alpha_image &&
        frame->ui_alpha_width == frame->width && frame->ui_alpha_height == frame->height;
    const bool uir_inputs = hudless_ok && (direct_alpha || scaled_alpha);
    const bool dlss_uir =
        DlssUirRequested() &&
        FgHudless::UiRecompositionEligible(Gow3Settings::FrameGenActive(), true, inputs.composite,
                                           hudless_ok, uir_inputs, false);
    if (DlssUirRequested() && inputs.composite && !dlss_uir) {
        static bool noted_alpha = false;
        if (!noted_alpha) {
            noted_alpha = true;
            std::printf("Frame Generation: DLSS UIR needs the HUDless snapshot and the UI "
                        "coverage-alpha layer; generated frames skipped until they are "
                        "available\n");
            std::fflush(stdout);
        }
        frame_gen_reset = true;
        if (!hudless_ok) {
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeNoHudless);
        } else if (!direct_alpha && !scaled_alpha) {
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeNoUiAlpha);
        } else {
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeNoUiAlpha);
        }
        return;
    }
    const Dlss::FrameGenDesc desc{frame->width, frame->height, inputs.render_width,
                                  inputs.render_height, format, generated, dlss_uir};
    if (!dlss->HasFrameGen(desc)) {
        draw_scheduler.WaitSubmitted();
        dlss->ReleaseFrameGen();
        if (!dlss->CreateFrameGen(cmdbuf, desc)) {
            std::printf("Frame Generation: DLSS feature creation failed (format %s)\n",
                        vk::to_string(format).c_str());
            Gow3Settings::Get().frame_gen = Gow3Settings::FrameGenOff;
            frame_gen_reset = true;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeCreateFailed);
            return;
        }
        frame_gen_reset = true;
    }
    const auto barrier = [&](vk::Image image, vk::ImageAspectFlags aspect, vk::ImageLayout old_layout,
                             vk::ImageLayout new_layout, vk::PipelineStageFlags2 src_stage,
                             vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                             vk::AccessFlags2 dst_access) {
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
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const auto write = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eShaderWrite;
    barrier(frame->image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all,
            vk::AccessFlagBits2::eColorAttachmentWrite | write, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    barrier(inputs.depth_image, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all, write, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    barrier(inputs.motion_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eGeneral, all, write, compute | all,
            vk::AccessFlagBits2::eShaderRead);
    if (dlss_uir) {
        barrier(frame->hudless_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eColorAttachmentWrite | write,
                compute | all, vk::AccessFlagBits2::eShaderRead);
        const vk::Image alpha_image = scaled_alpha ? frame->ui_alpha_image : inputs.ui_alpha_image;
        const vk::AccessFlags2 alpha_write = scaled_alpha ? vk::AccessFlagBits2::eTransferWrite
                                                           : (vk::AccessFlagBits2::eColorAttachmentWrite |
                                                              write);
        barrier(alpha_image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eGeneral, all, alpha_write,
                compute | all, vk::AccessFlagBits2::eShaderRead);
    }

    static bool noted = false;
    static u32 eval_failures = 0;
    u32 ready = 0;
    for (u32 i = 0; i < generated; ++i) {
        if (!EnsureFrameGenImage(frame, i, frame->width, frame->height, format, true)) {
            frame_gen_reset = true;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeCreateFailed);
            break;
        }
        auto& out = frame->fg_outputs[i];
        barrier(out.image, vk::ImageAspectFlagBits::eColor, out.layout,
                vk::ImageLayout::eGeneral, all,
                out.layout == vk::ImageLayout::eUndefined
                    ? vk::AccessFlagBits2::eNone
                    : vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransferRead |
                          vk::AccessFlagBits2::eShaderWrite,
                compute | all, write);
        out.layout = vk::ImageLayout::eGeneral;
        Dlss::FrameGenFrame frame_gen{};
        frame_gen.color = {frame->image, frame->image_view, format,
                           vk::ImageAspectFlagBits::eColor, frame->width, frame->height};
        frame_gen.depth = {inputs.depth_image, inputs.depth_view, inputs.depth_format,
                           vk::ImageAspectFlagBits::eDepth, inputs.render_width,
                           inputs.render_height};
        frame_gen.motion = {inputs.motion_image, inputs.motion_view, vk::Format::eR16G16Sfloat,
                            vk::ImageAspectFlagBits::eColor, inputs.render_width,
                            inputs.render_height};
        frame_gen.output = {out.image, out.view, format, vk::ImageAspectFlagBits::eColor,
                            frame->width, frame->height};
        if (dlss_uir) {
            frame_gen.hudless = {frame->hudless_image, frame->hudless_view, format,
                                 vk::ImageAspectFlagBits::eColor, frame->width, frame->height};
            if (scaled_alpha) {
                frame_gen.ui_alpha = {frame->ui_alpha_image, frame->ui_alpha_view,
                                      vk::Format::eR8Unorm, vk::ImageAspectFlagBits::eColor,
                                      frame->ui_alpha_width, frame->ui_alpha_height};
            } else {
                frame_gen.ui_alpha = {inputs.ui_alpha_image, inputs.ui_alpha_view,
                                      inputs.ui_alpha_format, vk::ImageAspectFlagBits::eColor,
                                      inputs.ui_alpha_width, inputs.ui_alpha_height};
            }
        }
        frame_gen.camera = inputs.camera;
        frame_gen.camera.hdr = frame->is_hdr;
        frame_gen.camera.valid = true;
        frame_gen.reset = reset && i == 0; // MultiFrameIndex 1 is the reset frame
        frame_gen.frame_count = generated;
        frame_gen.frame_index = i + 1;
        frame_gen.not_rendering_game_frames = false;
        frame_gen.backbuffer_frame_id = frame_gen_frame_id;
        if (!dlss->EvaluateFrameGen(cmdbuf, frame_gen)) {
            if (eval_failures++ < 3) {
                std::printf("Frame Generation: DLSS evaluation failed (%ux%u from %ux%u, frame %u/%u)\n",
                            frame->width, frame->height, inputs.render_width, inputs.render_height,
                            i + 1, generated);
            }
            frame_gen_reset = true;
            set_frame_gen_status(Gow3Settings::FrameGenRuntimeEvalFailed, int(ready));
            break;
        }
        barrier(out.image, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                vk::ImageLayout::eTransferSrcOptimal, all, write,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        out.layout = vk::ImageLayout::eTransferSrcOptimal;
        ++ready;
    }
    frame->fg_count = ready;
    if (ready == generated) {
        frame_gen_reset = false;
        set_frame_gen_status(Gow3Settings::FrameGenRuntimeActive, int(ready));
        if (!noted) {
            noted = true;
            std::printf("Frame Generation: DLSS generates %ux%u frames from %ux%u, %ux total (%s, %s)\n",
                        frame->width, frame->height, inputs.render_width, inputs.render_height,
                        generated + 1, vk::to_string(format).c_str(),
                        dlss_uir ? "UI recomposition" : "standard");
            std::fflush(stdout);
        }
    }
}

bool Presenter::PresentFrameGen(Frame* frame, u32 index) {
    if (index >= frame->fg_count || index >= frame->fg_outputs.size()) {
        return false;
    }
    auto& out = frame->fg_outputs[index];
    if (!out.image) {
        return false;
    }
    const auto& settings = Gow3Settings::Get();
    if (settings.frame_gen.load() == Gow3Settings::FrameGenOff ||
        Gow3Settings::ActiveFrameGenProvider() < 0) {
        return false;
    }
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        return false;
    }
    if (!swapchain.AcquireNextImage()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        if (!swapchain.AcquireNextImage()) {
            return false;
        }
    }
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::Extent2D extent = swapchain.GetExtent();
    const vk::ImageSubresourceRange color_range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    const std::array pre_barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = color_range,
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                           vk::PipelineStageFlagBits::eTransfer,
                           vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);
    const vk::ImageBlit blit =
        MakeImageBlitFit(frame->width, frame->height, extent.width, extent.height);
    const bool covers_all = blit.dstOffsets[0].x == 0 && blit.dstOffsets[0].y == 0 &&
                            u32(blit.dstOffsets[1].x) == extent.width &&
                            u32(blit.dstOffsets[1].y) == extent.height;
    static const bool skip_clear = [] {
        const char* env = std::getenv("GOW3_PRESENT_SKIP_CLEAR");
        return env && env[0] == '1';
    }();
    if (!skip_clear || !covers_all) {
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black,
                               color_range);
        const vk::MemoryBarrier clear_done{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
    }
    cmdbuf.blitImage(out.image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                     vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
    const bool overlay = Gow3Overlay::Visible();
    const std::array post_barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                           vk::AccessFlagBits::eColorAttachmentWrite
                                     : vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                                 : swapchain.FinalLayout(),
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = color_range,
        },
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                             vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eMemoryWrite,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = out.image,
            .subresourceRange = color_range,
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                           vk::PipelineStageFlagBits::eAllCommands,
                           vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
    out.layout = vk::ImageLayout::eGeneral;
    if (overlay) {
        RenderOverlay(cmdbuf, extent);
        const vk::ImageMemoryBarrier to_present{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = swapchain.FinalLayout(),
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = color_range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eBottomOfPipe,
                               vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
    }
    SubmitInfo info{};
    if (!swapchain.IsHeadless()) {
        info.AddWait(swapchain.GetImageAcquiredSemaphore());
    }
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    if (!swapchain.IsHeadless()) {
        info.AddSignal(swapchain.GetPresentReadySemaphore());
    }
    scheduler.Flush(info);
    if (swapchain.IsHeadless()) {
        scheduler.Finish();
    }
    bool presented;
    {
        std::scoped_lock present_lock{PresentLock(instance)};
        // Generated frames are extra output, not a new input frame: no Anti-Lag PRESENT stage.
        // Reflex attributes them to the real frame with OUT_OF_BAND_PRESENT markers.
        presented = swapchain.Present(false, true);
    }
    if (presented) {
        Gow3PerfStats::RecordPresentedFrame(true);
    }
    static bool noted_present = false;
    if (presented && !noted_present) {
        noted_present = true;
        std::printf("Frame Generation: presenting generated frames\n");
        std::fflush(stdout);
    }
    if (!presented && window.GetWidth() != 0 && window.GetHeight() != 0) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
    return presented;
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    std::scoped_lock lock{vo_buffers_mutex};
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    DestroyFrameHudless(frame);
    for (auto& out : frame->fg_outputs) {
        if (out.view) {
            device.destroyImageView(out.view);
        }
        if (out.image) {
            vmaDestroyImage(instance.GetAllocator(), out.image, out.allocation);
        }
        out = {};
    }
    frame->fg_count = 0;
    frame_gen_reset = true;
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }

    // gow3: HDR10 frames keep the 10-bit format up to the swapchain (an 8-bit frame would band).
    const vk::Format format = swapchain.GetImageFormat();
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &frame->allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->width = width;
    frame->height = height;

    frame->is_hdr = swapchain.GetHDR();
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;

    while (true) {
        vk::Result result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                               std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            DumpGpuCheckpoints(instance);
            DumpDeviceFault(instance);
            ReportGraphicsFailure("Vulkan device lost waiting for a presented frame");
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

// gow3: raw copy of an image for GOW3_FRAME_DUMP_TRIGGER, written once the GPU is done.
static void DumpRaw(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 w, u32 h, const char* name,
                    int index, u32 pixel_bytes = 4,
                    vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor,
                    u32 block_width = 1, u32 block_height = 1, u32 layer = 0) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize((w + block_width - 1) / block_width) *
                                               ((h + block_height - 1) / block_height) * pixel_bytes,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        return;
    }
    cmdbuf.copyImageToBuffer(image, layout, buffer,
                             vk::BufferImageCopy{.imageSubresource = {aspect, 0, layer, 1},
                                                 .imageExtent = {w, h, 1}});
    const char* dir = std::getenv("GOW3_DUMP_DIR");
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%s_%03d_%ux%u.raw", dir && *dir ? dir : "out/dump", name,
                  index, w, h);
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      size = buffer_ci.size, file = std::string{path}] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        if (FILE* f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(info.pMappedData, 1, size, f);
            std::fclose(f);
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    // gow3: GOW3_FRAME_DUMP_TRIGGER=<file>: when the file exists it is removed and this frame's
    // guest display buffer and presented image are written to GOW3_DUMP_DIR (default out/dump)
    // as raw 32-bit pixels (menus and movies included; the upscaler dumps scene frames only).
    static const char* frame_dump_trigger = std::getenv("GOW3_FRAME_DUMP_TRIGGER");
    static int frame_dump_index = 0;
    // gow3 20 Oct 2026 (idle CPU): the file is looked for at most every 250 ms. A remove() per
    // frame (a failed file open in the kernel) was 0.6% of the GPU thread with diagnostics on.
    static auto next_dump_check = std::chrono::steady_clock::time_point{};
    bool frame_dump = false;
    if (frame_dump_trigger) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_dump_check) {
            next_dump_check = now + std::chrono::milliseconds(250);
            frame_dump = std::remove(frame_dump_trigger) == 0;
        }
    }
    // gow3: scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    const bool upscaled = rasterizer->GetUpscaler().DisplayOverride(cpu_address, display);
    VideoCore::ImageId image_id{};
    if (!upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    Frame* frame = GetRenderFrame();
    // Shared per-frame movie flag (Gow3Movie display-buffer classification + decode activity):
    // the optional movie-only FSR1 pass before pp_pass and Movie AutoHDR in the HDR10 post pass
    // both read this one flag.
    frame->movie = Gow3Movie::MovieFramePresented(cpu_address);
    // The presentation frame image and the post-process mode must belong to the same HDR
    // output mode: SetHDR (present thread) changes both under hdr_mutex. A frame prepared for
    // the other mode is dropped by Present if the swapchain changes again before it is shown.
    HostPasses::PostProcessingPass::Settings pp_settings_snapshot{};
    {
        std::scoped_lock lock{hdr_mutex};
        if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
            frame->is_hdr != swapchain.GetHDR()) {
            RecreateFrame(frame, expected_frame_width, expected_frame_height);
        }
        pp_settings_snapshot = pp_settings;
    }
    auto pp = pp_settings_snapshot;

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange{frame_subresources},
    };

    draw_scheduler.EndRendering();
    const auto cmdbuf = draw_scheduler.CommandBuffer();
    // Optional one-shot request: guest address and exact guest size per line, or
    // "size <width> <height>" for every cached image of that size, "max <width> <height>" for every
    // one up to that size, "range <lo> <hi>" (hex) for every one in those guest addresses (up to 256
    // in all).
    // Dump intermediate targets to locate where geometry/lighting disappears.
    if (frame_dump) {
        const char* dir = std::getenv("GOW3_DUMP_DIR");
        const auto request = std::filesystem::path(dir ? dir : "out/dump") / "guest-images.trigger";
        if (FILE* f = std::fopen(request.string().c_str(), "r")) {
            std::vector<std::pair<unsigned long long, unsigned long long>> requests;
            char line[256];
            constexpr size_t MaxRequests = 256;
            while (requests.size() < MaxRequests && std::fgets(line, sizeof(line), f)) {
                unsigned long long a, b;
                unsigned w, h;
                std::vector<std::pair<VAddr, u32>> images;
                if (std::sscanf(line, "size %u %u", &w, &h) == 2) {
                    images = texture_cache.DebugImagesOfSize(w, h);
                } else if (std::sscanf(line, "max %u %u", &w, &h) == 2) {
                    images = texture_cache.DebugImagesWhere(16, w, 16, h, 0, ~VAddr{0});
                } else if (std::sscanf(line, "range %llx %llx", &a, &b) == 2) {
                    images = texture_cache.DebugImagesWhere(1, ~0u, 1, ~0u, a, b);
                } else if (std::sscanf(line, "%llx %llx", &a, &b) == 2) {
                    requests.emplace_back(a, b);
                }
                for (const auto& [image_address, image_size] : images) {
                    if (requests.size() < MaxRequests) requests.emplace_back(image_address, image_size);
                }
            }
            for (const auto& [address, size] : requests) {
                const auto id = texture_cache.FindImageFromRange(address, size, false);
                if (!id) continue;
                auto& image = texture_cache.GetImage(id);
                const auto format = image.info.pixel_format;
                const bool depth16 = format == vk::Format::eD16Unorm;
                const bool depth = format == vk::Format::eD32SfloatS8Uint || format == vk::Format::eD32Sfloat ||
                                   depth16;
                const bool bc1 = format == vk::Format::eBc1RgbaUnormBlock ||
                                 format == vk::Format::eBc1RgbaSrgbBlock;
                const bool bc5 = format == vk::Format::eBc5UnormBlock ||
                                 format == vk::Format::eBc5SnormBlock;
                const bool bc16 = bc5 || format == vk::Format::eBc3UnormBlock ||
                                  format == vk::Format::eBc3SrgbBlock ||
                                  format == vk::Format::eBc2UnormBlock ||
                                  format == vk::Format::eBc2SrgbBlock ||
                                  format == vk::Format::eBc7UnormBlock ||
                                  format == vk::Format::eBc7SrgbBlock;
                bool compressed = bc1 || bc16;
                u32 bytes = format == vk::Format::eR8Unorm ? 1
                            : format == vk::Format::eR8G8Unorm || depth16 ? 2
                            : bc16 ? 16 : (bc1 || format == vk::Format::eR16G16B16A16Sfloat ? 8 : 4);
                if (image.info.num_samples != 1) continue;
                if (!depth && !compressed && image.info.num_bits != bytes * 8) {
                    // Any other format: its texel (or 4x4 block) size.
                    compressed = image.info.props.is_block;
                    bytes = image.info.num_bits / 8;
                    if (bytes == 0) continue;
                }
                runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
                runtime.FlushBarriers();
                const auto name = std::format("guest_{:x}_{}", address, vk::to_string(format));
                DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                        image.info.size.width, image.info.size.height, name.c_str(), frame_dump_index,
                        bytes, depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                        compressed ? 4 : 1, compressed ? 4 : 1);
                // Array images (shadow cascades): every further layer as <name>_L<n>.
                for (u32 layer = 1; layer < std::min<u32>(image.info.resources.layers, 8); ++layer) {
                    const auto layer_name = std::format("{}_L{}", name, layer);
                    DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(),
                            vk::ImageLayout::eTransferSrcOptimal, image.info.size.width,
                            image.info.size.height, layer_name.c_str(), frame_dump_index, bytes,
                            depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                            compressed ? 4 : 1, compressed ? 4 : 1, layer);
                }
                // Keep enough layout/state evidence to compare the cached image with a
                // separate read-only guest-memory snapshot. Do not refresh the image here:
                // that would hide the stale-cache condition this capture is investigating.
                const auto metadata_path = std::filesystem::path(dir ? dir : "out/dump") /
                    std::format("{}_{:03}.txt", name, frame_dump_index);
                if (FILE* metadata = std::fopen(metadata_path.string().c_str(), "w")) {
                    std::fprintf(metadata,
                        "address=%llx guest_size=%x flags=%x pitch=%u tile_mode=%u "
                        "array_mode=%u bank_swizzle=%u width=%u height=%u bits=%u\n",
                        static_cast<unsigned long long>(image.info.guest_address), image.info.guest_size,
                        static_cast<unsigned>(image.flags), image.info.pitch,
                        static_cast<unsigned>(image.info.tile_mode), static_cast<unsigned>(image.info.array_mode),
                        image.info.bank_swizzle, image.info.size.width, image.info.size.height, image.info.num_bits);
                    for (u32 mip = 0; mip < image.info.resources.levels; ++mip) {
                        const auto& layout = image.info.mips_layout[mip];
                        std::fprintf(metadata, "mip=%u offset=%x size=%x pitch=%u height=%u\n",
                                     mip, layout.offset, layout.size, layout.pitch, layout.height);
                    }
                    std::fclose(metadata);
                }
                if (format == vk::Format::eD32SfloatS8Uint) {
                    const auto stencil_name = name + "_stencil";
                    DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                            image.info.size.width, image.info.size.height, stencil_name.c_str(), frame_dump_index,
                            1, vk::ImageAspectFlagBits::eStencil);
                }
            }
            std::fclose(f);
            std::filesystem::remove(request);
        }
    }
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = vk::ComponentSwizzle::eOne;

    vk::ImageView image_view{};
    vk::Extent2D image_size{};
    vk::Image source_image{};
    vk::Format source_format{};
    // gow3: the HDR10 chain's display buffer is RGBA16F holding the game's stored values
    // (TemporalUpscaler::OnComposite): read as they are, like a 10-bit sRGB buffer.
    const bool stored_display = upscaled && display.format == vk::Format::eR16G16B16A16Sfloat;
    if (upscaled) {
        const auto device = instance.GetDevice();
        image_view = Check(device.createImageView({
            .image = display.image,
            .viewType = vk::ImageViewType::e2D,
            .format = stored_display ? display.format : view_info.format,
            .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                           vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eOne},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        draw_scheduler.DeferOperation([device, image_view] { device.destroyImageView(image_view); });
        image_size = vk::Extent2D{display.width, display.height};
        source_image = display.image;
        source_format = stored_display ? display.format : view_info.format;
        if (frame_dump) {
            // gow3: the upscaled display buffer the presenter reads (HDR10 checks compare it
            // with the "output" dump).
            const vk::MemoryBarrier2 written{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
            DumpRaw(instance, draw_scheduler, cmdbuf, display.image, vk::ImageLayout::eGeneral,
                    display.width, display.height, "display", frame_dump_index,
                    stored_display ? 8 : 4);
        }
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = display.image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    } else {
        auto& image = texture_cache.GetImage(image_id);
        if (frame_dump) {
            runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(),
                    vk::ImageLayout::eTransferSrcOptimal, image.info.size.width,
                    image.info.size.height, "display", frame_dump_index);
        }
        image_view = *image.FindView(view_info).image_view;
        image_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        source_image = image.GetImage();
        source_format = view_info.format;
        // gow3 1 Nov 2026 (GitHub #236 #278 #325, AMD at 1080p/1440p): the sharpening pass
        // (RCAS, fsr_pass) reads this image in a compute shader when it is as large as the
        // window. The barrier made the game's last draws visible to fragment shaders only, so
        // on AMD the compute read raced them: menu elements flickered and tiles came out black.
        // Larger or smaller pictures (1620p, 900p) and RCAS off take the fragment-only path.
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

    // gow3: FSR 1, RCAS and its strength come from the in-game menu, every frame.
    const auto& graphics = Gow3Settings::Get();
    fsr_settings.enable = graphics.fsr1;
    // DLSS 4.5's model already sharpens its output: RCAS is off/0 while it is selected.
    fsr_settings.use_rcas = Gow3Settings::RcasActive();
    fsr_settings.rcas_attenuation =
        Gow3Graphics::RcasAttenuation(Gow3Settings::EffectiveRcasStrength());
    Gow3Settings::Get().image_width = int(image_size.width);
    Gow3Settings::Get().image_height = int(image_size.height);
    Gow3Settings::Get().window_width = int(frame->width);
    Gow3Settings::Get().window_height = int(frame->height);
    // Movie-only FSR 1 (GPU): if the presented movie image is already at the window size (e.g.
    // 2560x1600 with a 1080p movie), its movie picture is first reduced on the GPU to the native
    // decoded movie resolution (effective source, e.g. 1920x1200 with the fitted picture at
    // 1920x1080), then the existing FSR pass EASUs that source to the window. Chroma follows its
    // existing bicubic path; the pass runs before pp_pass so HDR10 Movie AutoHDR still follows.
    int movie_src_w = int(image_size.width), movie_src_h = int(image_size.height);
    bool movie_downsample = false;
    u32 native_w = 0, native_h = 0;
    if (graphics.movie_fsr1.load() && frame->movie && Gow3Movie::NativeSize(native_w, native_h)) {
        int effective_w = 0, effective_h = 0;
        if (Gow3Graphics::MovieEffectiveSource(int(native_w), int(native_h), movie_src_w,
                                               movie_src_h, Gow3Movie::StretchMovies(),
                                               effective_w, effective_h)) {
            movie_src_w = effective_w;
            movie_src_h = effective_h;
            movie_downsample = true;
        }
    }
    const bool global_fsr_upscales = graphics.fsr1.load() &&
                                     image_size.width < frame->width &&
                                     image_size.height < frame->height;
    const bool movie_fsr = Gow3Graphics::MovieFsrRuns(
        graphics.movie_fsr1.load(), frame->movie, global_fsr_upscales, movie_src_w, movie_src_h,
        int(frame->width), int(frame->height), graphics.movie_rcas.load());
    const bool movie_fsr_applied = movie_fsr;
    if (movie_fsr) {
        fsr_settings.enable = true;
        fsr_settings.use_rcas = graphics.movie_rcas.load();
        fsr_settings.rcas_attenuation =
            Gow3Graphics::RcasAttenuation(graphics.movie_rcas_strength.load());
    } else if (frame->movie && graphics.movie_fsr1.load()) {
        // Global FSR 1 (if it is upscaling this final frame) or no movie pass: movie RCAS, not
        // gameplay RCAS, decides the movie frame's sharpening.
        fsr_settings.use_rcas = graphics.movie_rcas.load();
        fsr_settings.rcas_attenuation =
            Gow3Graphics::RcasAttenuation(graphics.movie_rcas_strength.load());
    }
    Gow3Settings::Get().movie_fsr1_applied = movie_fsr_applied;
    Gow3Settings::Get().rcas_applied =
        fsr_settings.use_rcas &&
        Gow3Graphics::FsrPassRuns(fsr_settings.enable, true, int(image_size.width), int(image_size.height),
                                  int(frame->width), int(frame->height));
    if (movie_fsr) {
        static bool logged = false;
        static u32 logged_in_w = 0, logged_in_h = 0, logged_out_w = 0, logged_out_h = 0;
        static u32 logged_eff_w = 0, logged_eff_h = 0, logged_native_w = 0, logged_native_h = 0;
        if (!logged || logged_in_w != image_size.width || logged_in_h != image_size.height ||
            logged_out_w != frame->width || logged_out_h != frame->height ||
            logged_eff_w != u32(movie_src_w) || logged_eff_h != u32(movie_src_h) ||
            logged_native_w != native_w || logged_native_h != native_h) {
            logged = true;
            logged_in_w = image_size.width;
            logged_in_h = image_size.height;
            logged_out_w = frame->width;
            logged_out_h = frame->height;
            logged_eff_w = u32(movie_src_w);
            logged_eff_h = u32(movie_src_h);
            logged_native_w = native_w;
            logged_native_h = native_h;
            const bool upscales = movie_src_w < int(frame->width) && movie_src_h < int(frame->height);
            if (movie_downsample) {
                std::printf("Movie: FSR 1 %s the movie frame %ux%u -> %ux%u (presented %ux%u, "
                            "effective source %ux%u, GPU, RCAS %s)\n",
                            upscales ? "upscales" : "sharpens", native_w, native_h, frame->width,
                            frame->height, image_size.width, image_size.height, u32(movie_src_w),
                            u32(movie_src_h), fsr_settings.use_rcas ? "on" : "off");
            } else {
                std::printf("Movie: FSR 1 %s the movie frame %ux%u -> %ux%u (GPU, RCAS %s)\n",
                            upscales ? "upscales" : "sharpens", u32(movie_src_w), u32(movie_src_h),
                            frame->width, frame->height, fsr_settings.use_rcas ? "on" : "off");
            }
            std::fflush(stdout);
        }
    }
    // gow3: FSR's HDR sampling squares its output (for a guest PQ image); the HDR10 encode reads
    // the game's ordinary SDR image, so FSR 1 / RCAS stay in SDR mode for it.
    const bool encode_hdr = pp.hdr == HostPasses::PostProcessingPass::HdrEncode;
    if (movie_fsr && movie_downsample) {
        image_view = fsr_pass.RenderMovie(
            cmdbuf, image_view, source_image, source_format, image_size,
            {u32(movie_src_w), u32(movie_src_h)}, {frame->width, frame->height}, fsr_settings,
            frame->is_hdr && !encode_hdr);
    } else {
        image_view = fsr_pass.Render(cmdbuf, image_view, image_size,
                                     {frame->width, frame->height}, fsr_settings,
                                     frame->is_hdr && !encode_hdr);
    }

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    pp.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb ||
        stored_display;
    if (pp.hdr != 0) {
        // The float composition is expressed in UI-white units: the scene was rebased before
        // HUD/menu blending, so its physical brightness stays independent of UI brightness.
        pp.game_nits = stored_display && display.white_nits > 0.0f
                           ? display.white_nits : float(graphics.hdr_game_nits.load());
        pp.peak_nits = float(graphics.hdr_peak_nits.load());
        pp.ui_nits = float(graphics.hdr_ui_nits.load());
    }
    // gow3: AutoHDR for prerecorded (SDR) movies under HDR10 output. frame->movie is the shared
    // per-frame movie flag (Gow3Movie, set once above): U1/U2 movies drawn through the host
    // float display and U3's movie compute shader through the guest display buffer both get
    // RenoDX's BT.2446a inverse tone mapping (SDR white -> Movie brightness, 500 nits default,
    // capped at Peak brightness) instead of the flat SDR expansion.
    // In-game Image tab / launcher HDR page: Movie AutoHDR (hdr_movie_autohdr, default on) and
    // Movie brightness (hdr_movie_nits, default 500).
    HostPasses::PostProcessingPass::Settings render_settings = pp;
    if (graphics.hdr_movie_autohdr.load() &&
        HdrSession::MovieAutoHdrEnabled(
            render_settings.hdr == HostPasses::PostProcessingPass::HdrEncode, frame->movie)) {
        render_settings.movie = 1u;
        render_settings.video_nits = float(graphics.hdr_movie_nits.load());
    } else {
        render_settings.movie = 0u;
    }
    pp_pass.Render(cmdbuf, image_view, image_size, *frame, render_settings);
    if (frame_dump) {
        // The presented image as the swapchain blit reads it (General after the pass).
        const vk::MemoryBarrier2 done{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                      .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                      .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                      .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
        DumpRaw(instance, draw_scheduler, cmdbuf, frame->image, vk::ImageLayout::eGeneral,
                frame->width, frame->height, "output", frame_dump_index);
        // gow3: what the raw files hold, for the offline HDR10 checks.
        const char* dir = std::getenv("GOW3_DUMP_DIR");
        const auto info_path = std::filesystem::path(dir && *dir ? dir : "out/dump") /
                               std::format("output_{:03}.txt", frame_dump_index);
        if (FILE* f = std::fopen(info_path.string().c_str(), "w")) {
            std::fprintf(f,
                         "output_format=%s\nguest_format=%u\nview_format=%s\nhdr_mode=%u\n"
                         "srgb_input=%u\ngame_nits=%.1f\npeak_nits=%.1f\nui_nits=%.1f\n"
                         "movie=%d\nmovie_fsr1=%d\nvideo_nits=%.1f\n"
                         "rcas=%d\nfsr1=%d\ninput=%ux%u\noutput=%ux%u\nstored_display=%d\n",
                         vk::to_string(swapchain.GetImageFormat()).c_str(),
                         u32(attribute.attrib.pixel_format), vk::to_string(view_info.format).c_str(),
                         render_settings.hdr, render_settings.srgb_input,
                         render_settings.game_nits, render_settings.peak_nits,
                         render_settings.ui_nits, int(frame->movie), int(movie_fsr_applied),
                         render_settings.video_nits, int(fsr_settings.use_rcas),
                         int(fsr_settings.enable), image_size.width, image_size.height,
                         frame->width, frame->height, int(stored_display));
            std::fclose(f);
        }
        ++frame_dump_index;
    }

    // Frame Generation HUDless: same FSR 1/RCAS + presentation post pass on the clean scene
    // snapshot (no UI, movie = 0), in the same SDR/HDR10 colour domain as frame->image.
    PrepareFrameGenHudless(frame, cmdbuf, image_size, view_info.format, render_settings,
                           encode_hdr);
    RecordFrameGen(frame, cmdbuf);

    // Flush frame creation commands.
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    SubmitInfo info{};
    draw_scheduler.Flush(info);

    // gow3: the GPU command thread runs at most GOW3_FRAMES_AHEAD (default 1) guest frames
    // ahead of the GPU: it waits here for the frame that many flips back. When the GPU is the
    // bottleneck it finishes frames at an even rate; without this bound the command thread ran
    // ahead and then blocked wherever a resource ran out, so flips (and the guest's frame
    // timing) came in bursts: 12.5/25 ms alternation at 80 FPS. 0 turns it off.
    // The in-game menu changes it live (Gow3Settings::frames_queued; GOW3_FRAMES_AHEAD at start).
    const u32 frames_ahead = u32(std::max(0, Gow3Settings::Get().frames_queued.load()));
    if (!frames_ahead) {
        recent_frame_ticks.clear();
    } else {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                // gow3 18 Oct 2026: while the command thread waits here for the GPU (up to a
                // frame), readbacks whose GPU work is done land meanwhile, and with them the
                // fences the guest waits for (ray-cast results). A plain wait held them until the
                // whole frame was done: Uncharted 3 on the rooftops made two or three 5-7 ms
                // frames, then one of 25-35 ms waiting for its ray casts (75 FPS, 1% lows 22 FPS
                // at the 120 limit). GOW3_POLL_WHILE_WAITING=0 waits plainly (A/B).
                static const bool poll_while_waiting = [] {
                    const char* env = std::getenv("GOW3_POLL_WHILE_WAITING");
                    return !(env && env[0] == '0');
                }();
                // gow3 20 Oct 2026 (idle CPU): the 0.25 ms polls woke the command thread up to
                // ~4,000 times a second while the GPU was the bottleneck. Readbacks land in tick
                // order once the GPU has passed their tick, so after a poll the oldest pending
                // one can land no sooner than the GPU's next finished submission: the thread
                // now sleeps until that submission (or the frame's tick) is done, lands what is
                // finished and repeats; with no readback pending it waits plainly (below). Each
                // readback still lands as soon as its submission is done (sooner than the next
                // 0.25 ms poll). Readbacks left after a poll although done (the test knobs
                // GOW3_TEST_READBACK_HOLD/LAG hold them) and a GPU that finishes nothing for
                // 1 s go back to the 0.25 ms polls. GOW3_POLL_ON_COMPLETION=0: the 0.25 ms polls.
                static const bool poll_on_completion = [] {
                    const char* env = std::getenv("GOW3_POLL_ON_COMPLETION");
                    const bool on = !(env && env[0] == '0') &&
                                    !std::getenv("GOW3_TEST_READBACK_HOLD") &&
                                    !std::getenv("GOW3_TEST_READBACK_LAG");
                    std::printf("Presenter: frames-ahead wait lands readbacks %s\n",
                                on ? "as each GPU submission finishes (GOW3_POLL_ON_COMPLETION=0: "
                                     "every 0.25 ms)"
                                   : "every 0.25 ms");
                    return on;
                }();
                // gow3 21 Oct 2026 (GOW3_WAIT_SERVICES_FAULTS=1, the CPU worker): guest fault
                // requests queued while this wait runs are served here (Uncharted 2: read faults
                // waited ~10 ms each for the command thread, 20-38% of a guest thread): the wait
                // goes in slices of at most 1 ms, re-checking the frame's tick after each slice
                // and each served request (one may submit work), and lands readbacks as each
                // submission finishes, as below. Only on the GPU command thread with the draw
                // recording thread idle (Liverpool::ServiceQueuedCommands checks).
                if (poll_while_waiting && rasterizer && liverpool &&
                    AmdGpu::Liverpool::WaitServicesFaults()) {
                    auto* semaphore = draw_scheduler.GetWorkSemaphore();
                    auto& buffer_cache = rasterizer->GetBufferCache();
                    Gow3Stats::WaitTimer timer{Gow3Stats::tick_wait_ns};
                    buffer_cache.PollReadbacksNow();
                    while (!semaphore->IsFree(tick)) {
                        liverpool->ServiceQueuedCommands();
                        if (semaphore->IsFree(tick)) {
                            break;
                        }
                        const u64 newest = buffer_cache.NewestPendingReadbackTick();
                        const u64 known = semaphore->KnownGpuTick();
                        const u64 target = newest > known ? std::min(tick, known + 1) : tick;
                        if (semaphore->WaitFor(target, 1'000'000)) {
                            buffer_cache.PollReadbacksNow();
                        }
                    }
                    liverpool->ServiceQueuedCommands();
                    buffer_cache.PollReadbacksNow();
                } else if (poll_while_waiting && rasterizer) {
                    auto* semaphore = draw_scheduler.GetWorkSemaphore();
                    auto& buffer_cache = rasterizer->GetBufferCache();
                    Gow3Stats::WaitTimer timer{Gow3Stats::tick_wait_ns};
                    if (poll_on_completion) {
                        bool on_completion = true;
                        buffer_cache.PollReadbacksNow();
                        while (!semaphore->IsFree(tick)) {
                            if (on_completion) {
                                // The newest pending readback's tick (0: none pending, also
                                // counting readbacks without data pieces, e.g. fence-only); the
                                // poll refreshed the GPU tick when any was pending.
                                const u64 newest = buffer_cache.NewestPendingReadbackTick();
                                if (newest == 0) {
                                    break; // nothing to land: the plain wait below
                                }
                                const u64 known = semaphore->KnownGpuTick();
                                if (newest > known) {
                                    if (semaphore->WaitFor(std::min(tick, known + 1),
                                                           1'000'000'000)) {
                                        buffer_cache.PollReadbacksNow();
                                        continue;
                                    }
                                }
                                on_completion = false; // the 0.25 ms polls, as before
                            }
                            if (semaphore->WaitFor(tick, 250'000)) {
                                break;
                            }
                            buffer_cache.PollReadbacksNow();
                        }
                    } else {
                        while (!semaphore->IsFree(tick)) {
                            buffer_cache.PollReadbacksNow();
                            if (semaphore->WaitFor(tick, 250'000)) {
                                break;
                            }
                        }
                    }
                    buffer_cache.PollReadbacksNow();
                }
                draw_scheduler.Wait(tick);
            }
        }
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();
    frame->movie = false;
    frame->hudless_valid = false;
    Gow3Settings::Get().movie_fsr1_applied = false;
    frame->fg_count = 0;
    frame_gen_reset = true;

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

void Presenter::PresentLoadingFrame() {
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        return;
    }
    swapchain.UpdateVsync();
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
    if (!swapchain.AcquireNextImage()) {
        return;
    }
    const vk::Image image = swapchain.Image();
    const vk::Extent2D extent = swapchain.GetExtent();
    const auto cmdbuf = present_scheduler.CommandBuffer();
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags src,
                             vk::AccessFlags dst) {
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {},
                               vk::ImageMemoryBarrier{
                                   .srcAccessMask = src,
                                   .dstAccessMask = dst,
                                   .oldLayout = from,
                                   .newLayout = to,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image,
                                   .subresourceRange = range,
                               });
    };
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
            vk::AccessFlagBits::eTransferWrite);
    cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                           range);
    barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
            vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eColorAttachmentWrite);
    RenderOverlay(cmdbuf, extent);
    barrier(vk::ImageLayout::eColorAttachmentOptimal, swapchain.FinalLayout(),
            vk::AccessFlagBits::eColorAttachmentWrite, {});
    SubmitInfo info{};
    if (!swapchain.IsHeadless()) {
        info.AddWait(swapchain.GetImageAcquiredSemaphore());
        info.AddSignal(swapchain.GetPresentReadySemaphore());
    }
    present_scheduler.Flush(info);
    if (swapchain.IsHeadless()) present_scheduler.Finish();
    {
        std::scoped_lock present_lock{PresentLock(instance)};
        // Loading/blank frames carry no input: no Anti-Lag PRESENT stage.
        if (swapchain.Present(false)) {
            Gow3PerfStats::RecordPresentedFrame(false);
        }
    }
    // A few frames a second during start-up: waiting keeps semaphores and the swapchain simple.
    present_scheduler.Finish();
}

// gow3 3 Nov 2026: the save list's pictures (gow3_thumbnail.h). The game frame's centred region
// with the picture's aspect ratio (in TransferSrcOptimal after its blit to the swapchain) is
// scaled into a small RGBA8 image, which is copied to a mapped buffer; ReadThumbnail takes it once
// that frame's present has finished. Other aspect ratios lose rows or columns instead of being
// stretched. The overlay is drawn later, straight into the swapchain image, so it is never in the
// picture.
void Presenter::CaptureThumbnail(vk::CommandBuffer cmdbuf, const Frame* frame) {
    using Gow3Thumbnail::Height;
    using Gow3Thumbnail::Width;
    const Gow3Thumbnail::Crop crop = Gow3Thumbnail::CentreCrop(frame->width, frame->height);
    if (crop.width == 0 || crop.height == 0) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    const vk::Format frame_format = swapchain.GetSurfaceFormat().format;
    // An sRGB frame into an sRGB picture: the bytes stay as shown (a UNORM one would darken it).
    const vk::Format format = frame_format == vk::Format::eB8G8R8A8Srgb ||
                                      frame_format == vk::Format::eR8G8B8A8Srgb
                                  ? vk::Format::eR8G8B8A8Srgb
                                  : vk::Format::eR8G8B8A8Unorm;
    if (!thumbnail.image) {
        const vk::FormatProperties props = instance.GetPhysicalDevice().getFormatProperties(format);
        if (!(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst)) {
            thumbnail.failed = true;
            LOG_WARNING(Render_Vulkan, "Save pictures: {} cannot be a blit target", vk::to_string(format));
            return;
        }
        const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {Width, Height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
        });
        const VmaAllocationCreateInfo image_alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage image{};
        const VkBufferCreateInfo buffer_info{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = VkDeviceSize(Width) * Height * 4,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        const VmaAllocationCreateInfo buffer_alloc{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO,
        };
        VkBuffer buffer{};
        VmaAllocationInfo buffer_out{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &image_alloc, &image,
                           &thumbnail.image_allocation, nullptr) != VK_SUCCESS) {
            thumbnail.failed = true;
            return;
        }
        thumbnail.image = vk::Image{image};
        if (vmaCreateBuffer(instance.GetAllocator(), &buffer_info, &buffer_alloc, &buffer,
                            &thumbnail.buffer_allocation, &buffer_out) != VK_SUCCESS ||
            !buffer_out.pMappedData) {
            if (buffer) {
                vmaDestroyBuffer(instance.GetAllocator(), buffer, thumbnail.buffer_allocation);
            }
            thumbnail.failed = true;
            return;
        }
        thumbnail.buffer = vk::Buffer{buffer};
        thumbnail.mapped = buffer_out.pMappedData;
        SetObjectName(device, thumbnail.image, "Save picture");
    }
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    const vk::ImageMemoryBarrier to_dst{
        .srcAccessMask = vk::AccessFlagBits::eNone,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = thumbnail.image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           {}, {}, {}, to_dst);
    cmdbuf.blitImage(frame->image, vk::ImageLayout::eTransferSrcOptimal, thumbnail.image,
                     vk::ImageLayout::eTransferDstOptimal,
                     MakeImageBlitCrop(crop, s32(Width), s32(Height)), vk::Filter::eLinear);
    const vk::ImageMemoryBarrier to_src{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eTransferSrcOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = thumbnail.image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           {}, {}, {}, to_src);
    const vk::BufferImageCopy copy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = MakeImageSubresourceLayers(),
        .imageOffset = {0, 0, 0},
        .imageExtent = {Width, Height, 1},
    };
    cmdbuf.copyImageToBuffer(thumbnail.image, vk::ImageLayout::eTransferSrcOptimal, thumbnail.buffer, copy);
    const vk::BufferMemoryBarrier to_host{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eHostRead,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = thumbnail.buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, {},
                           to_host, {});
    thumbnail.pending = frame->present_done;
}

void Presenter::ReadThumbnail() {
    if (!thumbnail.pending ||
        instance.GetDevice().getFenceStatus(thumbnail.pending) != vk::Result::eSuccess) {
        return;
    }
    thumbnail.pending = vk::Fence{};
    vmaInvalidateAllocation(instance.GetAllocator(), thumbnail.buffer_allocation, 0, VK_WHOLE_SIZE);
    Gow3Thumbnail::Store(static_cast<const unsigned char*>(thumbnail.mapped));
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    // gow3: a finished save picture copy is read before any present_done fence is reset.
    ReadThumbnail();
    if (thumbnail.pending == frame->present_done) {
        thumbnail.pending = vk::Fence{}; // its fence is reset below: that copy is dropped
    }
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // gow3: a minimized window has no pixels on Windows (0x0); keep the swapchain and skip
    // presenting until the window is restored.
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        frame->fg_count = 0;
        frame_gen_reset = true;
        free_frame();
        return;
    }

    // Recreate the swapchain if the window was resized.
    swapchain.UpdateVsync();
    swapchain.SetLatencyMode(Gow3Settings::ReflexActive());
    // gow3: AMD Anti-Lag (VK_AMD_anti_lag) toggle, independent of Reflex and Frame Generation.
    swapchain.SetAntiLagMode(Gow3Settings::Get().anti_lag.load());
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
    if (swapchain.GetHDR()) {
        swapchain.UpdateHdrMetadata(float(Gow3Settings::Get().hdr_peak_nits.load()));
    }
    // The swapchain's HDR mode changed after this frame was recorded (SetHDR): its image format
    // and post-process output belong to the old mode. Skip it; the next prepared frame matches.
    if (frame->is_hdr != swapchain.GetHDR()) {
        static std::atomic<u32> skipped{0};
        if (skipped.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("HDR: frame prepared for %s skipped (output is now %s)\n",
                        frame->is_hdr ? "HDR10" : "SDR", swapchain.GetHDR() ? "HDR10" : "SDR");
            std::fflush(stdout);
        }
        frame->fg_count = 0;
        frame_gen_reset = true;
        // This frame is not presented, so its present_done fence stays signaled: wait for its
        // recorded GPU work before the frame image is reused (bounded, like flip-after-GPU).
        if (frame->ready_semaphore && frame->ready_tick) {
            const vk::SemaphoreWaitInfo wait_info{
                .semaphoreCount = 1,
                .pSemaphores = &frame->ready_semaphore,
                .pValues = &frame->ready_tick,
            };
            (void)instance.GetDevice().waitSemaphores(wait_info, 2'000'000'000ULL);
        }
        free_frame();
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (have_last_real_present) {
        const auto delta = now - last_real_present;
        if (delta > std::chrono::milliseconds(2) && delta < std::chrono::milliseconds(200)) {
            frame_gen_interval = delta;
        }
    }
    last_real_present = now;
    have_last_real_present = true;

    if (frame->fg_count > 0) {
        const auto pace_start = std::chrono::steady_clock::now();
        const u32 count = frame->fg_count;
        for (u32 i = 0; i < count; ++i) {
            if (!PresentFrameGen(frame, i)) {
                frame_gen_reset = true;
                break;
            }
            // Spread generated frames at period/(N+1) intervals; the real frame follows the
            // last generated frame after the same interval.
            const auto target =
                pace_start + frame_gen_interval * int64_t(i + 1) / int64_t(count + 1);
            std::this_thread::sleep_until(target);
        }
        frame->fg_count = 0;
    }

    if (!swapchain.AcquireNextImage()) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
        if (!swapchain.AcquireNextImage()) {
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            free_frame();
            return;
        }
    }

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));

    // gow3: the game frame is blitted (letterboxed) straight into the swapchain image.
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ImageBlit blit =
            MakeImageBlitFit(frame->width, frame->height, extent.width, extent.height);
        // gow3 21 Oct 2026 (GPU worker): GOW3_PRESENT_SKIP_CLEAR=1 clears the swapchain image to
        // black (the letterbox bars) only when the blit leaves part of it uncovered. The frame is
        // made at the swapchain's size whenever the aspect ratios match, and the blit then writes
        // every pixel: the clear was a full-screen write per frame for nothing (integrated GPUs
        // share their memory bandwidth with the CPU).
        static const bool skip_clear = [] {
            const char* env = std::getenv("GOW3_PRESENT_SKIP_CLEAR");
            return env && env[0] == '1';
        }();
        const bool covers_all = blit.dstOffsets[0].x == 0 && blit.dstOffsets[0].y == 0 &&
                                u32(blit.dstOffsets[1].x) == extent.width &&
                                u32(blit.dstOffsets[1].y) == extent.height;
        if (!skip_clear || !covers_all) {
            const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
            cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black,
                                   color_range);
            const vk::MemoryBarrier clear_done{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        }
        cmdbuf.blitImage(frame->image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
        if (is_game_frame && !frame->is_hdr && !thumbnail.failed && !thumbnail.pending &&
            Gow3Thumbnail::Wanted()) {
            CaptureThumbnail(cmdbuf, frame);
        }
        // gow3: the settings menu / FPS counter over the frame, at display resolution.
        const bool overlay = Gow3Overlay::Visible();
        const std::array post_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                               vk::AccessFlagBits::eColorAttachmentWrite
                                         : vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                                     : swapchain.FinalLayout(),
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        if (overlay) {
            RenderOverlay(cmdbuf, extent);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = swapchain.FinalLayout(),
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    // Flush vulkan commands.

    SubmitInfo info{};
    if (!swapchain.IsHeadless()) info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    if (!swapchain.IsHeadless()) info.AddSignal(swapchain.GetPresentReadySemaphore());
    info.AddSignal(frame->present_done);
    scheduler.Flush(info);
    // No WSI acquire/present semaphores exist offscreen. Finish the real GPU
    // submission before image reuse; the frame-ready timeline and present-done
    // fence above remain intact. This mode prioritizes diagnostics over speed.
    if (swapchain.IsHeadless()) scheduler.Finish();

    // Present to swapchain.
    bool presented;
    {
        std::scoped_lock present_lock{PresentLock(instance)};
        // Only a real game frame carries Anti-Lag's INPUT/PRESENT pair; re-presented/blank
        // frames (is_reusing_frame / !is_game_frame) skip it.
        presented = swapchain.Present(is_game_frame && !is_reusing_frame);
    }
    if (presented) {
        Gow3PerfStats::RecordPresentedFrame(false);
    }
    // Recreate waits for device idle under the submit lock. Release the present lock first
    // because the shared-queue path uses that same mutex.
    if (!presented && window.GetWidth() != 0 && window.GetHeight() != 0) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }

    free_frame();
    if (presented && !is_reusing_frame && is_game_frame && Gow3Settings::ReflexActive()) {
        reflex_sleep_pending.store(true, std::memory_order_release);
    }
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

void Presenter::LatencySleepIfPending() {
    if (!reflex_sleep_pending.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (!Gow3Settings::ReflexActive()) {
        return;
    }
    swapchain.LatencySleep();
}

Frame* Presenter::GetRenderFrame() {
    // Wait for free presentation frames
    Frame* frame;
    // gow3 20 Oct 2026: the time this waits for presentation (counted; Stall lines).
    Gow3Stats::WaitTimer wait_timer{Gow3Stats::frame_wait_ns};
    const auto wait_start = std::chrono::steady_clock::now();
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    const vk::Device device = instance.GetDevice();
    vk::Result result{};

    const auto wait = [&]() {
        result = device.waitForFences(frame->present_done, false, std::numeric_limits<u64>::max());
        return result;
    };

    // Wait for the presentation to be finished so all frame resources are free
    while (wait() != vk::Result::eSuccess) {
        if (result == vk::Result::eErrorDeviceLost) {
            DumpGpuCheckpoints(instance);
            DumpDeviceFault(instance);
            ReportGraphicsFailure("Vulkan device lost waiting for a presentation fence");
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
        // Retry if the waiting times out
        if (result == vk::Result::eTimeout) {
            continue;
        }
    }
    if (frame->fg_fsr3_id) {
        if (fsr3_frame_gen) {
            fsr3_frame_gen->RetireFrame(frame->fg_fsr3_id);
        }
        frame->fg_fsr3_id = 0;
    }
    // gow3 1 Nov 2026: a frame that is still being shown or queued for the display (VSync) is
    // what this waits for; see VideoOutDriver::PresentThread (display queue drain).
    if (std::chrono::steady_clock::now() - wait_start > std::chrono::milliseconds(1)) {
        long_frame_waits.fetch_add(1, std::memory_order_relaxed);
    }

    {
        std::scoped_lock lock{hdr_mutex};
        if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
            frame->is_hdr != swapchain.GetHDR()) {
            RecreateFrame(frame, expected_frame_width, expected_frame_height);
        }
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // no surface (minimized window): keep the last frame size
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
