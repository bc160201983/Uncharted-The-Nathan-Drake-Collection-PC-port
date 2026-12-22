// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "gow3_settings.h"
#include "gow3_toggles.h"
#include "gow3_vrr.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/hdr_session.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"

namespace Vulkan {

static constexpr vk::SurfaceFormatKHR SURFACE_FORMAT_HDR = {
    .format = vk::Format::eA2B10G10R10UnormPack32,
    .colorSpace = vk::ColorSpaceKHR::eHdr10St2084EXT,
};

// gow3: the launcher sends the game's own size through the upscaling path at 1:1 when the ini
// has HDR on (GOW3_COMPOSITE_NATIVE, tools/probe_uncharted.py); it cannot see the display. Without
// HDR output that path only costs: the variables it set (GOW3_COMPOSITE_NATIVE_ENV) are removed
// before the renderer reads them (TemporalUpscaler, Gow3Settings::FixedRenderSession), so the
// session is the native one.
static void KeepNativeCompositeOnlyWithHdr(bool hdr_output) {
    if (!HdrSession::DropNativeComposite(std::getenv("GOW3_COMPOSITE_NATIVE"), hdr_output)) {
        return;
    }
    for (const std::string& name :
         HdrSession::NativeCompositeVariables(std::getenv("GOW3_COMPOSITE_NATIVE_ENV"))) {
#ifdef _WIN32
        _putenv_s(name.c_str(), "");
#else
        unsetenv(name.c_str());
#endif
    }
    std::printf("HDR: no HDR output (%s), the game's own size takes the native path\n",
                Gow3Settings::Get().hdr ? "the display does not offer HDR10" : "HDR is off");
    std::fflush(stdout);
}

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window_)
    : instance{instance_}, window{window_} {
    const char* headless_env = std::getenv("GOW3_HEADLESS");
    headless = headless_env && headless_env[0] == '1' && headless_env[1] == '\0';
    if (headless) {
        surface_format = {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
        std::printf("GPU: GOW3_HEADLESS=1: real offscreen rendering, no WSI surface or visible output\n");
    } else {
        surface = CreateSurface(instance.GetInstance(), window);
        FindPresentFormat();
        FindPresentMode();
    }
    const auto raw_device = static_cast<VkDevice>(instance.GetDevice());
    if (instance.IsHdrMetadataSupported()) {
        set_hdr_metadata = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(raw_device,
                                                             "vkSetHdrMetadataEXT"));
    }
    if (instance.IsLowLatency2Supported()) {
        set_latency_sleep_mode = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(raw_device,
                                                             "vkSetLatencySleepModeNV"));
        latency_sleep = reinterpret_cast<PFN_vkLatencySleepNV>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(raw_device, "vkLatencySleepNV"));
        set_latency_marker = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(raw_device,
                                                             "vkSetLatencyMarkerNV"));
        if (set_latency_sleep_mode && latency_sleep && set_latency_marker) {
            Gow3Settings::Get().reflex_supported = true;
            std::printf("Swapchain: NVIDIA Reflex low latency available (VK_NV_low_latency2)\n");
        } else {
            set_latency_sleep_mode = nullptr;
            latency_sleep = nullptr;
            set_latency_marker = nullptr;
            Gow3Settings::Get().reflex_supported = false;
        }
    }
    // gow3: AMD Anti-Lag (VK_AMD_anti_lag) is a device-level extension with no swapchain
    // resources. It is independent of NVIDIA Reflex and only offered when the driver exposes
    // both the extension and its antiLag feature (enabled in vk_instance.cpp). Resolve its
    // entry point once; the setting is disabled in the UI otherwise.
    if (instance.IsAntiLagSupported()) {
        anti_lag_update = reinterpret_cast<PFN_vkAntiLagUpdateAMD>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(raw_device, "vkAntiLagUpdateAMD"));
    }
    if (anti_lag_update) {
        Gow3Settings::Get().anti_lag_supported = true;
        std::printf("Swapchain: AMD Anti-Lag available (VK_AMD_anti_lag)\n");
    } else {
        Gow3Settings::Get().anti_lag_supported = false;
        std::printf("Swapchain: AMD Anti-Lag unavailable (VK_AMD_anti_lag not offered)\n");
    }
    std::fflush(stdout);
    // Headless sessions have no HDR output either (supports_hdr stays false).
    KeepNativeCompositeOnlyWithHdr(supports_hdr.load() && Gow3Settings::Get().hdr);

    Create(window.GetWidth(), window.GetHeight());
    ImGui::Core::Initialize(instance, window, image_count, surface_format.format);
}

Swapchain::~Swapchain() {
    SetAntiLagMode(false);
    Destroy();
    if (surface) instance.GetInstance().destroySurfaceKHR(surface);
}

