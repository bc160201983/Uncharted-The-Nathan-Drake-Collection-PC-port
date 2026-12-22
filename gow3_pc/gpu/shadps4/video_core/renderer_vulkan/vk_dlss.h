// SPDX-FileCopyrightText: Copyright 2026 IFreemz, gow3 contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// gow3: NVIDIA DLSS Super Resolution through the optional gow3_dlss.dll bridge (gpu/
// dlss_bridge, MIT), loaded at run time from next to gow3-probe.exe together with NVIDIA's
// nvngx_dlss.dll. The port itself contains no NVIDIA code; without the DLLs, on other GPUs or
// with GOW3_DLSS=0 nothing changes. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR
// (vk_dlss_ngx).

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Dlss {
public:
    /// The process-wide instance, or null when the DLLs are absent or GOW3_DLSS=0.
    static Dlss* Get();
    ~Dlss();

    /// Instance and device creation: adds what NGX needs (or disables DLSS when it is missing).
    void AppendInstanceExtensions(std::vector<const char*>& enabled);
    void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                std::vector<const char*>& enabled);
    /// After the device exists.
    void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
    void Shutdown();

    [[nodiscard]] bool Available() const;
    /// Why DLSS cannot run on this system (empty when it can, or before device creation).
    [[nodiscard]] std::string Problem() const;
    /// Installed nvngx_dlss.dll is version 310.x (DLSS 4.5).
    [[nodiscard]] bool IsDlss45() const;
    /// Installed nvngx_dlss.dll file version (e.g. "310.9.16"), or empty when unknown.
    [[nodiscard]] std::string LibraryVersion() const;

    struct Resource {
        vk::Image image;
        vk::ImageView view;
        vk::Format format;
        vk::ImageAspectFlags aspect;
        u32 width, height;
    };
    struct FeatureDesc {
        u32 input_width, input_height, output_width, output_height;
        int quality;
        bool hdr;
        /// NVSDK_NGX_DLSS_Hint_Render_Preset value (0 = driver default).
        u32 preset = 0;
        bool operator==(const FeatureDesc&) const = default;
    };
    struct Frame {
        Resource color, depth, motion, output;
        float jitter_x, jitter_y;
        bool reset;
        float frame_ms;
        float sharpness;
    };

    /// DLSS quality mode for an output/render size ratio (0 DLAA .. 4 Ultra Performance).
    static int QualityForScale(float scale);
    [[nodiscard]] bool HasFeature(const FeatureDesc& desc) const;
    /// Records the feature creation. The GPU must be done with the previous one.
    bool CreateFeature(vk::CommandBuffer command, const FeatureDesc& desc);
    bool Evaluate(vk::CommandBuffer command, const Frame& frame);
    void ReleaseFeature();

    /// DLSS Frame Generation (nvngx_dlssg.dll, RTX 40/50): intermediate frames between the
    /// final display-ready frames.
    struct FrameGenDesc {
        u32 width, height;
        u32 render_width, render_height;
        vk::Format format;
        u32 multi_frame_count; // generated frames per rendered frame: N+1 x (1=2x, 5=6x, ...)
        /// DLSS-G User Interface Recomposition: generated frames are recomposed from the
        /// `hudless` scene colour plus `ui_alpha` coverage; the final `color` stays the real
        /// backbuffer. Included in operator== so switching UIR on/off recreates the feature.
        bool ui_recomposition = false;
        bool operator==(const FrameGenDesc&) const = default;
    };
    struct FrameGenCamera {
        std::array<std::array<float, 4>, 4> view_to_clip{};
        std::array<std::array<float, 4>, 4> clip_to_view{};
        std::array<std::array<float, 4>, 4> clip_to_lens_clip{};
        std::array<std::array<float, 4>, 4> clip_to_prev_clip{};
        std::array<std::array<float, 4>, 4> prev_clip_to_clip{};
        std::array<float, 2> jitter{}, mvec_scale{1.0f, 1.0f}, pinhole_offset{};
        std::array<float, 3> pos{}, up{0.0f, 1.0f, 0.0f}, right{1.0f, 0.0f, 0.0f}, fwd{0.0f, 0.0f, 1.0f};
        float near_plane = 0.1f, far_plane = 10000.0f, fov = 1.0f, aspect_ratio = 16.0f / 9.0f;
        bool hdr = false, depth_inverted = false, camera_motion_included = true;
        bool valid = false;
    };
    struct FrameGenFrame {
        Resource color, depth, motion, output;
        /// Optional UIR inputs (zero `image` = absent): HUDless scene colour in the backbuffer
        /// format and the single-channel UI coverage-alpha layer, both at output size.
        Resource hudless, ui, ui_alpha;
        FrameGenCamera camera;
        bool reset = false;
        u32 frame_count = 1;
        u32 frame_index = 1;
        bool not_rendering_game_frames = false;
        u64 backbuffer_frame_id = 0;
    };
    [[nodiscard]] bool FrameGenAvailable() const;
    [[nodiscard]] int FrameGenMaxFrames() const;
    /// Why Frame Generation is not available (missing nvngx_dlssg.dll vs unsupported GPU/driver).
    [[nodiscard]] std::string FrameGenProblem() const;
    [[nodiscard]] bool HasFrameGen(const FrameGenDesc& desc) const;
    bool CreateFrameGen(vk::CommandBuffer command, const FrameGenDesc& desc);
    bool EvaluateFrameGen(vk::CommandBuffer command, const FrameGenFrame& frame);
    void ReleaseFrameGen();

private:
    Dlss();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
