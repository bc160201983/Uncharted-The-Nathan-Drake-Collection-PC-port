// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>

#include <condition_variable>

#include "core/libraries/videoout/buffer.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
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
    /// by the movie-only FSR 1 pass before pp_pass.
    bool movie{false};
    u8 id{};
    // Frame Generation outputs for this presentation frame (up to 8x: 7 generated frames).
    std::array<FrameGenOutput, 7> fg_outputs{};
    u32 fg_count{0};
    /// Frame ID of this frame's FSR 3 Frame Generation bridge imports, retired after its fence.
    u64 fg_fsr3_id{0};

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
    /// presentation); otherwise HDR means the guest's own PQ image, passed through.
    void SetHDR(bool enable, bool encode = false) {
        if (!IsHDRSupported()) {
            return;
        }
        swapchain.SetHDR(enable);
        pp_settings.hdr = !enable ? 0
                          : encode ? HostPasses::PostProcessingPass::HdrEncode
                                   : HostPasses::PostProcessingPass::HdrGuestPq;
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        vo_buffers_addr.emplace_back(cpu_address);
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
    bool EnsureFrameGenImage(Frame* frame, u32 index, u32 width, u32 height, vk::Format format,
                             bool storage);
    void RecordFrameGen(Frame* frame, vk::CommandBuffer cmdbuf);
    bool PresentFrameGen(Frame* frame, u32 index);

    /// gow3: the settings menu / FPS counter onto the swapchain image (ColorAttachmentOptimal).
    /// With HDR10 it is drawn into `overlay_image` and blended on at the HUD brightness.
    void RenderOverlay(vk::CommandBuffer cmdbuf, vk::Extent2D extent);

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
    bool frame_gen_reset{true};
    std::atomic<bool> reflex_sleep_pending{false};
    u64 last_frame_gen_serial{};
    u64 frame_gen_frame_id{};
    int last_frame_gen_provider{-1};
    std::unique_ptr<Fsr3FrameGen> fsr3_frame_gen;
    std::chrono::steady_clock::time_point last_real_present{};
    bool have_last_real_present{false};
    std::chrono::nanoseconds frame_gen_interval{16'666'667};
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::atomic<u32> long_frame_waits{0};
    std::condition_variable_any frame_cv;
    std::vector<VAddr> vo_buffers_addr;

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