void Swapchain::Create(u32 width_, u32 height_) {
    // gow3 (Mevlock 223765c9 C1): a window minimised between the presenter's size check and
    // the acquire has a 0x0 surface on Windows while the window thread still reports its old
    // size; a swapchain of that extent is invalid. Keep the old one until the surface has
    // pixels again (its acquires answer out of date, nothing is shown).
    if (!headless && swapchain && SurfaceHasNoPixels()) {
        needs_recreation = true;
        return;
    }
    width = width_;
    height = height_;
    needs_recreation = false;

    Destroy();
    // gow3 (Mevlock 223765c9 M5): a lost surface (a display unplugged, an HDMI re-handshake,
    // a driver reset of the display) is made again for the same window before the swapchain.
    if (!headless && surface_lost) {
        surface_lost = false;
        instance.GetInstance().destroySurfaceKHR(surface);
        surface = CreateSurface(instance.GetInstance(), window);
        std::printf("Swapchain: the window's surface was lost; made again\n");
        std::fflush(stdout);
    }
    // gow3 1 Nov 2026: the semaphores and fences are new and the image count may have shrunk
    // (frame_index indexed past image_acquired after such a recreate).
    image_index = frame_index = 0;

    if (headless) {
        ASSERT_MSG(width && height, "Offscreen rendering requires nonzero dimensions");
        extent = {width, height};
        CreateOffscreenImages();
        return;
    }

    SetSurfaceProperties();

    const std::array queue_family_indices = {
        instance.GetGraphicsQueueFamilyIndex(),
        instance.GetPresentQueueFamilyIndex(),
    };

    const bool exclusive = queue_family_indices[0] == queue_family_indices[1];
    const u32 queue_family_indices_count = exclusive ? 1u : 2u;
    const vk::SharingMode sharing_mode =
        exclusive ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent;
    const bool hdr_now = needs_hdr.load();
    const auto format = hdr_now ? SURFACE_FORMAT_HDR : surface_format;
    vk::SwapchainCreateInfoKHR swapchain_info = {
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment |
                      vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .imageSharingMode = sharing_mode,
        .queueFamilyIndexCount = queue_family_indices_count,
        .pQueueFamilyIndices = queue_family_indices.data(),
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = true,
        .oldSwapchain = nullptr,
    };
    VkSwapchainLatencyCreateInfoNV latency_info{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV,
        .pNext = nullptr,
        .latencyModeEnable = VK_TRUE,
    };
    if (!headless && instance.IsLowLatency2Supported() && set_latency_sleep_mode) {
        swapchain_info.pNext = &latency_info;
    }

    auto [swapchain_result, chain] = instance.GetDevice().createSwapchainKHR(swapchain_info);
    if (swapchain_result != vk::Result::eSuccess && needs_hdr.load()) {
        // Windows HDR can be switched off, a display swapped or the driver can refuse the HDR10
        // swapchain while the game runs: fall back to SDR output instead of aborting. Remember
        // the refusal until the surface stops offering HDR10, so a live HDR toggle cannot loop.
        std::printf("HDR: HDR10 swapchain creation failed (%s); falling back to SDR output\n",
                    vk::to_string(swapchain_result).c_str());
        std::fflush(stdout);
        needs_hdr.store(false);
        supports_hdr.store(false);
        hdr_create_failed = true;
        Gow3Settings::Get().hdr_supported = false;
        Create(width_, height_);
        return;
    }
    ASSERT_MSG(swapchain_result == vk::Result::eSuccess, "Failed to create swapchain: {}",
               vk::to_string(swapchain_result));
    swapchain = chain;

    SetupImages();
    RefreshSemaphores();
    SetupLatency();
    if (needs_hdr.load()) {
        UpdateHdrMetadata(float(Gow3Settings::Get().hdr_peak_nits.load()));
    }
}

bool Swapchain::SurfaceHasNoPixels() {
    const auto [result, capabilities] =
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    if (result == vk::Result::eErrorSurfaceLostKHR) {
        surface_lost = true; // made again in Create
        return false;
    }
    if (result != vk::Result::eSuccess) {
        return false; // SetSurfaceProperties reports it
    }
    const vk::Extent2D current = capabilities.currentExtent;
    return current.width != std::numeric_limits<u32>::max() &&
           (current.width == 0 || current.height == 0);
}

void Swapchain::Recreate(u32 width_, u32 height_) {
    LOG_DEBUG(Render_Vulkan, "Recreate the swapchain: width={} height={} HDR={}", width_, height_,
              needs_hdr.load());
    // gow3: how often (a capture hook such as OBS's sets itself up per swapchain).
    static u32 recreations = 0;
    static auto last = std::chrono::steady_clock::now();
    ++recreations;
    if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds(5)) {
        std::printf("Swapchain: %u recreations (5 s), now %ux%u (was %ux%u)\n", recreations, width_,
                    height_, width, height);
        std::fflush(stdout);
        recreations = 0;
        last = now;
    }
    Create(width_, height_);
}

void Swapchain::SetHDR(bool hdr) {
    if (headless) return; // Diagnostic target is SDR RGBA8.
    // Do not query the surface formats on a timer here: this runs on the present thread before
    // every frame, and the WSI query can stall long enough to miss a display refresh (0.9.0's
    // 500 ms poll produced a frametime spike every ~30 frames at 60 FPS, regardless of any
    // setting). Query only when HDR is first requested or after a real display/HDR state change.
    const bool force_refresh = hdr_refresh_requested.exchange(false, std::memory_order_acq_rel);
    if (hdr_refresh.ShouldQuery(hdr, force_refresh)) {
        RefreshHdrSupport();
    }
    if (!supports_hdr.load() || !EmulatorSettings.IsHdrAllowed()) {
        hdr = false;
    }
    if (needs_hdr.load() == hdr) {
        return;
    }

    needs_hdr.store(hdr);
    Gow3Settings::Get().hdr_supported = supports_hdr.load();
    // Recreate's Destroy waits for idle while excluding concurrent queue submissions.
    Recreate(width, height);
    // Create() falls back to SDR when the HDR10 swapchain cannot be created.
    ImGui::Core::OnSurfaceFormatChange(needs_hdr.load() ? SURFACE_FORMAT_HDR.format
                                                        : surface_format.format);
    Gow3Settings::Get().hdr_supported = supports_hdr.load();
    std::printf("HDR: output %s\n", needs_hdr.load() ? "HDR10 (Rec. 2020 PQ)" : "SDR");
    std::fflush(stdout);
}

