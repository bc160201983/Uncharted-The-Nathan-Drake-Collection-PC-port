// SPDX-License-Identifier: GPL-2.0-or-later
// VK_NV_low_latency2 frame attribution for Frame Generation presents.
#include <cassert>
#include <cstdio>
#include "video_core/renderer_vulkan/latency_markers.h"

int main() {
    using namespace Vulkan::LatencyMarkers;
    // A normal real frame advances the application frame id and uses PRESENT markers.
    auto p = PlanPresent(0, PresentKind::Real);
    assert(p.frame_id == 1 && p.last_frame_id == 1 && !p.out_of_band);
    // Generated frames before the next real frame belong to that real frame (same id), do not
    // advance the id, and use the out-of-band present markers.
    for (int i = 0; i < 3; ++i) {
        p = PlanPresent(p.last_frame_id, PresentKind::Generated);
        assert(p.frame_id == 2 && p.last_frame_id == 1 && p.out_of_band);
    }
    // The real frame then advances to the id all generated frames already carried.
    p = PlanPresent(p.last_frame_id, PresentKind::Real);
    assert(p.frame_id == 2 && p.last_frame_id == 2 && !p.out_of_band);
    p = PlanPresent(p.last_frame_id, PresentKind::Real);
    assert(p.frame_id == 3 && p.last_frame_id == 3 && !p.out_of_band);
    std::puts("Latency markers: PASS (generated presents share the real frame id out of band)");
}
