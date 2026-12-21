// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: graphics options of the in-game menu (Insert / R3+L2), kept in gow3.ini. The live ones
// apply on the next frame; the startup ones (patches, GPU readback modes) are read by run.py and
// apply through "Apply and restart". The launcher reads and writes the same keys.
#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace Gow3Graphics {

enum DisplayMode : int { Windowed = 0, Borderless = 1, Fullscreen = 2, DisplayModeCount };
inline constexpr std::array<std::string_view, DisplayModeCount> DisplayModeKeys = {
    "windowed", "borderless", "fullscreen"};
inline constexpr std::array<const char*, DisplayModeCount> DisplayModeNames = {
    "Windowed", "Borderless", "Fullscreen"};

/// Present rate limits. Uncharted: at most 120; faster, movement timing breaks (Drake's
/// Fortune at 140-160 FPS: running slows, Nate fell through the world).
inline constexpr int MaxFpsLimit = 120;
/// 40-55 for tests (Uncharted 3's cloth flickers at 60 FPS but not at 30, 16 Oct); 75, 90 and
/// 100 for displays with those refresh rates (and variable refresh).
inline constexpr std::array<int, 10> FpsLimits = {30, 40, 45, 50, 55, 60, 75, 90, 100, MaxFpsLimit};

/// Game patch suffixes ("Resolution Patch - <name>"); "native" is no resolution patch.
inline constexpr std::array<std::string_view, 6> Resolutions = {"native", "480p", "720p",
                                                                "1440p", "1800p", "4K"};
/// Engine frame rate ceilings: 60 is the game's own, 120 and 240 are frame rate patches.
inline constexpr std::array<int, 3> EngineFps = {60, 120, 240};

template <typename T, std::size_t N>
constexpr int IndexOf(const std::array<T, N>& values, const T& value, int fallback) {
    for (std::size_t i = 0; i < N; ++i) {
        if (values[i] == value) return int(i);
    }
    return fallback;
}

inline int ParseDisplayMode(std::string_view text) {
    return IndexOf(DisplayModeKeys, text, Windowed);
}
/// A listed limit; unlimited (0) and faster ones (earlier lists had 144-240) are the maximum.
inline int ParseFpsLimit(int value) {
    if (IndexOf(FpsLimits, value, -1) >= 0) return value;
    return value == 0 || value > MaxFpsLimit ? MaxFpsLimit : 60;
}
/// Index into Resolutions; unknown text is native.
inline int ParseResolution(std::string_view text) {
    return IndexOf(Resolutions, text, 0);
}
/// A listed ceiling, else 120 (the default patch).
inline int ParseEngineFps(int value) {
    return IndexOf(EngineFps, value, -1) >= 0 ? value : 120;
}

/// Frames the GPU command thread may queue ahead of the GPU; 0 = unbounded.
inline constexpr std::array<int, 3> FramesQueued = {1, 2, 0};
inline int ParseFramesQueued(int value) {
    return IndexOf(FramesQueued, value, -1) >= 0 ? value : 1;
}
/// RCAS strength in percent; invalid values fall back to 75.
inline int ParseRcasStrength(int value) {
    return value >= 0 && value <= 100 ? value : 75;
}
/// FSR RCAS attenuation for a strength: 0 is the sharpest, 2 the softest.
inline float RcasAttenuation(int strength) {
    return 2.0f * (1.0f - float(ParseRcasStrength(strength)) / 100.0f);
}
/// Whether the FSR pass runs: FSR 1 when the window is larger than the game's image, RCAS
/// alone when they are the same size. A smaller window is left to the regular scaling.
inline bool FsrPassRuns(bool fsr1, bool rcas, int in_w, int in_h, int out_w, int out_h) {
    const bool upscale = in_w < out_w && in_h < out_h;
    const bool same = in_w == out_w && in_h == out_h;
    return (fsr1 && upscale) || (rcas && same);
}
/// Effective source size for the GPU movie FSR 1 pass: the presented movie image (`presented_w`
/// x `presented_h`, which the game may already have scaled to the window) is reduced so its
/// fitted movie picture is the native decoded size (`native_w` x `native_h`); letterbox bars
/// scale with it. True when the presented image is larger than that effective source and the
/// pass needs to downsample to it on the GPU first. `stretch` is GOW3_MOVIE_STRETCH.
inline bool MovieEffectiveSource(int native_w, int native_h, int presented_w, int presented_h,
                                 bool stretch, int& effective_w, int& effective_h) {
    if (native_w <= 0 || native_h <= 0 || presented_w <= 0 || presented_h <= 0) {
        return false;
    }
    int fit_w = presented_w, fit_h = presented_h;
    if (!stretch) {
        if ((long long)native_w * presented_h > (long long)native_h * presented_w) {
            fit_h = std::min(presented_h, int((long long)presented_w * native_h / native_w) & ~1);
        } else {
            fit_w = std::min(presented_w, int((long long)presented_h * native_w / native_h) & ~1);
        }
    }
    if (fit_w <= 0 || fit_h <= 0) {
        return false;
    }
    effective_w = int(((long long)presented_w * native_w + fit_w / 2) / fit_w);
    effective_h = int(((long long)presented_h * native_h + fit_h / 2) / fit_h);
    if (effective_w <= 0 || effective_h <= 0) {
        return false;
    }
    return effective_w < presented_w || effective_h < presented_h;
}

/// Whether the movie-only FSR 1 pass handles this frame: the option and the movie flag are on,
/// global FSR 1 is not already upscaling the presented frame, and the effective source is
/// smaller than the output (EASU) or equal to it with movie RCAS on. When the window is larger
/// than the presented movie image the source is the presented image itself (no downsample).
inline bool MovieFsrRuns(bool movie_fsr1, bool movie_frame, bool global_fsr_upscales, int src_w,
                         int src_h, int out_w, int out_h, bool movie_rcas) {
    if (!movie_fsr1 || !movie_frame || global_fsr_upscales) {
        return false;
    }
    if (src_w < out_w && src_h < out_h) {
        return true;
    }
    if (src_w == out_w && src_h == out_h) {
        return movie_rcas;
    }
    return false;
}

/// What the present limit really allows: the engine ceiling caps it.
inline int EffectiveFps(int limit, int engine_fps) {
    return limit == 0 || limit > engine_fps ? engine_fps : limit;
}

/// The present thread's frame limit, at most MaxFpsLimit (also for 0 and older, faster
/// settings). Above 60 it needs the fast vblank (GOW3_VBLANK_HZ=0); at 60 Hz the vblank paces.
inline int PresentLimit(int limit) {
    return limit == 0 || limit > MaxFpsLimit ? MaxFpsLimit : limit;
}

} // namespace Gow3Graphics