bool Swapchain::AcquireNextImage() {
    if (headless) return true; // Presenter synchronously finishes each offscreen submission.
    vk::Device device = instance.GetDevice();
    vk::Result result;
    // gow3 1 Nov 2026 (user: Uncharted 1 jerky at 75 FPS on a 75 Hz monitor): the image is
    // waited for here, on the present thread, before the frame's copy into it is submitted.
    // Before, only the copy's semaphore waited for it: with the display's queue full the
    // graphics queue stalled behind that copy until the display let an image go, the game's
    // next frame of GPU work with it, and its end-of-pipe interrupts came two at once (the game
    // then ran two frames back to back and skipped a vblank). Waiting on the CPU keeps the
    // game's GPU work flowing, and the presentation waits it causes show up where the display
    // queue drain sees them (VideoOutDriver::PresentThread). GOW3_ACQUIRE_FENCE=0: semaphore only.
    static const bool fence_wait = [] {
        const char* env = std::getenv("GOW3_ACQUIRE_FENCE");
        return !(env && env[0] == '0');
    }();
    vk::Fence fence{};
    if (fence_wait && frame_index < acquire_fences.size()) {
        // Only an acquire that took an image signals its fence (a failed one leaves it as it
        // was), so only such a fence is waited for before its reset. One still not signaled
        // after the wait is left to its signal and replaced (a reset or destroy would be invalid).
        if (acquire_armed[frame_index]) {
            if (device.waitForFences(acquire_fences[frame_index], VK_TRUE, 1'000'000'000ULL) ==
                vk::Result::eTimeout) {
                auto [create_result, created] = device.createFence({});
                if (create_result == vk::Result::eSuccess) {
                    acquire_fences[frame_index] = created;
                }
            }
            acquire_armed[frame_index] = 0;
        }
        fence = acquire_fences[frame_index];
        (void)device.resetFences(fence);
    }
    {
        Gow3Stats::WaitTimer timer{Gow3Stats::acquire_ns};
        result = device.acquireNextImageKHR(swapchain, std::numeric_limits<u64>::max(),
                                            image_acquired[frame_index], fence, &image_index);
        if (fence && (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR)) {
            // Bounded: a display that never lets the image go must not stop presenting (the
            // copy's semaphore still orders the GPU side).
            const auto wait_start = std::chrono::steady_clock::now();
            acquire_armed[frame_index] =
                device.waitForFences(fence, VK_TRUE, 200'000'000ULL) != vk::Result::eSuccess;
            if (std::chrono::steady_clock::now() - wait_start > std::chrono::milliseconds(2)) {
                long_acquire_waits.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    switch (result) {
    case vk::Result::eSuccess:
        break;
    case vk::Result::eErrorSurfaceLostKHR:
        // gow3 (Mevlock 223765c9 M5): the surface itself is gone; Create makes it again.
        surface_lost = true;
        needs_recreation = true;
        break;
    case vk::Result::eSuboptimalKHR:
    case vk::Result::eErrorOutOfDateKHR:
    case vk::Result::eErrorUnknown:
        needs_recreation = true;
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Swapchain acquire returned unknown result {}",
                     vk::to_string(result));
        UNREACHABLE();
        break;
    }

    return !needs_recreation;
}

bool Swapchain::Present(bool latency_frame, bool generated) {
    if (headless) {
        image_index = (image_index + 1) % image_count;
        frame_index = image_index;
        return true;
    }
    const vk::PresentInfoKHR present_info = {
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };

    // Generated frames belong to the real frame that follows them: same latency frame id,
    // OUT_OF_BAND_PRESENT markers, and no advance of the id until the real present.
    const auto plan = LatencyMarkers::PlanPresent(
        latency_present_id, generated ? LatencyMarkers::PresentKind::Generated
                                      : LatencyMarkers::PresentKind::Real);
    latency_present_id = plan.last_frame_id;
    const uint64_t present_id = plan.frame_id;
    if (set_latency_marker && latency_mode_enabled.load(std::memory_order_relaxed)) {
        const VkSetLatencyMarkerInfoNV marker{
            .sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV,
            .pNext = nullptr,
            .presentID = present_id,
            .marker = plan.out_of_band ? VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV
                                       : VK_LATENCY_MARKER_PRESENT_START_NV,
        };
        set_latency_marker(static_cast<VkDevice>(instance.GetDevice()),
                           static_cast<VkSwapchainKHR>(swapchain), &marker);
    }
    // gow3: AMD Anti-Lag PRESENT stage, immediately before vkQueuePresentKHR, with the same
    // frameIndex the input hook sent before the game sampled input for this frame.
    if (latency_frame && !generated) {
        AntiLagPresentStage();
    }
    vk::Result result;
    {
        Gow3Stats::WaitTimer timer{Gow3Stats::present_ns};
        result = instance.GetPresentQueue().presentKHR(present_info);
    }
    if (set_latency_marker && latency_mode_enabled.load(std::memory_order_relaxed)) {
        const VkSetLatencyMarkerInfoNV marker{
            .sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV,
            .pNext = nullptr,
            .presentID = present_id,
            .marker = plan.out_of_band ? VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_END_NV
                                       : VK_LATENCY_MARKER_PRESENT_END_NV,
        };
        set_latency_marker(static_cast<VkDevice>(instance.GetDevice()),
                           static_cast<VkSwapchainKHR>(swapchain), &marker);
    }
    if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR ||
        result == vk::Result::eErrorSurfaceLostKHR) {
        if (result == vk::Result::eErrorSurfaceLostKHR) {
            // gow3 (Mevlock 223765c9 M5): as the acquire treats it: the surface and the
            // swapchain are made again (it ended the game before).
            surface_lost = true;
        }
        needs_recreation = true;
    } else {
        ASSERT_MSG(result == vk::Result::eSuccess, "Swapchain presentation failed: {}",
                   vk::to_string(result));
    }

    frame_index = (frame_index + 1) % image_count;

    return !needs_recreation;
}

bool Swapchain::DetectHdrSupport(const std::vector<vk::SurfaceFormatKHR>& formats) {
    // Check if the device supports HDR formats. Here we care of Rec.2020 PQ only as it is expected
    // game output. Other variants as e.g. linear Rec.2020 will require additional color space
    // rotation
    bool supported =
        HdrSession::HasHdr10Format(formats, SURFACE_FORMAT_HDR.format,
                                   SURFACE_FORMAT_HDR.colorSpace);
    // Also make sure that user allowed us to use HDR
    supported &= EmulatorSettings.IsHdrAllowed();
    // gow3: hybrid laptops present the dGPU's swapchain through the iGPU that owns the display.
    // The selected dGPU then lists no HDR10 surface format (it has no display output of its
    // own), while the display GPU does; the dGPU still accepts an HDR10 swapchain and presents
    // it through the display GPU. Treat HDR as available when another physical device on this
    // instance offers HDR10 on the surface and the selected GPU has the 10-bit format.
    if (!supported && EmulatorSettings.IsHdrAllowed() &&
        std::ranges::any_of(formats, [](const vk::SurfaceFormatKHR& format) {
            return format.format == SURFACE_FORMAT_HDR.format;
        })) {
        const vk::PhysicalDevice selected = instance.GetPhysicalDevice();
        for (const vk::PhysicalDevice physical : instance.GetPhysicalDevices()) {
            if (physical == selected) {
                continue;
            }
            bool can_present = false;
            const auto families = physical.getQueueFamilyProperties();
            for (u32 family = 0; family < families.size(); ++family) {
                const auto [support_result, supported_here] =
                    physical.getSurfaceSupportKHR(family, surface);
                if (support_result == vk::Result::eSuccess && supported_here) {
                    can_present = true;
                    break;
                }
            }
            if (!can_present) {
                continue;
            }
            const auto [other_result, other_formats] = physical.getSurfaceFormatsKHR(surface);
            if (other_result != vk::Result::eSuccess) {
                continue;
            }
            if (HdrSession::HasHdr10Format(other_formats, SURFACE_FORMAT_HDR.format,
                                           SURFACE_FORMAT_HDR.colorSpace)) {
                supported = true;
                static std::once_flag hybrid_log;
                std::call_once(hybrid_log, [&] {
                    std::printf(
                        "Swapchain: HDR10 offered by the display GPU %s; %s presents through it\n",
                        physical.getProperties().deviceName.data(),
                        selected.getProperties().deviceName.data());
                    std::fflush(stdout);
                });
                break;
            }
        }
    }
    return supported;
}

bool Swapchain::RefreshHdrSupport() {
    if (headless || !surface) {
        supports_hdr.store(false);
        Gow3Settings::Get().hdr_supported = false;
        return false;
    }
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    if (formats_result != vk::Result::eSuccess) {
        return supports_hdr.load();
    }
    const bool offered = DetectHdrSupport(formats);
    // A refused HDR10 swapchain is not retried until the surface stops offering HDR10 and comes
    // back (Windows HDR switched off and on): avoids a create-failure loop every refresh.
    if (!offered) {
        hdr_create_failed = false;
    }
    const bool supported = offered && !hdr_create_failed;
    const bool before = supports_hdr.exchange(supported);
    Gow3Settings::Get().hdr_supported = supported;
    if (supported != before) {
        std::printf("Swapchain: HDR10 output %s%s\n", supported ? "available" : "unavailable",
                    offered && hdr_create_failed ? " (the HDR10 swapchain was refused)" : "");
        std::fflush(stdout);
    }
    return supported;
}

void Swapchain::FindPresentFormat() {
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    ASSERT_MSG(formats_result == vk::Result::eSuccess, "Failed to query surface formats: {}",
               vk::to_string(formats_result));

    supports_hdr.store(DetectHdrSupport(formats));
    Gow3Settings::Get().hdr_supported = supports_hdr.load();

    // If there is a single undefined surface format, the device doesn't care, so we'll just use
    // RGBA sRGB.
    if (formats[0].format == vk::Format::eUndefined) {
        surface_format.format = vk::Format::eR8G8B8A8Unorm;
        surface_format.colorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
        return;
    }

    // Try to find a suitable format: sRGB nonlinear first (HdrSession::PickSdrFormat).
    if (const auto* sformat = HdrSession::PickSdrFormat<vk::SurfaceFormatKHR>(
            formats, {vk::Format::eR8G8B8A8Unorm, vk::Format::eB8G8R8A8Unorm},
            vk::ColorSpaceKHR::eSrgbNonlinear)) {
        surface_format = *sformat;
        return;
    }

    UNREACHABLE_MSG("Unable to find required swapchain format!");
}

void Swapchain::FindPresentMode() {
    const auto [modes_result, modes] =
        instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    if (modes_result != vk::Result::eSuccess) {
        LOG_ERROR(Render, "Failed to query available present modes, falling back to Fifo as "
                          "guaranteed supported option.");
        present_mode = vk::PresentModeKHR::eFifo;
        Gow3Settings::Get().flip_mode = Gow3Vrr::FlipFifo;
        return;
    }

    // gow3: VSync on is Fifo (no tearing, waits for the display); off is Mailbox when the
    // driver has it, else Immediate (tearing allowed), else Fifo.
    // VRR optimization locks VSync on (Special K's sync_interval_clamp = 1): a VRR monitor
    // must stay in its VRR presentation path, so VSync off cannot be selected while it is on.
    auto& settings = Gow3Settings::Get();
    const bool user_vsync = settings.vsync.load();
    vsync = Gow3Vrr::EffectiveVsync(user_vsync, settings.vrr.load() && Gow3Vrr::DisplaySupportsVrr());
    const auto has = [&](vk::PresentModeKHR mode) { return std::ranges::find(modes, mode) != modes.cend(); };
    present_mode = vsync ? vk::PresentModeKHR::eFifo
                   : has(vk::PresentModeKHR::eMailbox) ? vk::PresentModeKHR::eMailbox
                   : has(vk::PresentModeKHR::eImmediate) ? vk::PresentModeKHR::eImmediate
                                                         : vk::PresentModeKHR::eFifo;
    // Flip-mode detection: the chosen Vulkan WSI present mode is the Windows flip-model path;
    // remember which one the overlay reports (FIFO/Mailbox/Immediate).
    const int flip = present_mode == vk::PresentModeKHR::eFifo      ? Gow3Vrr::FlipFifo
                     : present_mode == vk::PresentModeKHR::eMailbox ? Gow3Vrr::FlipMailbox
                     : present_mode == vk::PresentModeKHR::eImmediate ? Gow3Vrr::FlipImmediate
                                                                      : Gow3Vrr::FlipUnknown;
    settings.flip_mode = flip;
    std::printf("Swapchain: VSync %s (%s%s), flip mode %s\n", vsync ? "on" : "off",
                vk::to_string(present_mode).c_str(),
                !user_vsync && vsync ? ", locked on by VRR" : "",
                Gow3Vrr::FlipModeName(flip));
}

void Swapchain::UpdateVsync() {
    if (headless) return;
    const auto& settings = Gow3Settings::Get();
    if (Gow3Vrr::EffectiveVsync(settings.vsync.load(),
                                settings.vrr.load() && Gow3Vrr::DisplaySupportsVrr()) == vsync) {
        return;
    }
    FindPresentMode();
    Recreate(width, height);
}

void Swapchain::SetSurfaceProperties() {
    const auto [capabilities_result, capabilities] =
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    if (capabilities_result != vk::Result::eSuccess) {
        // Capture the actual WSI failure boundary before aborting. This is
        // diagnostic only: no retry, window mutation, or fallback capability.
        const auto [support_result, supported] = instance.GetPhysicalDevice().getSurfaceSupportKHR(
            instance.GetPresentQueueFamilyIndex(), surface);
        std::fprintf(stderr, "WSI failure: capabilities=%s present_support=%s/%u queue=%u\n",
                     vk::to_string(capabilities_result).c_str(),
                     vk::to_string(support_result).c_str(), static_cast<unsigned>(supported),
                     instance.GetPresentQueueFamilyIndex());
#ifdef _WIN32
        const auto hwnd = static_cast<HWND>(window.GetWindowInfo().render_surface);
        DWORD owner_pid = 0;
        const DWORD owner_tid = GetWindowThreadProcessId(hwnd, &owner_pid);
        RECT client{}, outer{};
        const BOOL client_ok = GetClientRect(hwnd, &client);
        const BOOL outer_ok = GetWindowRect(hwnd, &outer);
        const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
        MONITORINFO monitor_info{};
        monitor_info.cbSize = sizeof(monitor_info);
        const BOOL monitor_ok = GetMonitorInfoW(monitor, &monitor_info);
        STARTUPINFOW startup_info{};
        startup_info.cb = sizeof(startup_info);
        GetStartupInfoW(&startup_info);
        std::fprintf(stderr,
                     "WSI Win32: hwnd=%p valid=%d visible=%d iconic=%d owner=%lu/%lu caller=%lu/%lu "
                     "client=%d:%ld,%ld,%ld,%ld outer=%d:%ld,%ld,%ld,%ld "
                     "monitor=%p valid=%d remote=%d style=%llx exstyle=%llx startup_flags=%lx startup_show=%u\n",
                     static_cast<void*>(hwnd), IsWindow(hwnd), IsWindowVisible(hwnd), IsIconic(hwnd),
                     owner_pid, owner_tid, GetCurrentProcessId(), GetCurrentThreadId(),
                     client_ok, client.left, client.top, client.right, client.bottom,
                     outer_ok, outer.left, outer.top, outer.right, outer.bottom,
                     static_cast<void*>(monitor), monitor_ok, GetSystemMetrics(SM_REMOTESESSION),
                     static_cast<unsigned long long>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                     static_cast<unsigned long long>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)),
                     startup_info.dwFlags, static_cast<unsigned>(startup_info.wShowWindow));
#endif
        std::fflush(stderr);
    }
    ASSERT_MSG(capabilities_result == vk::Result::eSuccess,
               "Failed to query surface capabilities: {}", vk::to_string(capabilities_result));

    extent = capabilities.currentExtent;
    if (capabilities.currentExtent.width == std::numeric_limits<u32>::max()) {
        extent.width = std::max(capabilities.minImageExtent.width,
                                std::min(capabilities.maxImageExtent.width, width));
        extent.height = std::max(capabilities.minImageExtent.height,
                                 std::min(capabilities.maxImageExtent.height, height));
    }

    // Select number of images in swap chain, we prefer one buffer in the background to work on
    image_count = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) {
        image_count = std::min(image_count, capabilities.maxImageCount);
    }

    // Prefer identity transform if possible
    transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    if (!(capabilities.supportedTransforms & transform)) {
        transform = capabilities.currentTransform;
    }

    // Opaque is not supported everywhere.
    composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    if (!(capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque)) {
        composite_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;
    }
}

