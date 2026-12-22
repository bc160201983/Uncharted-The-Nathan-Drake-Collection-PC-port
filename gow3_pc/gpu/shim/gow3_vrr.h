// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: VRR presentation helpers shared by the present thread and the swapchain.
//
// Formula and policy follow Special K's current VRR handling (src/render/render_backend.cpp,
// gsync_s::update / AutoVRR, inspected Dec 2026):
//   dVRROptimalFPS = refresh - refresh^2 / 3600
//   dVRROptimalFPS -= 0.005 * dVRROptimalFPS + 0.0015
// Special K applies it only while VRR is active, uses the lower of it and an existing lower
// target, and forces sync_interval_clamp = 1 (VSync on). Our user-facing rule additionally
// limits the derived cap to displays of 120 Hz or less (the port's own maximum frame rate);
// above 120 Hz the user's lock is left untouched.
//
// The user's explicit frame limit is respected: a lower limit is never raised or overridden,
// and the VRR cap is only applied when the requested limit is uncapped (0) or above the
// optimum.
#pragma once

#include <cstdint>

namespace Gow3Vrr {

/// The derived VRR lock is only used at or below this refresh rate.
inline constexpr double MaxVrrRefreshHz = 120.0;
inline constexpr double RefreshSquareDivisor = 3600.0;
inline constexpr double SafetyBiasFraction = 0.005; ///< 0.5% below the Reflex/VRR limit
inline constexpr double SafetyBiasFps = 0.0015;      ///< extra fixed FPS safety floor

/// Presentation path detected from the chosen Vulkan present mode (Windows WSI uses the DXGI
/// flip model for these modes). This is reported to the overlay/settings; VRR is opt-in because
/// the OS/Vulkan API exposes no portable "monitor VRR is enabled" query.
enum FlipMode : int {
    FlipUnknown = 0,
    FlipFifo = 1,      ///< FIFO (VSync flip)
    FlipMailbox = 2,   ///< Mailbox (unsynced flip)
    FlipImmediate = 3, ///< Immediate (tearing flip)
};

inline const char* FlipModeName(int mode) {
    switch (mode) {
    case FlipFifo:
        return "FIFO flip";
    case FlipMailbox:
        return "Mailbox flip";
    case FlipImmediate:
        return "Immediate flip";
    default:
        return "flip mode unknown";
    }
}

inline bool IsFlipModel(int mode) {
    return mode == FlipFifo || mode == FlipMailbox || mode == FlipImmediate;
}

/// Special K's VRR-friendly frame rate ceiling for `refresh_hz`. Returns 0 when this port must
/// not derive a cap (non-positive refresh, or refresh above 120 Hz).
inline double OptimalFps(double refresh_hz) {
    if (!(refresh_hz > 0.0) || refresh_hz > MaxVrrRefreshHz) {
        return 0.0;
    }
    double fps = refresh_hz - (refresh_hz * refresh_hz) / RefreshSquareDivisor;
    fps -= SafetyBiasFraction * fps + SafetyBiasFps;
    return fps > 0.0 ? fps : 0.0;
}

/// VRR forces VSync on; turning VRR off restores the user's own VSync choice.
inline bool EffectiveVsync(bool user_vsync, bool vrr_enabled) {
    return user_vsync || vrr_enabled;
}

struct FrameLimit {
    double fps = 0.0;       ///< effective present limit, 0 = uncapped
    int requested_fps = 0;  ///< user's explicit limit, 0 = uncapped
    bool vrr_capped = false; ///< true only when the VRR formula supplied `fps`
};

/// The effective present limit: lower of the user's lock and the VRR optimum when VRR is on.
/// A lower explicit lock is kept; an uncapped or higher lock is capped to the VRR optimum.
inline FrameLimit ChooseLimit(bool vrr_enabled, double refresh_hz, int user_limit_fps) {
    FrameLimit limit;
    limit.requested_fps = user_limit_fps > 0 ? user_limit_fps : 0;
    limit.fps = limit.requested_fps > 0 ? double(limit.requested_fps) : 0.0;
    const double optimum = vrr_enabled ? OptimalFps(refresh_hz) : 0.0;
    if (optimum > 0.0 && (limit.fps == 0.0 || limit.fps > optimum)) {
        limit.fps = optimum;
        limit.vrr_capped = true;
    }
    return limit;
}

/// Nanoseconds between frames for a (possibly fractional) FPS limit; 0 when uncapped.
inline std::int64_t FramePeriodNs(double fps) {
    return fps > 0.0 ? std::int64_t(1'000'000'000.0 / fps) : 0;
}

} // namespace Gow3Vrr

namespace Gow3Pacing {

/// Whether the vblank thread should follow the display period with VSync (the 1 Nov 2026
/// display-queue pacing fix). This is a mode, not a duration comparison: at an exact 60.000 Hz
/// refresh the display period equals the 60 Hz base period, but it is still display-following
/// pacing and must keep the no-catch-up/drain behavior and the display-paced frame period.
inline bool FollowsDisplayPeriod(bool adaptive_vblank, bool vsync, double refresh_hz,
                                 double frame_limit_fps) {
    return adaptive_vblank && vsync && refresh_hz > 29.5 && refresh_hz < 120.5 &&
           (frame_limit_fps <= 0.0 || frame_limit_fps + 0.5 >= refresh_hz);
}

} // namespace Gow3Pacing
