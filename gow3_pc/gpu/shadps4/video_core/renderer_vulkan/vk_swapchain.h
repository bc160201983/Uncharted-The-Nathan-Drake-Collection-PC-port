// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include <vulkan/vulkan.h>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/hdr_refresh.h"
#include "video_core/renderer_vulkan/latency_markers.h"
#include <vk_mem_alloc.h>

namespace Frontend {
class WindowSDL;
}

namespace Vulkan {

class Instance;
class Scheduler;

class Swapchain {
public:
    explicit Swapchain(const Instance& instance, const Frontend::WindowSDL& window);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size.
    void Create(u32 width, u32 height);

    /// Recreates the swapchain with a given size and current surface.
    void Recreate(u32 width, u32 height);

    /// Acquires the next image in the swapchain.
    bool AcquireNextImage();

    /// Presents the current image and move to the next one. `latency_frame` marks a real game
    /// frame for AMD Anti-Lag's PRESENT stage; generated/loading/blank frames leave it false.
    /// `generated` marks a Frame Generation intermediate frame: it is attributed to the real
    /// frame that follows it with VK_NV_low_latency2's OUT_OF_BAND_PRESENT markers.
    bool Present(bool latency_frame = false, bool generated = false);

    bool IsHeadless() const { return headless; }
    vk::ImageLayout FinalLayout() const {
        return headless ? vk::ImageLayout::eGeneral : vk::ImageLayout::ePresentSrcKHR;
    }

    vk::SurfaceKHR GetSurface() const {
        return surface;
    }

    vk::Image Image() const {
        return images[image_index];
    }

    vk::ImageView ImageView() const {
        return images_view[image_index];
    }

    vk::SurfaceFormatKHR GetSurfaceFormat() const {
        return surface_format;
    }

