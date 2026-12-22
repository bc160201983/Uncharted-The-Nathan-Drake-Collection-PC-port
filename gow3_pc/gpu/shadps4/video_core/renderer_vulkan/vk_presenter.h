// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>

#include <condition_variable>

#include "core/libraries/videoout/buffer.h"
#include "gow3_settings.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/hdr_session.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Frontend {
class WindowSDL;
}

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {

struct FrameGenOutput {
    vk::Image image{};
    VmaAllocation allocation{};
    vk::ImageView view{};
    vk::Format format{};
    u32 width{0}, height{0};
    vk::ImageLayout layout{vk::ImageLayout::eUndefined};
    bool storage{false}; ///< created with storage usage (DLSS); FSR 3 renders into it instead
};

struct Frame {
    u32 width;
    u32 height;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageView image_view;
    vk::Fence present_done;
    vk::Semaphore ready_semaphore;
    u64 ready_tick;
    bool is_hdr{false};
    /// Shared per-frame movie flag (Gow3Movie detection, set once in PrepareFrame): consumed
    /// by the optional movie-only FSR1 pass before pp_pass and by Movie AutoHDR in the HDR10
    /// presentation pass.
    bool movie{false};
    u8 id{};
    // Frame Generation outputs for this presentation frame (up to 8x: 7 generated frames).
    std::array<FrameGenOutput, 7> fg_outputs{};
    u32 fg_count{0};
    /// Frame ID of this frame's FSR 3 Frame Generation bridge imports, retired after its fence.
    u64 fg_fsr3_id{0};
    /// gow3 Frame Generation HUDless: the post-processed (FSR1/RCAS + presentation post pass)
    /// scene colour without UI, in the same swapchain format/size as `image`, consumed by DLSS-G
    /// UIR and FSR 3.1.6 hudless inputs. `hudless_valid` says this presentation frame carries a
    /// current snapshot for RecordFrameGen.
    vk::Image hudless_image{};
    VmaAllocation hudless_allocation{};
    vk::ImageView hudless_view{};
    vk::Format hudless_format{};
    u32 hudless_width{0}, hudless_height{0};
    bool hudless_valid{false};
    /// gow3 Frame Generation UI coverage alpha at the presentation frame's size. Temporal
    /// upscaling composes UI at the game's output size (for example 1920x1080 even when a
    /// borderless 16:10 window presents at 2560x1440); DLSS-G UIR requires the UI coverage
    /// layer to match the colour backbuffer, so it is scaled here after all UI draws.
    vk::Image ui_alpha_image{};
    VmaAllocation ui_alpha_allocation{};
    vk::ImageView ui_alpha_view{};
    vk::ImageLayout ui_alpha_layout{vk::ImageLayout::eUndefined};
    u32 ui_alpha_width{0}, ui_alpha_height{0};
    bool ui_alpha_valid{false};
};

enum SchedulerType {
    Draw,
    Present,
    CpuFlip,
};

class Rasterizer;
class Fsr3FrameGen;

class Presenter {
public:
    Presenter(Frontend::WindowSDL& window, AmdGpu::Liverpool* liverpool);
    ~Presenter();

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }

    HostPasses::FsrPass::Settings& GetFsrSettingsRef() {
        return fsr_settings;
    }

    Frontend::WindowSDL& GetWindow() const {
        return window;
    }

    Rasterizer& GetRasterizer() const {
        return *rasterizer.get();
    }

    const Instance& GetInstance() const {
        return instance;
    }

    bool IsHDRSupported() const {
        return swapchain.HasHDR();
    }

    /// gow3: `encode` = the HDR10 output of the menu's HDR setting (the game's image is encoded at
    /// presentation); otherwise HDR means the guest's own PQ image, passed through. Applied live:
    /// the swapchain is recreated when the mode changes, the HDR10 display state is re-queried
    /// and HDR without an HDR10 surface (or refused HDR10 swapchain) stays SDR. `hdr_mutex`
    /// serializes this with frame preparation (the frame being presented keeps its old mode and
    /// is dropped by Present if the swapchain changed under it).
    void SetHDR(bool enable, bool encode = false) {
        // SDL reports HDR/monitor/mode changes (and focus regained after changing them elsewhere)
        // as events on the window thread. Re-query only then, never on a per-frame timer.
        if (window.ConsumeDisplayChange()) {
            swapchain.RequestHdrRefresh();
        }
        std::scoped_lock lock{hdr_mutex};
        auto& settings = Gow3Settings::Get();
        const bool guest_hdr = enable && !encode;
        const bool before_output = swapchain.GetHDR();
        const bool before_pipelines = settings.hdr_pipelines.load();
        // Re-queries the surface HDR10 state and falls back to SDR when HDR10 is unavailable or
        // its swapchain cannot be created. Called every flip; no work unless the mode changes
        // (the query is throttled inside).
        swapchain.SetHDR(enable);
        const bool supported = swapchain.HasHDR();
        settings.hdr_supported = supported;
        if (HdrSession::DisableHdrWhenUnavailable(settings.hdr.load(), supported)) {
            settings.hdr = false;
            Gow3Settings::Save();
            std::printf("HDR: HDR10 is not available; HDR switched off\n");
            std::fflush(stdout);
        }
        const auto plan =
            HdrSession::ChooseHdrOutput(guest_hdr, settings.hdr.load(), supported);
        const bool output_hdr = plan.output_hdr && swapchain.GetHDR();
        const u32 mode = !output_hdr ? 0
                          : plan.guest_pq ? HostPasses::PostProcessingPass::HdrGuestPq
                                          : HostPasses::PostProcessingPass::HdrEncode;
        pp_settings.hdr = mode;
        // The scene HDR chain (tone/scene shadows, float HUD/display buffers, live HDR
        // pipelines) follows the actual HDR10 output, live.
        const bool pipelines = output_hdr && settings.hdr.load();
        settings.hdr_pipelines = pipelines;
        if (before_output != output_hdr) {
            std::printf("HDR: output %s\n",
                        output_hdr ? (plan.guest_pq ? "HDR10 guest PQ" : "HDR10 encode") : "SDR");
            std::fflush(stdout);
        }
        if (before_pipelines != pipelines) {
            std::printf("HDR: scene HDR chain %s\n", pipelines ? "on" : "off");
            std::fflush(stdout);
        }
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        {
            std::scoped_lock lock{vo_buffers_mutex};
            vo_buffers_addr.emplace_back(cpu_address);
        }
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        const auto image_id = texture_cache.FindImage(desc);
        auto& image = texture_cache.GetImage(image_id);
        image.usage.vo_surface = 1u;
        return image;
    }

    bool IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const;

    Frame* PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                        VAddr cpu_address);

    Frame* PrepareBlankFrame(bool present_thread);

    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true);
    /// gow3: a black frame with the loading screen (Gow3Overlay::SetLoading) only.
    void PresentLoadingFrame();
    Frame* PrepareLastFrame();

    /// gow3: preparing a frame waited over 1 ms for a free presentation frame (count).
    u32 LongFrameWaits() const {
        return long_frame_waits.load(std::memory_order_relaxed);
    }

    /// gow3: the present thread waited over 2 ms for a swapchain image (count).
    u32 LongAcquireWaits() const {
        return swapchain.long_acquire_waits.load(std::memory_order_relaxed);
    }

    /// NVIDIA Reflex (VK_NV_low_latency2): delay the next guest input/frame when the driver
    /// asks for it. Called on the guest thread after submitting a real flip.
    void LatencySleep() {
        swapchain.LatencySleep();
    }
    /// Guest input path: if a frame was presented and Reflex is active, sleep once before
    /// sampling the next input.
    void LatencySleepIfPending();
    /// AMD Anti-Lag (VK_AMD_anti_lag): mark the INPUT stage before sampling the next input.
    void AntiLagInputStage() {
        swapchain.AntiLagInputStage();
    }

