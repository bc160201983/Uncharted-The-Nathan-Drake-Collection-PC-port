// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 Frame Generation HUDless + UI coverage policy (pure, header-only so tests compile without
// Vulkan). The renderer's upscaler snapshots the clean post-upscale scene before any UI draw and
// the rasterizer accumulates a real UI coverage-alpha layer while the UI draws run. Post-upscale
// UI never pauses Frame Generation; only prerecorded movie frames (no scene depth/motion) and
// frames without a trustworthy snapshot are skipped.

#pragma once

#include <cstdint>

namespace Vulkan::FgHudless {

/// Frame Generation eligibility: only movies are excluded. UI (gameplay HUD, subtitles, prompts,
/// 2D menus, post-copy menu draws and 3D UI geometry) is represented by the HUDless snapshot and
/// the UI layer/composition path instead of pausing FG.
constexpr bool FrameGenerationAllowed(bool inputs_valid, bool movie) {
    return inputs_valid && !movie;
}

/// Colour domain of the upscaler's clean HUDless snapshot taken after the upscale and before the
/// first UI draw.
enum class Domain {
    None,
    /// SDR composite chain: byte copy of ui_image (8-bit stored/sRGB-encoded UNorm values, same
    /// channel order as the upscaled HUD image).
    SdrStored8,
    /// HDR10 native composite chain: Encode(ui_hdr_image), RGBA16F stored sRGB-encoded values
    /// (the domain the host display buffer holds before the presenter's post pass).
    HdrStored16f,
};

constexpr Domain HudlessDomain(bool frame_gen_active, bool composite_frames, bool upscale_ok,
                               bool hdr_chain) {
    if (!frame_gen_active || !composite_frames || !upscale_ok) {
        return Domain::None;
    }
    return hdr_chain ? Domain::HdrStored16f : Domain::SdrStored8;
}

/// The snapshot is fresh only when it belongs to the same upscale serial as the depth/motion
/// inputs (a HUDless from an earlier frame must never be paired with this frame's vectors).
constexpr bool HudlessFresh(bool inputs_valid, std::uint64_t serial, bool hudless_valid,
                            std::uint64_t hudless_serial) {
    return inputs_valid && hudless_valid && serial != 0 && hudless_serial == serial;
}

/// Premultiplied "over" coverage accumulation: a_out = a_src + a_dst * (1 - a_src).
/// The coverage pipeline variant writes the fragment shader's alpha with ONE / ONE_MINUS_SRC_ALPHA
/// and a read-only depth/stencil state; the guest's own colour blend state is not reused (it may
/// premultiply or ignore alpha while writing colour).
constexpr float CoverageOver(float src_alpha, float dst_alpha) {
    return src_alpha + dst_alpha * (1.0f - src_alpha);
}

/// DLSS-G User Interface Recomposition eligibility: generated frames need the clean HUDless
/// backbuffer and a real UI coverage-alpha layer. Only the composite-frames chain with an active
/// provider can provide both; native non-composite frames keep the legacy (non-UIR) evaluation
/// and movies skip generation.
constexpr bool UiRecompositionEligible(bool frame_gen_active, bool provider_supports_uir,
                                       bool composite, bool hudless_valid, bool ui_alpha_valid,
                                       bool movie) {
    return frame_gen_active && provider_supports_uir && composite && hudless_valid &&
           ui_alpha_valid && !movie;
}

/// FSR 3.1.6 hudless mode needs the post-processed HUDless only; the provider extracts UI from
/// final-vs-HUDless itself. Without a HUDless (native non-composite path) FSR keeps the legacy
/// full-frame input.
constexpr bool FsrHudlessEligible(bool frame_gen_active, bool hudless_valid, bool movie) {
    return frame_gen_active && hudless_valid && !movie;
}

/// The composite path makes the HUDless snapshot mandatory: a frame whose snapshot failed is
/// skipped (real frames only) rather than generated from UI-contaminated colour. Native
/// non-composite frames keep their legacy full-frame evaluation.
constexpr bool SkipForMissingHudless(bool composite, bool hudless_valid) {
    return composite && !hudless_valid;
}

/// Post-upscale 3D UI geometry (depth-tested model/geometry draws, not depth-tested screen-space
/// HUD effects such as hit/blood overlays): these draws are part of the scene-like image the
/// providers interpolate. They are replayed into the HUDless scene colour and the Frame
/// Generation depth/motion inputs (extended from the output-size UI depth) instead of being
/// treated as a non-interpolated UI overlay.
constexpr bool UiIsSceneGeometry(bool ui_draw, bool depth_tested, bool screen_effect) {
    return ui_draw && depth_tested && !screen_effect;
}

/// The scene replay of a 3D UI draw is only entered when the draw is scene geometry, its target
/// colour domain has a replay image (SDR stored values or the HDR10 linear UI/display image) and
/// the FG depth can be extended from the output-size UI depth (depth blit support + populated UI
/// depth). Otherwise the draw stays in the UI coverage-alpha layer as before.
constexpr bool UiSceneReplayAllowed(bool scene_geometry, bool target_replayable,
                                    bool depth_extension_available) {
    return scene_geometry && target_replayable && depth_extension_available;
}

/// A replayed 3D UI geometry draw needs the FG depth/motion finalized even when no UI coverage
/// alpha is in use (FSR 3, UIR disabled): the extended depth carries the model silhouette.
constexpr bool NeedsExtendedFrameGenDepth(bool scene_replayed) {
    return scene_replayed;
}

} // namespace Vulkan::FgHudless
