// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace Vulkan::UiComposition {

enum class Background { None, Copy, Temporal };

// UI composition must not require scene depth/camera or an active FSR context.
constexpr Background Choose(bool scaled, bool ui_draw, bool scene_ready, bool fsr_active) {
    if (!scaled || !ui_draw) {
        return Background::None;
    }
    return scene_ready && fsr_active ? Background::Temporal : Background::Copy;
}

inline bool NativeViewport(float width, float height) {
    return std::abs(std::abs(width) - 1920.0f) < 0.5f &&
           std::abs(std::abs(height) - 1080.0f) < 0.5f;
}

// Frame Generation consumes the finished presentation colour (including every post-upscale UI
// layer) as its backbuffer, but only the scene depth and motion vectors captured at the upscale.
// No HUDless/UI resource is provided to the provider. Post-upscale UI is therefore missing from
// the depth/motion inputs: generating an intermediate frame from that mismatch flickers or
// smears the UI. Suppress FG for frames that draw such UI; the normal in-game HUD over the frame
// stays allowed so gameplay keeps Frame Generation.
constexpr bool FrameGenerationAllowed(bool inputs_valid, bool post_ui) {
    return inputs_valid && !post_ui;
}

// Whether a post-upscale UI draw makes this frame ineligible for Frame Generation.
// `ui_draw`: the draw was classified as UI by HudLayout::Tracker.
// `over_frame`: drawn over the finished frame before the copy (in-game HUD, subtitles, prompts,
//               screen-space effects).
// `after_copy`: drawn into the display buffer after the copy (menus, including 3D menu models).
// `depth_tested`: the draw uses depth (3D geometry / screen-space effects).
// `screen_effect`: HudLayout::ScreenSpaceEffect accepted it as an in-game hit/blood overlay.
constexpr bool UiBlocksFrameGeneration(bool ui_draw, bool over_frame, bool after_copy,
                                       bool depth_tested, bool screen_effect) {
    if (!ui_draw) {
        return false;
    }
    if (after_copy) {
        return true; // post-copy menu UI (2D or 3D) is drawn over the upscaled scene
    }
    return over_frame && depth_tested && !screen_effect; // 3D geometry over the frame
}

// Scaleform draws, including the first stencil/movie pass. A native-size viewport
// alone also matches every fullscreen post pass when guest targets stay at 1080p.
constexpr bool MovieShader(uint64_t hash) {
    return hash == 0x34e8a281 || hash == 0x81d336ce || hash == 0x09957251 ||
           hash == 0x24042a9b || hash == 0xa400228b;
}

inline std::array<float, 2> Scale(uint32_t guest_width, uint32_t guest_height,
                                uint32_t output_width, uint32_t output_height,
                                bool native_coordinates) {
    return {float(output_width) / float(native_coordinates ? 1920 : guest_width),
            float(output_height) / float(native_coordinates ? 1080 : guest_height)};
}

} // namespace Vulkan::UiComposition