void Swapchain::Destroy() {
    std::scoped_lock latency_lock{latency_mutex};
    vk::Device device = instance.GetDevice();
    // vkDeviceWaitIdle requires host synchronization with queue submissions. The game
    // scheduler can submit on another thread while the presentation thread resizes.
    std::scoped_lock submit_lock{Scheduler::submit_mutex};
    const auto wait_result = device.waitIdle();
    if (wait_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for device to become idle: {}",
                    vk::to_string(wait_result));
    }

    for (auto& image_view : images_view) {
        device.destroyImageView(image_view);
    }
    images_view.clear();

    for (size_t i = 0; i < offscreen_allocations.size(); ++i) {
        vmaDestroyImage(instance.GetAllocator(), images[i], offscreen_allocations[i]);
    }
    offscreen_allocations.clear();
    images.clear();

    if (swapchain) {
        device.destroySwapchainKHR(swapchain);
        swapchain = nullptr;
    }
    if (latency_semaphore) {
        device.destroySemaphore(latency_semaphore);
        latency_semaphore = nullptr;
    }
    latency_semaphore_value = 0;
    hdr_metadata_peak = 0.0f;
    latency_mode_enabled = false;

    for (const auto& sem : image_acquired) {
        device.destroySemaphore(sem);
    }
    for (const auto& sem : present_ready) {
        device.destroySemaphore(sem);
    }

    image_acquired.clear();
    present_ready.clear();

    for (size_t i = 0; i < acquire_fences.size(); ++i) {
        // The presentation engine signals them, not a queue: waitIdle does not cover them. A
        // fence whose signal still has not come is left alone (destroying it would be invalid).
        if (i < acquire_armed.size() && acquire_armed[i] &&
            device.waitForFences(acquire_fences[i], VK_TRUE, 100'000'000ULL) != vk::Result::eSuccess) {
            continue;
        }
        device.destroyFence(acquire_fences[i]);
    }
    acquire_fences.clear();
    acquire_armed.clear();
}

