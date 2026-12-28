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

#include <cstddef>
#include <cstdint>
#include <cstdlib>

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

struct VrrRange {
    int min_hz = 0;
    int max_hz = 0;
    [[nodiscard]] bool Valid() const noexcept { return min_hz > 0 && max_hz > min_hz; }
};

/// Parse the EDID/CTA blocks that advertise variable refresh (AMD FreeSync VSDB or HDMI Forum
/// VRR). Returns an invalid range when no such block exists, which is the safe default for a
/// fixed-refresh display. The pure parser is shared with the launcher's Python copy.
inline VrrRange ParseEdidVrr(const unsigned char* edid, std::size_t length) noexcept {
    if (!edid || length < 128 || edid[0] != 0x00 || edid[1] != 0xff || edid[2] != 0xff ||
        edid[3] != 0xff || edid[4] != 0xff || edid[5] != 0xff || edid[6] != 0xff ||
        edid[7] != 0x00) {
        return {};
    }
    const std::size_t extensions = edid[126] < 32 ? edid[126] : 32;
    for (std::size_t block = 1; block <= extensions && (block + 1) * 128 <= length; ++block) {
        const unsigned char* ext = edid + block * 128;
        if (ext[0] != 0x02 || ext[1] < 3) {
            continue;
        }
        const std::size_t dtd = ext[2] == 0 || ext[2] > 127 ? 127 : ext[2];
        for (std::size_t p = 4; p + 1 <= dtd;) {
            const unsigned char header = ext[p];
            const std::size_t size = header & 0x1f;
            if (p + 1 + size > 128) {
                break;
            }
            const unsigned char* payload = ext + p + 1;
            const unsigned tag = header >> 5;
            if (tag == 3 && size >= 3) { // CTA vendor-specific data block
                const std::uint32_t oui = std::uint32_t(payload[0]) |
                                          (std::uint32_t(payload[1]) << 8) |
                                          (std::uint32_t(payload[2]) << 16);
                if (oui == 0x00001au) { // AMD FreeSync / VESA Adaptive-Sync VSDB
                    if (size >= 8) {
                        const unsigned version = payload[3];
                        const std::size_t minimum =
                            version == 1 ? 8 : version == 2 ? 13 : 15;
                        if (version >= 1 && size >= minimum &&
                            (payload[4] & 0x01) != 0) { // FreeSync support bit
                            VrrRange range{payload[5], payload[6]};
                            if (version >= 3 && size >= 15) {
                                int extended = int(payload[13]) |
                                               ((int(payload[14]) & 0x03) << 8);
                                if (size >= 21) {
                                    extended |= (int(payload[20]) & 0x03) << 10;
                                }
                                if (extended) {
                                    range.max_hz = extended;
                                }
                            }
                            if (range.Valid()) {
                                return range;
                            }
                        }
                    }
                } else if (oui == 0xc45dd8u) { // HDMI Forum VSDB
                    if (size >= 10 && payload[3] == 1) {
                        VrrRange range{payload[8] & 0x3f,
                                       ((payload[8] & 0xc0) << 2) | payload[9]};
                        if (range.Valid()) {
                            return range;
                        }
                    }
                }
            } else if (tag == 7 && size >= 10 && payload[0] == 0x79) { // HDMI Forum SCDB
                // Extended tag + 2 reserved bytes then the SCDS; version is payload[3] and
                // the VRR range fields align with HF-VSDB (payload[8]/payload[9]).
                if (payload[3] == 1) {
                    VrrRange range{payload[8] & 0x3f,
                                   ((payload[8] & 0xc0) << 2) | payload[9]};
                    if (range.Valid()) {
                        return range;
                    }
                }
            }
            p += size + 1;
        }
    }
    return {};
}

/// Explicit user override ("Force VRR optimization" in the launcher; GOW3_VRR_FORCE=1):
/// bypass EDID detection for G-Sync/FreeSync displays it misses (#461). Probe exports it only
/// when the per-game vrr_override ini toggle is on, never merely because vrr=1.
inline bool VrrOverrideRequested() {
    const char* value = std::getenv("GOW3_VRR_FORCE");
    return value && value[0] == '1' && value[1] == '\0';
}

/// Windows implementation in gow3gpu.cpp: reads the active monitor EDID from the registry and
/// caches whether it advertises a VRR range or the explicit override is on. False on
/// non-Windows/unknown (fail closed).
bool DisplaySupportsVrr();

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
