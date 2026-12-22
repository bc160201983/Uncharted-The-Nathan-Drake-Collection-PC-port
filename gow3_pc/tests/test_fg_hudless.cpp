// SPDX-License-Identifier: GPL-2.0-or-later
// Pure-header tests for the HUDless + UI coverage-alpha Frame Generation policy:
// - FG is only suppressed for movies, never for post-upscale UI (2D or 3D);
// - HUDless colour-domain selection (SDR stored 8-bit copy / HDR10 RGBA16F stored encode);
// - snapshot serial freshness, UI-recomposition / FSR-hudless eligibility, missing-HUDless skip;
// - premultiplied "over" coverage accumulation used by the UI alpha pipeline variant.
#include <cassert>
#include <cmath>
#include <cstdio>
#include "gpu/shadps4/video_core/renderer_vulkan/fg_hudless_policy.h"

static bool Near(float a, float b, float eps = 1e-6f) {
    return std::fabs(a - b) <= eps;
}

int main() {
    using namespace Vulkan::FgHudless;

    // Frame Generation policy: only movies are excluded.
    assert(FrameGenerationAllowed(true, false));
    assert(!FrameGenerationAllowed(true, true));
    assert(!FrameGenerationAllowed(false, false));
    assert(!FrameGenerationAllowed(false, true));

    // HUDless domain: only after a successful upscale on the composite chain with FG active.
    assert(HudlessDomain(true, true, true, false) == Domain::SdrStored8);
    assert(HudlessDomain(true, true, true, true) == Domain::HdrStored16f);
    assert(HudlessDomain(false, true, true, true) == Domain::None); // FG off: no snapshot
    assert(HudlessDomain(true, false, true, false) == Domain::None); // native non-composite path
    assert(HudlessDomain(true, true, false, false) == Domain::None); // failed upscale

    // Snapshot freshness: must be the same upscale serial as the depth/motion inputs.
    assert(HudlessFresh(true, 7, true, 7));
    assert(!HudlessFresh(true, 7, true, 6)); // stale HUDless from an earlier frame
    assert(!HudlessFresh(true, 7, false, 7));
    assert(!HudlessFresh(false, 7, true, 7));
    assert(!HudlessFresh(true, 0, true, 0));

    // UI recomposition eligibility: needs an active provider that supports UIR, the composite
    // chain, BOTH the HUDless and UI-alpha resources, and not a movie frame. UI draws (HUD,
    // menus, 3D UI geometry) never make a frame ineligible.
    assert(UiRecompositionEligible(true, true, true, true, true, false));
    assert(!UiRecompositionEligible(true, true, true, true, true, true)); // movie
    assert(!UiRecompositionEligible(false, true, true, true, true, false));
    assert(!UiRecompositionEligible(true, false, true, true, true, false)); // no UIR support
    assert(!UiRecompositionEligible(true, true, false, true, true, false)); // native path
    assert(!UiRecompositionEligible(true, true, true, false, true, false)); // no HUDless
    assert(!UiRecompositionEligible(true, true, true, true, false, false)); // no UI alpha

    // FSR 3.1.6 hudless eligibility: only needs the HUDless (the provider extracts UI itself).
    assert(FsrHudlessEligible(true, true, false));
    assert(!FsrHudlessEligible(true, true, true));
    assert(!FsrHudlessEligible(true, false, false));
    assert(!FsrHudlessEligible(false, true, false));

    // Composite frames require a HUDless; native frames keep their legacy full-frame evaluation.
    assert(SkipForMissingHudless(true, false));
    assert(!SkipForMissingHudless(true, true));
    assert(!SkipForMissingHudless(false, false));

    // Coverage accumulation: premultiplied over a_out = a_src + a_dst * (1 - a_src).
    assert(Near(CoverageOver(0.0f, 0.0f), 0.0f));
    assert(Near(CoverageOver(0.5f, 0.0f), 0.5f));   // first layer
    assert(Near(CoverageOver(0.5f, 0.5f), 0.75f));  // second layer: 0.5 + 0.5 * 0.5
    assert(Near(CoverageOver(1.0f, 0.3f), 1.0f));   // opaque replaces
    assert(Near(CoverageOver(0.2f, 1.0f), 1.0f));   // already opaque stays opaque
    assert(Near(CoverageOver(0.0f, 0.4f), 0.4f));   // fully transparent draw keeps coverage
    // Order independence of applying disjoint coverage layers over one another.
    assert(Near(CoverageOver(0.3f, CoverageOver(0.4f, 0.2f)),
                CoverageOver(0.4f, CoverageOver(0.3f, 0.2f))));
    // The guest's same-factor model (dst_alpha * (1 - src_alpha) without the source term, or
    // alpha blended with the colour factors) differs; the coverage variant must use the over
    // equation above: an opaque layer must yield alpha 1, not 0.
    assert(!Near(0.5f * (1.0f - 0.5f), CoverageOver(0.5f, 0.5f)));

    // Post-upscale 3D UI geometry (depth-tested model/menu draws, not depth-tested screen-space
    // HUD effects) is replayed into the HUDless scene colour + extended FG depth/motion so it is
    // interpolated as scene content, not treated only as a UI overlay. No UI draw ever pauses FG.
    assert(UiIsSceneGeometry(true, true, false));   // 3D model/menu geometry over the frame or after copy
    assert(!UiIsSceneGeometry(true, true, true));   // depth-tested hit/blood screen-space HUD effect
    assert(!UiIsSceneGeometry(true, false, false)); // 2D HUD/menu quad: stays in UI coverage alpha
    assert(!UiIsSceneGeometry(false, true, false)); // scene draw (not redirected UI)
    assert(UiSceneReplayAllowed(true, true, true));
    assert(!UiSceneReplayAllowed(true, true, false));  // no extended depth on this device/frame
    assert(!UiSceneReplayAllowed(true, false, true));  // colour domain has no replay image
    assert(!UiSceneReplayAllowed(false, true, true));  // 2D UI is never moved into the scene
    assert(NeedsExtendedFrameGenDepth(true));
    assert(!NeedsExtendedFrameGenDepth(false));

    std::puts("Frame Generation HUDless/UI policy: PASS "
              "(no UI pause, movie-only skip, colour domains, serials, UIR/FSR eligibility, "
              "coverage over-blend, 3D UI geometry scene replay)");
    return 0;
}
