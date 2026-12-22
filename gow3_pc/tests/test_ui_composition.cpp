// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include "gpu/shadps4/video_core/renderer_vulkan/ui_composition.h"

int main() {
    using namespace Vulkan::UiComposition;
    // Title/loading menus have no depth/camera. UI must still go to the native target.
    assert(Choose(true, true, false, true) == Background::Copy);
    assert(Choose(true, true, false, false) == Background::Copy);
    // In-game HUD: first reconstruct the scene, then draw the native UI over it.
    assert(Choose(true, true, true, true) == Background::Temporal);
    // Runtime FSR disable/failure must not change UI resolution.
    assert(Choose(true, true, true, false) == Background::Copy);
    assert(Choose(true, false, true, true) == Background::None);
    assert(Choose(false, true, true, true) == Background::None);
    // A post-upscale UI draw not described by the captured scene depth/motion must suppress
    // Frame Generation for that frame; gameplay captures stay allowed.
    assert(FrameGenerationAllowed(true, false));
    assert(!FrameGenerationAllowed(true, true));
    assert(!FrameGenerationAllowed(false, false));
    // UI classification drives the per-frame FG suppression:
    // - in-game HUD over the frame (2D, or a depth-tested hit/blood screen effect) stays allowed;
    // - post-copy menu UI blocks FG whether it is 2D or depth-tested 3D;
    // - 3D UI geometry over the frame blocks FG unless it is a screen-space effect;
    // - non-UI and pre-tonemap draws never block.
    assert(!UiBlocksFrameGeneration(false, true, false, true, false));
    assert(!UiBlocksFrameGeneration(false, false, true, true, false));
    assert(!UiBlocksFrameGeneration(true, true, false, false, false)); // 2D HUD over the frame
    assert(!UiBlocksFrameGeneration(true, true, false, true, true));   // hit/blood screen effect
    assert(!UiBlocksFrameGeneration(true, false, false, false, false)); // scene/other draw
    assert(UiBlocksFrameGeneration(true, true, false, true, false));   // 3D UI geometry over frame
    assert(UiBlocksFrameGeneration(true, false, true, false, false));  // 2D menu after the copy
    assert(UiBlocksFrameGeneration(true, false, true, true, true));    // 3D menu model after copy
    assert(NativeViewport(1920, -1080));
    assert(!NativeViewport(960, -540));
    assert(MovieShader(0x34e8a281) && MovieShader(0x24042a9b));
    assert(!MovieShader(0x0b0acf50)); // fullscreen post/tonemap also has a native viewport
    assert(!MovieShader(0x6c62a79f)); // shadow geometry
    const auto display = Scale(960, 540, 1920, 1080, false);
    assert(display[0] == 2 && display[1] == 2);
    const auto ui = Scale(960, 540, 1920, 1080, true);
    assert(ui[0] == 1 && ui[1] == 1); // don't double an already native UI viewport
    const auto larger = Scale(960, 540, 3840, 2160, true);
    assert(larger[0] == 2 && larger[1] == 2);
    std::puts("UI composition: PASS (menu without camera, HUD, FSR off, viewport scaling)");
}
