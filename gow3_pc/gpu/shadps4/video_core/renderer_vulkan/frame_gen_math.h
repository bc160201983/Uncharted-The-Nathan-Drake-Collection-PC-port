// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace Vulkan::FrameGenMath {

// DLSS Frame Generation's mvecScale is the factor that normalizes the stored motion vectors to
// [-1, 1]. camera_motion.comp writes render-pixel displacements (current -> previous), so the
// factor is the reciprocal of each render dimension (as in Streamline's pixel-space mvecScale
// example). Passing 1.0 leaves pixel displacements 1000x too large on a 1080p frame.
inline std::array<float, 2> MvecScale(uint32_t render_width, uint32_t render_height) {
    return {render_width ? 1.0f / float(render_width) : 1.0f,
            render_height ? 1.0f / float(render_height) : 1.0f};
}

} // namespace Vulkan::FrameGenMath