private:
    Frame* GetRenderFrame();

    void RecreateFrame(Frame* frame, u32 width, u32 height);

    void SetExpectedGameSize(s32 width, s32 height);

    /// gow3: the settings menu / FPS counter onto the swapchain image (ColorAttachmentOptimal).
    /// With HDR10 it is drawn into `overlay_image` and blended on at the HUD brightness.
    void RenderOverlay(vk::CommandBuffer cmdbuf, vk::Extent2D extent);
    bool EnsureFrameGenImage(Frame* frame, u32 index, u32 width, u32 height, vk::Format format,
                             bool storage);
    /// Destroys this frame's generated output images from index `keep` on. The frame must not be
    /// in use by the presenter (the GPU thread owns it after GetRenderFrame).
    void TrimFrameGenOutputs(Frame* frame, u32 keep);
    /// Destroys this frame's HUDless presentation image (frame is not in use by the presenter).
    void DestroyFrameHudless(Frame* frame);
    /// Runs the HUDless clean-scene snapshot through the same FSR 1/RCAS + presentation post
    /// pass as the final frame (movie=0) into frame->hudless_image. Sets frame->hudless_valid.
    void PrepareFrameGenHudless(Frame* frame, vk::CommandBuffer cmdbuf, vk::Extent2D image_size,
                                vk::Format view_format,
                                const HostPasses::PostProcessingPass::Settings& render_settings,
                                bool encode_hdr);
    void RecordFrameGen(Frame* frame, vk::CommandBuffer cmdbuf);
    bool PresentFrameGen(Frame* frame, u32 index);