void Swapchain::SetupLatency() {
    if (headless || !swapchain || !set_latency_sleep_mode || !latency_sleep ||
        !set_latency_marker) {
        return;
    }
    std::scoped_lock latency_lock{latency_mutex};
    const vk::Device device = instance.GetDevice();
    const vk::SemaphoreTypeCreateInfo timeline{
        .semaphoreType = vk::SemaphoreType::eTimeline,
        .initialValue = 0,
    };
    const auto [result, semaphore] =
        device.createSemaphore(vk::SemaphoreCreateInfo{.pNext = &timeline});
    if (result != vk::Result::eSuccess) {
        std::printf("Reflex: could not create the latency sleep semaphore\n");
        Gow3Settings::Get().reflex_supported = false;
        return;
    }
    latency_semaphore = semaphore;
    latency_semaphore_value = 0;
    const bool active = Gow3Settings::ReflexActive();
    const VkLatencySleepModeInfoNV mode{
        .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV,
        .pNext = nullptr,
        .lowLatencyMode = active ? VK_TRUE : VK_FALSE,
        .lowLatencyBoost = VK_FALSE,
        .minimumIntervalUs = 0,
    };
    if (set_latency_sleep_mode(static_cast<VkDevice>(device),
                               static_cast<VkSwapchainKHR>(swapchain), &mode) != VK_SUCCESS) {
        std::printf("Reflex: vkSetLatencySleepModeNV failed; low latency off\n");
        if (active) {
            device.destroySemaphore(latency_semaphore);
            latency_semaphore = nullptr;
        }
        latency_mode_enabled = false;
        Gow3Settings::Get().reflex_supported = false;
        return;
    }
    latency_mode_enabled = active;
}

