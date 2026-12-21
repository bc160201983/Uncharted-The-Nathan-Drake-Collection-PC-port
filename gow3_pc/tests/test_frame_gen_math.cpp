// SPDX-License-Identifier: GPL-2.0-or-later
// Pixel-space camera motion vectors must be normalized for DLSS Frame Generation.
#include <cassert>
#include <cmath>
#include <cstdio>
#include "video_core/renderer_vulkan/frame_gen_math.h"

int main() {
    using Vulkan::FrameGenMath::MvecScale;
    auto scale = MvecScale(1920, 1080);
    assert(std::abs(scale[0] - 1.0f / 1920.0f) < 1e-9f);
    assert(std::abs(scale[1] - 1.0f / 1080.0f) < 1e-9f);
    // A 10-pixel displacement becomes ~0.0052 of the render width, inside [-1, 1].
    assert(std::abs(10.0f * scale[0] - 10.0f / 1920.0f) < 1e-7f);
    scale = MvecScale(1280, 0);
    assert(std::abs(scale[0] - 1.0f / 1280.0f) < 1e-9f);
    assert(scale[1] == 1.0f);
    std::puts("Frame generation math: PASS (motion vectors normalized by render size)");
}