    vk::SwapchainKHR GetHandle() const {
        return swapchain;
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    u32 GetImageCount() const {
        return image_count;
    }

    u32 GetFrameIndex() const {
        return frame_index;
    }

    vk::Extent2D GetExtent() const {
        return extent;
    }

    [[nodiscard]] vk::Semaphore GetImageAcquiredSemaphore() const {
        return image_acquired[frame_index];
    }

    [[nodiscard]] vk::Semaphore GetPresentReadySemaphore() const {
        return present_ready[image_index];
    }

    bool HasHDR() const {
        return supports_hdr.load(std::memory_order_acquire);
    }

    /// Re-queries the surface formats: Windows HDR and the display behind the window can change
    /// while the game runs. Returns whether HDR10 output is offered now.
    bool RefreshHdrSupport();

    /// Applies the requested output now (recreating the swapchain when it changes). When HDR10
    /// is not offered or the HDR10 swapchain cannot be created, falls back to SDR output.
    void SetHDR(bool hdr);
    /// The display, window's monitor or Windows HDR state changed: re-query the surface formats
    /// on the next SetHDR. Event-driven, never polled from the present path.
    void RequestHdrRefresh() {
        hdr_refresh_requested.store(true, std::memory_order_release);
    }

    /// gow3: VSync from the in-game menu (Gow3Settings::vsync); recreates the swapchain when it
    /// changed. Present thread only.
    void UpdateVsync();

    /// HDR10 static metadata (VK_EXT_hdr_metadata), updated live from the peak brightness.
    void UpdateHdrMetadata(float peak_nits);

    /// NVIDIA Reflex through VK_NV_low_latency2: sleep before the next guest input/frame.
    void LatencySleep();
    /// Enable/disable low-latency sleep mode for the current swapchain.
    void SetLatencyMode(bool enabled);

    /// AMD Anti-Lag through VK_AMD_anti_lag. The extension is device-level and independent of
    /// the swapchain and NVIDIA Reflex. Called from the guest input hook immediately before the
    /// game samples input: marks the INPUT stage of the current frame with the monotonic
    /// frame index the matching PRESENT stage will use. No-op unless the extension, antiLag
    /// feature and anti_lag toggle are active.
    void AntiLagInputStage();
    /// Enable/disable AMD Anti-Lag (mode ON/OFF, no presentation stage). No-op without the
    /// extension/entry point or in headless mode.
    void SetAntiLagMode(bool enabled);

    bool GetHDR() const {
        return needs_hdr.load(std::memory_order_acquire);
    }

    /// gow3: the swapchain images' format now: HDR10 (A2B10G10R10, Rec. 2020 PQ) while HDR is on.
    vk::Format GetImageFormatFor(bool hdr) const {
        return hdr ? vk::Format::eA2B10G10R10UnormPack32 : surface_format.format;
    }
    vk::Format GetImageFormat() const {
        return GetImageFormatFor(needs_hdr.load(std::memory_order_acquire));
    }

private:
    /// HDR10 availability from the surface's format list (also checks the display GPU on hybrid
    /// laptops, where the selected dGPU lists no display format of its own).
    bool DetectHdrSupport(const std::vector<vk::SurfaceFormatKHR>& formats);

    /// Selects the best available swapchain image format
    void FindPresentFormat();

    /// Selects the best available present mode
    void FindPresentMode();

    /// Sets the surface properties according to device capabilities
    void SetSurfaceProperties();

    /// gow3 (Mevlock 223765c9): true when the window is minimised and the surface has no pixels
    bool SurfaceHasNoPixels();

    /// Destroys current swapchain resources
    void Destroy();

    /// Performs creation of image views and framebuffers from the swapchain images
    void SetupImages();
    void CreateOffscreenImages();
    void SetupLatency();
    /// AMD Anti-Lag PRESENT stage: called immediately before vkQueuePresentKHR for a real game
    /// frame, with the same frameIndex as the preceding AntiLagInputStage, then advances it.
    void AntiLagPresentStage();

    /// Creates the image acquired and present ready semaphores
    void RefreshSemaphores();

private:
    const Instance& instance;
    const Frontend::WindowSDL& window;
    vk::SwapchainKHR swapchain{};
    vk::SurfaceKHR surface{};
    vk::SurfaceFormatKHR surface_format;
    vk::Format view_format;
    vk::PresentModeKHR present_mode;
    bool vsync = true; ///< the setting present_mode was chosen for
    vk::Extent2D extent;
    vk::SurfaceTransformFlagBitsKHR transform;
    vk::CompositeAlphaFlagBitsKHR composite_alpha;
    std::vector<vk::Image> images;
    std::vector<VmaAllocation> offscreen_allocations;
    std::vector<vk::ImageView> images_view;
    std::vector<vk::Semaphore> image_acquired;
    std::vector<vk::Semaphore> present_ready;
    std::vector<vk::Fence> acquire_fences; ///< gow3: AcquireNextImage waits on the CPU
    std::vector<u8> acquire_armed; ///< an acquire that took an image will signal the fence

public:
    /// gow3: acquires that waited over 2 ms for their image (the display's queue was full).
    std::atomic<u32> long_acquire_waits{0};

private:
    u32 width = 0;
    u32 height = 0;
    u32 image_count = 0;
    u32 image_index = 0;
    u32 frame_index = 0;
    bool needs_recreation = true;
    bool headless = false;
    bool surface_lost = false; ///< gow3: made again in Create (Mevlock 223765c9 M5)
    std::atomic<bool> needs_hdr{false};    // The output is an HDR10 swapchain
    std::atomic<bool> supports_hdr{false}; // SC supports HDR output now
    HdrRefresh::Policy hdr_refresh; ///< rising request or display event, not a timer
    std::atomic<bool> hdr_refresh_requested{false}; ///< set by RequestHdrRefresh (any thread)
    bool hdr_create_failed = false; ///< HDR10 swapchain creation was refused; wait for a state change
    PFN_vkSetHdrMetadataEXT set_hdr_metadata{};
    float hdr_metadata_peak{};
    PFN_vkSetLatencySleepModeNV set_latency_sleep_mode{};
    PFN_vkLatencySleepNV latency_sleep{};
    PFN_vkSetLatencyMarkerNV set_latency_marker{};
    vk::Semaphore latency_semaphore{};
    uint64_t latency_semaphore_value{};
    uint64_t latency_present_id{};
    std::mutex latency_mutex;
    std::atomic<bool> latency_mode_enabled{false};
    PFN_vkAntiLagUpdateAMD anti_lag_update{};
    std::mutex anti_lag_mutex;
    bool anti_lag_mode_on = false;
    bool anti_lag_input_sent = false;
    bool anti_lag_logged_stages = false;
    uint64_t anti_lag_frame_index{};
};

} // namespace Vulkan