void Swapchain::SetLatencyMode(bool enabled) {
    if (headless || !swapchain || !set_latency_sleep_mode || !latency_sleep || !latency_semaphore) {
        return;
    }
    std::scoped_lock latency_lock{latency_mutex};
    if (enabled == latency_mode_enabled) {
        return;
    }
    const VkLatencySleepModeInfoNV mode{
        .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV,
        .pNext = nullptr,
        .lowLatencyMode = enabled ? VK_TRUE : VK_FALSE,
        .lowLatencyBoost = VK_FALSE,
        .minimumIntervalUs = 0,
    };
    if (set_latency_sleep_mode(static_cast<VkDevice>(instance.GetDevice()),
                               static_cast<VkSwapchainKHR>(swapchain), &mode) != VK_SUCCESS) {
        static bool logged_mode_failure = false;
        if (!logged_mode_failure) {
            logged_mode_failure = true;
            std::printf("Reflex: vkSetLatencySleepModeNV failed; low latency unavailable\n");
        }
        Gow3Settings::Get().reflex_supported = false;
        latency_mode_enabled = false;
        return;
    }
    latency_mode_enabled = enabled;
    std::printf("Reflex: low latency %s\n", enabled ? "on" : "off");
    std::fflush(stdout);
}

void Swapchain::LatencySleep() {
    if (!latency_sleep || !latency_semaphore || !latency_mode_enabled) {
        return;
    }
    std::scoped_lock latency_lock{latency_mutex};
    if (!latency_sleep || !latency_semaphore || !latency_mode_enabled || headless || !swapchain) {
        return;
    }
    const uint64_t value = ++latency_semaphore_value;
    const VkLatencySleepInfoNV sleep{
        .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV,
        .pNext = nullptr,
        .signalSemaphore = static_cast<VkSemaphore>(latency_semaphore),
        .value = value,
    };
    const VkDevice device = static_cast<VkDevice>(instance.GetDevice());
    if (latency_sleep(device, static_cast<VkSwapchainKHR>(swapchain), &sleep) != VK_SUCCESS) {
        static bool logged_sleep_failure = false;
        if (!logged_sleep_failure) {
            logged_sleep_failure = true;
            std::printf("Reflex: vkLatencySleepNV failed\n");
        }
        return;
    }
    const vk::SemaphoreWaitInfo wait{
        .flags = {},
        .semaphoreCount = 1,
        .pSemaphores = &latency_semaphore,
        .pValues = &value,
    };
    // The driver signals when the next frame should start; bounded so a driver that never
    // signals cannot freeze the game.
    const auto wait_start = std::chrono::steady_clock::now();
    const auto wait_result = instance.GetDevice().waitSemaphores(wait, 1'000'000'000ULL);
    static bool logged_active = false;
    if (!logged_active) {
        logged_active = true;
        std::printf("Reflex: latency sleep active (input gating)\n");
        std::fflush(stdout);
    }
    static const bool trace = [] {
        const char* env = std::getenv("GOW3_REFLEX_TRACE");
        return env && env[0] == '1';
    }();
    if (trace) {
        static u64 calls = 0, total_us = 0, max_us = 0;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - wait_start)
                            .count();
        ++calls;
        total_us += u64(us);
        max_us = std::max(max_us, u64(us));
        if (calls % 120 == 0) {
            std::printf("Reflex: %llu sleeps, avg wait %.2f ms, max %.2f ms, last result %s\n",
                        static_cast<unsigned long long>(calls), double(total_us) / double(calls) / 1000.0,
                        double(max_us) / 1000.0, vk::to_string(wait_result).c_str());
            std::fflush(stdout);
        }
    }
}