private:
    vk::Image overlay_image{};
    VmaAllocation overlay_allocation{};
    vk::ImageView overlay_view{};
    vk::Extent2D overlay_extent{};

    float expected_ratio{1920.0 / 1080.0f};
    u32 expected_frame_width{1920};
    u32 expected_frame_height{1080};

    Frontend::WindowSDL& window;
    Instance instance;
    HostPasses::FsrPass fsr_pass;
    HostPasses::FsrPass::Settings fsr_settings{};
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::PostProcessingPass pp_pass;
    AmdGpu::Liverpool* liverpool;
    Scheduler draw_scheduler;
    std::deque<u64> recent_frame_ticks; ///< gow3: GOW3_FRAMES_AHEAD bound (PrepareFrame)
    Scheduler present_scheduler;
    Scheduler flip_scheduler;
    Swapchain swapchain;
    Runtime runtime;
    std::unique_ptr<Rasterizer> rasterizer;
    VideoCore::TextureCache& texture_cache;
    vk::UniqueCommandPool command_pool;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    Frame* last_submit_frame;
    /// Written by the GPU thread while recording a frame and set by the presenter thread when
    /// frames are skipped, so the reset request is shared across both threads.
    std::atomic<bool> frame_gen_reset{true};
    std::atomic<bool> reflex_sleep_pending{false};
    u64 last_frame_gen_serial{};
    u64 frame_gen_frame_id{};
    int last_frame_gen_provider{-1};
    std::unique_ptr<Fsr3FrameGen> fsr3_frame_gen;
    std::chrono::steady_clock::time_point last_real_present{};
    bool have_last_real_present{false};
    std::chrono::nanoseconds frame_gen_interval{16'666'667};
    std::mutex free_mutex;
    /// gow3: serializes HDR output changes (SetHDR) with frame preparation picking its swapchain
    /// format/pp mode (PrepareFrame, GetRenderFrame revalidation).
    std::mutex hdr_mutex;
    std::condition_variable free_cv;
    std::atomic<u32> long_frame_waits{0};
    std::condition_variable_any frame_cv;
    std::vector<VAddr> vo_buffers_addr;
    /// gow3 (backport from Mevlock; Dragon's Crown port cede9d6, saulo benigno, GPL-2.0): the guest
    /// registers buffers while the GPU thread looks them up (IsVideoOutSurface): a vector growing under a reader.
    mutable std::mutex vo_buffers_mutex;

    /// gow3: the save list's picture of the game (gow3_thumbnail.h): a game frame scaled down into
    /// `image`, copied to the mapped `buffer` and read once that frame's present has finished.
    struct Thumbnail {
        vk::Image image{};
        VmaAllocation image_allocation{};
        vk::Buffer buffer{};
        VmaAllocation buffer_allocation{};
        void* mapped = nullptr;
        vk::Fence pending{}; ///< present_done of the frame that copied it; null: nothing to read
        bool failed = false; ///< not supported or not created: no pictures
    } thumbnail;
    void CaptureThumbnail(vk::CommandBuffer cmdbuf, const Frame* frame);
    void ReadThumbnail();
};

} // namespace Vulkan
