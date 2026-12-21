// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace Vulkan::LatencyMarkers {

enum class PresentKind { Real, Generated };

// VK_NV_low_latency2 frame attribution: one application-rendered frame can own several
// vkQueuePresentKHR calls (Frame Generation presents its interpolated frames before the real
// one). They all carry the same application-defined frame id; real presents use the PRESENT
// markers and generated presents use the OUT_OF_BAND_PRESENT markers. Only the real present
// advances the id for the next application frame.
struct PresentPlan {
    uint64_t frame_id;
    uint64_t last_frame_id;
    bool out_of_band;
    constexpr bool operator==(const PresentPlan&) const = default;
};

constexpr PresentPlan PlanPresent(uint64_t last_frame_id, PresentKind kind) {
    const uint64_t frame_id = last_frame_id + 1;
    return {frame_id, kind == PresentKind::Real ? frame_id : last_frame_id,
            kind == PresentKind::Generated};
}

} // namespace Vulkan::LatencyMarkers