void Swapchain::SetAntiLagMode(bool enabled) {
    if (headless || !anti_lag_update) {
        return;
    }
    std::scoped_lock lock{anti_lag_mutex};
    if (enabled == anti_lag_mode_on) {
        return;
    }
    // Mode changes carry no presentation stage; the per-frame calls carry INPUT/PRESENT.
    const VkAntiLagDataAMD data{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD,
        .pNext = nullptr,
        .mode = enabled ? VK_ANTI_LAG_MODE_ON_AMD : VK_ANTI_LAG_MODE_OFF_AMD,
        .maxFPS = 0, // the game's own FPS limit / present mode paces frames
        .pPresentationInfo = nullptr,
    };
    anti_lag_update(static_cast<VkDevice>(instance.GetDevice()), &data);
    anti_lag_mode_on = enabled;
    anti_lag_input_sent = false;
    std::printf("Anti-Lag: AMD Anti-Lag %s\n", enabled ? "on" : "off");
    std::fflush(stdout);
}

void Swapchain::AntiLagInputStage() {
    if (headless || !anti_lag_update) {
        return;
    }
    std::scoped_lock lock{anti_lag_mutex};
    if (!anti_lag_mode_on || anti_lag_input_sent) {
        return;
    }
    const VkAntiLagPresentationInfoAMD presentation{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD,
        .pNext = nullptr,
        .stage = VK_ANTI_LAG_STAGE_INPUT_AMD,
        .frameIndex = anti_lag_frame_index,
    };
    const VkAntiLagDataAMD data{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD,
        .pNext = nullptr,
        .mode = VK_ANTI_LAG_MODE_ON_AMD,
        .maxFPS = 0,
        .pPresentationInfo = &presentation,
    };
    anti_lag_update(static_cast<VkDevice>(instance.GetDevice()), &data);
    anti_lag_input_sent = true;
}

