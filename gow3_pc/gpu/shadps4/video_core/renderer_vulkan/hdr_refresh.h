// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: When the swapchain must re-query the surface's HDR10 formats.
//
// vkGetPhysicalDeviceSurfaceFormatsKHR goes through the platform window-system integration
// (DXGI on Windows). Called from the present thread every 500 ms it can stall long enough to
// miss a display refresh: 0.9.0's timer produced a frametime spike every ~30 frames at 60 FPS,
// independent of graphics settings. Keep the query off the steady-state present path:
//   - Initial support comes from the constructor's FindPresentFormat().
//   - Query when HDR output is requested for the first time (false -> true).
//   - Query when the window reports a real display change (HDR state, mode, monitor, focus
//     regained) through RequestHdrRefresh().
// Turning HDR off never needs a query: the cached support is enough to recreate in SDR.
#pragma once

namespace Vulkan::HdrRefresh {

class Policy {
public:
    /// Call once per Swapchain::SetHDR request. `force` consumes a RequestHdrRefresh() signal.
    /// Returns true only for a fresh request or a forced display-change refresh; repeated calls
    /// with the same state return false (no timer, no per-frame WSI query).
    [[nodiscard]] bool ShouldQuery(bool hdr_requested, bool force = false) noexcept {
        const bool rising = hdr_requested && !hdr_requested_;
        hdr_requested_ = hdr_requested;
        return force || rising;
    }

    [[nodiscard]] bool HdrRequested() const noexcept {
        return hdr_requested_;
    }

private:
    bool hdr_requested_ = false;
};

} // namespace Vulkan::HdrRefresh