void Swapchain::AntiLagPresentStage() {
    if (headless || !anti_lag_update) {
        return;
    }
    std::scoped_lock lock{anti_lag_mutex};
    if (!anti_lag_mode_on || !anti_lag_input_sent) {
        return;
    }
    const uint64_t frame_index = anti_lag_frame_index;
    const VkAntiLagPresentationInfoAMD presentation{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD,
        .pNext = nullptr,
        .stage = VK_ANTI_LAG_STAGE_PRESENT_AMD,
        .frameIndex = frame_index,
    };
    const VkAntiLagDataAMD data{
        .sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD,
        .pNext = nullptr,
        .mode = VK_ANTI_LAG_MODE_ON_AMD,
        .maxFPS = 0,
        .pPresentationInfo = &presentation,
    };
    anti_lag_update(static_cast<VkDevice>(instance.GetDevice()), &data);
    anti_lag_input_sent = false;
    ++anti_lag_frame_index;
    if (!anti_lag_logged_stages) {
        anti_lag_logged_stages = true;
        std::printf("Anti-Lag: input/present stages active (frameIndex %llu)\n",
                    static_cast<unsigned long long>(frame_index));
        std::fflush(stdout);
    }
}

void Swapchain::UpdateHdrMetadata(float peak_nits) {
    if (!swapchain ||
        !HdrSession::HdrMetadataNeeded(needs_hdr.load(), set_hdr_metadata != nullptr, peak_nits,
                                       hdr_metadata_peak)) {
        return;
    }
    VkHdrMetadataEXT metadata{};
    metadata.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
    metadata.displayPrimaryRed = {0.708f, 0.292f};   // Rec. 2020
    metadata.displayPrimaryGreen = {0.170f, 0.797f};
    metadata.displayPrimaryBlue = {0.131f, 0.046f};
    metadata.whitePoint = {0.3127f, 0.3290f};        // D65
    metadata.maxLuminance = peak_nits;
    metadata.minLuminance = 0.0f;
    metadata.maxContentLightLevel = peak_nits;
    metadata.maxFrameAverageLightLevel = peak_nits * 0.5f;
    const VkSwapchainKHR raw_swapchain = static_cast<VkSwapchainKHR>(swapchain);
    set_hdr_metadata(static_cast<VkDevice>(instance.GetDevice()), 1, &raw_swapchain, &metadata);
    static bool logged_metadata = false;
    if (!logged_metadata) {
        logged_metadata = true;
        std::printf("HDR: VK_EXT_hdr_metadata set (peak %.0f nits, Rec.2020 D65 PQ)\n", peak_nits);
    }
    hdr_metadata_peak = peak_nits;
}

void Swapchain::CreateOffscreenImages() {
    const auto device = instance.GetDevice();
    image_count = 3;
    image_index = frame_index = 0;
    images.resize(image_count);
    images_view.resize(image_count);
    offscreen_allocations.resize(image_count);
    const VkImageCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const VmaAllocationCreateInfo allocation_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < image_count; ++i) {
        VkImage image{};
        const auto result = vmaCreateImage(instance.GetAllocator(), &ci, &allocation_info,
                                           &image, &offscreen_allocations[i], nullptr);
        ASSERT_MSG(result == VK_SUCCESS, "Failed to allocate offscreen image: {}", int(result));
        images[i] = image;
        const auto [view_result, view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = surface_format.format,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1, .layerCount = 1},
        });
        ASSERT_MSG(view_result == vk::Result::eSuccess, "Failed to create offscreen view: {}",
                   vk::to_string(view_result));
        images_view[i] = view;
        SetObjectName(device, images[i], "Headless diagnostic image {}", i);
    }
}

void Swapchain::RefreshSemaphores() {
    const vk::Device device = instance.GetDevice();
    image_acquired.resize(image_count);
    present_ready.resize(image_count);

    for (vk::Semaphore& semaphore : image_acquired) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create image acquired semaphore: {}",
                   vk::to_string(semaphore_result));
        semaphore = sem;
    }
    for (vk::Semaphore& semaphore : present_ready) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create present ready semaphore: {}", vk::to_string(semaphore_result));
        semaphore = sem;
    }

    acquire_fences.resize(image_count);
    acquire_armed.assign(image_count, 0);
    for (vk::Fence& fence : acquire_fences) {
        auto [fence_result, created] = device.createFence({});
        ASSERT_MSG(fence_result == vk::Result::eSuccess, "Failed to create image acquired fence: {}",
                   vk::to_string(fence_result));
        fence = created;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, image_acquired[i], "Swapchain Semaphore: image_acquired {}", i);
        SetObjectName(device, present_ready[i], "Swapchain Semaphore: present_ready {}", i);
    }
}

void Swapchain::SetupImages() {
    vk::Device device = instance.GetDevice();
    auto [images_result, imgs] = device.getSwapchainImagesKHR(swapchain);
    ASSERT_MSG(images_result == vk::Result::eSuccess, "Failed to create swapchain images: {}",
               vk::to_string(images_result));
    images = std::move(imgs);
    image_count = static_cast<u32>(images.size());
    images_view.resize(image_count);
    for (u32 i = 0; i < image_count; ++i) {
        if (images_view[i]) {
            device.destroyImageView(images_view[i]);
        }
        auto [im_view_result, im_view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = needs_hdr.load() ? SURFACE_FORMAT_HDR.format : surface_format.format,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .levelCount = 1,
                    .layerCount = 1,
                },
        });
        ASSERT_MSG(im_view_result == vk::Result::eSuccess, "Failed to create image view: {}",
                   vk::to_string(im_view_result));
        images_view[i] = im_view;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, images[i], "Swapchain Image {}", i);
        SetObjectName(device, images_view[i], "Swapchain ImageView {}", i);
    }
}

} // namespace Vulkan
